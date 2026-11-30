// Included in the Adreno 830 start unit to reuse its kernel VM and polled fence.
#include "AdrenoPM4.h"
#include <IOKit/IOService.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSIterator.h>

/* Erhai GPU-grant diagnostics defined by the patched XNU object (IOUserClient.grant.cpp). */
extern "C" volatile uint32_t native_sandbox_grant_calls;
extern "C" volatile uint32_t native_sandbox_grant_services;
extern "C" volatile uint32_t native_sandbox_grant_grants;

namespace {
constexpr size_t frameBytes = 3392u * 2400u * sizeof(uint32_t);
constexpr uint64_t sourceIova = 0x10000000, destinationIova = 0x14000000;
constexpr uint32_t copyOpcode = 0x75; // Mesa adreno_pm4.xml, CP_MEMCPY on A6XX+
constexpr size_t chunkBytes = 64 * 1024, defaultPacketsPerBatch = 32, maxPacketsPerBatch = 128;
constexpr size_t copyPacketWords = 6, batchOverheadWords = 3;
constexpr size_t clockPageBytes = 4096, clockPacketWords = 4, clockBatchWords = 2 * clockPacketWords + 2;
constexpr uint64_t clockIova = 0x1c000000;
constexpr uint32_t clockEvent = 0x16u | (3u << 20) | A8XX_CP_EVENT_WRITE7_WRITE_ENABLED;
// The smallest supported ring has 2048 words. Leave room for the ring gap
// and the completion packet added by NativeAdrenoRing::submit.
static_assert(copyPacketWords * maxPacketsPerBatch + batchOverheadWords + clockBatchWords + 64 < 2048);
NativeAdrenoMemory frameSource, frameDestination;
NativeAdrenoMemory clockPage;
bool clockMapped;

struct FrameResult {
    uint32_t step;
    uint32_t fence;
    uint64_t microseconds;
    size_t verifiedBytes;
    size_t mismatchWord;
    uint64_t waitUs;
    uint32_t lateWakes;
    uint32_t waitCalls, pollWaits, wakes;
    uint64_t fenceIrqs;
    uint64_t deviceUs, batchWallUs;
#if defined(ERHAI_S9_READBACK)
    bool blitAttempted;
    size_t blitWordsVerified;
    bool displayFenceVerified;
#endif
};

#if defined(ERHAI_S9_READBACK)
IOReturn prepareCopyClock(NativeAdrenoVm *vm)
{
    if (clockMapped) return kIOReturnSuccess;
    IOReturn status = clockPage.allocate(clockPageBytes, g830.gpu_context.outputBits(), false, clockPageBytes);
    if (status != kIOReturnSuccess) return status;
    uint64_t handle = 0;
    status = vm->map(&clockPage, 0, clockIova, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2, &handle);
    if (status != kIOReturnSuccess) clockPage.release();
    clockMapped = status == kIOReturnSuccess;
    return status;
}
#endif

uint32_t framePattern(size_t word)
{
    return uint32_t(word) * 0x9e3779b1u ^ 0xff48a25eu;
}

IOReturn submitFrameCopy(size_t bytes, FrameResult &result, size_t packetsPerBatch = defaultPacketsPerBatch,
                         bool measureWait = false, uint64_t inputIova = sourceIova, bool measureClock = false,
                         [[maybe_unused]] bool verifyDisplayFence = false)
{
    if (!packetsPerBatch || packetsPerBatch > maxPacketsPerBatch) return kIOReturnBadArgument;
    uint32_t copyHeader = 0, waitHeader = 0, eventHeader = 0;
    if (AdrenoPM4Type7(copyOpcode, 5, &copyHeader) != AdrenoPM4Success ||
        AdrenoPM4Type7(A8XX_PM4_CP_WAIT_MEM_WRITES, 0, &waitHeader) != AdrenoPM4Success ||
        AdrenoPM4Type7(A8XX_PM4_CP_EVENT_WRITE7, 1, &eventHeader) != AdrenoPM4Success) {
        return kIOReturnBadArgument;
    }

    uint32_t clockHeader = 0;
    constexpr size_t maxClockBatches = (frameBytes - 1) / chunkBytes / maxPacketsPerBatch + 1;
    static_assert(maxClockBatches * 2 * sizeof(uint64_t) <= clockPageBytes);
    uint64_t batchWall[maxClockBatches];
    size_t batch = 0;
    if (measureClock) {
        if (!clockMapped || !bytes || ((bytes - 1) / chunkBytes) / packetsPerBatch >= maxClockBatches ||
            AdrenoPM4Type7(A8XX_PM4_CP_EVENT_WRITE7, 3, &clockHeader) != AdrenoPM4Success)
            return kIOReturnBadArgument;
        memset(clockPage.mapping(), 0, clockPageBytes);
        const IOReturn status = clockPage.publishForDevice(0, clockPageBytes, true);
        if (status != kIOReturnSuccess) return status;
    }
    const uint64_t initialIrqs = measureWait ? g830.irq.fenceIrqs() : 0;
    const uint64_t start = nowUs();
    size_t offset = 0;
    while (offset < bytes) {
        uint32_t words[copyPacketWords * maxPacketsPerBatch + batchOverheadWords + clockBatchWords];
        size_t count = 0;
        const auto stamp = [&](size_t slot) {
            const uint64_t addr = clockIova + slot * sizeof(uint64_t);
            words[count++] = clockHeader;
            words[count++] = clockEvent;
            words[count++] = uint32_t(addr);
            words[count++] = uint32_t(addr >> 32);
            words[count++] = waitHeader;
        };
        if (measureClock) stamp(batch * 2);
        words[count++] = eventHeader;
        words[count++] = A8XX_EVENT_CACHE_INVALIDATE7;
        for (size_t packet = 0; packet < packetsPerBatch && offset < bytes; ++packet) {
            const size_t length = bytes - offset < chunkBytes ? bytes - offset : chunkBytes;
            const uint64_t src = inputIova + offset, dst = destinationIova + offset;
            words[count++] = copyHeader;
            words[count++] = uint32_t(length / sizeof(uint32_t));
            words[count++] = uint32_t(src);
            words[count++] = uint32_t(src >> 32);
            words[count++] = uint32_t(dst);
            words[count++] = uint32_t(dst >> 32);
            offset += length;
        }
        words[count++] = waitHeader;
        if (measureClock) stamp(batch * 2 + 1);
        result.step = 5;
        const uint64_t batchStart = measureClock ? nowUs() : 0;
#if defined(ERHAI_S9_READBACK)
        const auto ticket = verifyDisplayFence ? captureDisplayFenceGeneration() : 0;
#endif
        IOReturn status = g830.ring.submit(words, count, &result.fence);
        if (status != kIOReturnSuccess) return status;
        if (!result.fence) return kIOReturnIOError;
        result.step = 6;
        g830.fence.submitted(result.fence);
        if (measureWait) {
            A830WaitStats stats{};
            ++result.waitCalls;
            result.pollWaits += !g830.irq.attached() || g830.irq.off() || g830.irq.polled();
            const uint64_t waitStart = nowUs();
            status = g830.fence.waitNs(result.fence, 500000000, &stats);
            result.waitUs += nowUs() - waitStart;
            result.lateWakes += stats.late;
            result.wakes += stats.woken;
        } else {
            status = g830.fence.waitNs(result.fence, 500000000);
        }
        if (status != kIOReturnSuccess) return status;
#if defined(ERHAI_S9_READBACK)
        if (verifyDisplayFence) {
            result.displayFenceVerified = displayFenceCompleted(ticket, result.fence);
            if (!result.displayFenceVerified) return kIOReturnIOError;
        }
#endif
        if (measureClock) batchWall[batch++] = nowUs() - batchStart;
    }
    result.microseconds = nowUs() - start;
    if (measureWait) result.fenceIrqs = g830.irq.fenceIrqs() - initialIrqs;
    if (measureClock) {
        result.step = 7; // All DMA confirmed before inspecting the timestamp page.
        const IOReturn status = clockPage.acquireDeviceWrites(0, clockPageBytes);
        if (status != kIOReturnSuccess) return status;
        auto *stamps = static_cast<const volatile uint64_t *>(clockPage.mapping());
        uint64_t previous = 0, ticks = 0;
        for (size_t i = 0; i < batch; ++i) {
            const uint64_t begin = stamps[2 * i], end = stamps[2 * i + 1];
            const uint64_t limit = (batchWall[i] + 100) * NativeAdrenoTimer::frequencyHz() / 1000000;
            if (!begin || begin < previous || end <= begin || end - begin > limit)
                return kIOReturnIOError;
            previous = end;
            ticks += end - begin;
            result.batchWallUs += batchWall[i];
        }
        result.deviceUs = ticks * 1000000 / NativeAdrenoTimer::frequencyHz();
    }
    return kIOReturnSuccess;
}

IOReturn copyFrameRange(NativeAdrenoMemory &destinationMemory, size_t bytes, FrameResult &result,
                        bool measureClock = false, bool verifyDisplayFence = false)
{
    IOReturn status = submitFrameCopy(bytes, result, defaultPacketsPerBatch, false, sourceIova, measureClock,
                                     verifyDisplayFence);
    if (status != kIOReturnSuccess) return status;
    result.step = 7;
    status = destinationMemory.acquireDeviceWrites(0, bytes);
    if (status != kIOReturnSuccess) return status;
    auto *destination = static_cast<const uint32_t *>(destinationMemory.mapping());
    for (size_t i = 0; i < bytes / sizeof(uint32_t); ++i) {
        if (destination[i] != framePattern(i)) {
            result.mismatchWord = i;
            return kIOReturnIOError;
        }
    }
    result.verifiedBytes = bytes;
    return kIOReturnSuccess;
}

IOReturn runFrameCheck(FrameResult &result)
{
    auto *vm = g830.gpu_context.vm();
    if (!vm) return kIOReturnNotReady;
    result.step = 1;
    const unsigned bits = g830.gpu_context.outputBits();
    IOReturn status = frameSource.allocate(frameBytes, bits, false, frameBytes);
    if (status != kIOReturnSuccess) return status;
    result.step = 2;
    status = frameDestination.allocate(frameBytes, bits, false, frameBytes);
    if (status != kIOReturnSuccess) {
        frameSource.release();
        return status;
    }
    auto *source = static_cast<uint32_t *>(frameSource.mapping());
    for (size_t i = 0; i < frameBytes / sizeof(uint32_t); ++i) source[i] = framePattern(i);
    uint64_t sourceHandle = 0, destinationHandle = 0;
    result.step = 3;
    status = vm->map(&frameSource, 0, sourceIova, ArmSmmu4KRead, 0, 2, &sourceHandle);
    if (status == kIOReturnSuccess) {
        result.step = 4;
        status = vm->map(&frameDestination, 0, destinationIova, ArmSmmu4KRead | ArmSmmu4KWrite,
                         0, 2, &destinationHandle);
    }
    if (status != kIOReturnSuccess) return status;
    constexpr size_t smokeBytes = 4096;
    status = copyFrameRange(frameDestination, smokeBytes, result);
    if (status == kIOReturnSuccess) {
        // Change the already copied prefix so the full run must overwrite every word.
        auto *destination = static_cast<uint32_t *>(frameDestination.mapping());
        for (size_t i = 0; i < smokeBytes / sizeof(uint32_t); ++i) destination[i] = ~source[i];
        status = frameDestination.publishForDevice(0, smokeBytes, true);
        if (status == kIOReturnSuccess) status = copyFrameRange(frameDestination, frameBytes, result);
    }
    // Keep DMA targets pinned if submission or completion failed. The diagnostic
    // runs once, and temporary boot retains ownership of these pages until reset.
    if (status != kIOReturnSuccess && (result.step == 5 || result.step == 6)) return status;

    const IOReturn unmapDestination = vm->unmap(destinationHandle);
    const IOReturn unmapSource = vm->unmap(sourceHandle);
    if (unmapDestination == kIOReturnSuccess) frameDestination.release();
    if (unmapSource == kIOReturnSuccess) frameSource.release();
    if (status == kIOReturnSuccess) {
        result.step = 8;
        status = unmapDestination != kIOReturnSuccess ? unmapDestination : unmapSource;
    }
    return status;
}

#if defined(ERHAI_S9_READBACK)
#ifdef ERHAI_S9_COLOR_READBACK
IOReturn verifyS9Color(FrameResult &result)
{
    constexpr uint32_t color = 0xff18c060;
    constexpr size_t bytes = 4096;
    uint32_t commands[64];
    const size_t count = A830SelfTest::blitWords(destinationIova, bytes, color, commands, 64);
    result.blitAttempted = true;
    if (!count) return kIOReturnBadArgument;

    const auto ticket = captureDisplayFenceGeneration();
    result.step = 5;
    IOReturn status = g830.ring.submit(commands, count, &result.fence);
    if (status != kIOReturnSuccess) return status;
    if (!result.fence) return kIOReturnIOError;
    result.step = 6;
    g830.fence.submitted(result.fence);
    status = g830.fence.waitNs(result.fence, 100000000);
    if (status != kIOReturnSuccess || !displayFenceCompleted(ticket, result.fence))
        return status != kIOReturnSuccess ? status : kIOReturnIOError;

    result.step = 7;
    status = frameDestination.acquireDeviceWrites(0, bytes);
    if (status != kIOReturnSuccess) return status;
    const auto *pixels = static_cast<const volatile uint32_t *>(frameDestination.mapping());
    for (size_t i = 0; i < bytes / sizeof(uint32_t); ++i) {
        if (pixels[i] != color) return kIOReturnIOError;
        ++result.blitWordsVerified;
    }
    return kIOReturnSuccess;
}
#endif

IOReturn runS9Readback(FrameResult &result, bool measureClock)
{
    auto *vm = g830.gpu_context.vm();
    if (!g830.published || !vm) return kIOReturnNotReady;
    if (measureClock) {
        const IOReturn status = prepareCopyClock(vm);
        if (status != kIOReturnSuccess) return status;
    }
    constexpr size_t bytes = 4096;
    const unsigned bits = g830.gpu_context.outputBits();
    result.step = 1;
    IOReturn status = frameSource.allocate(bytes, bits, false, bytes);
    if (status != kIOReturnSuccess) return status;
    result.step = 2;
    status = frameDestination.allocate(bytes, bits, false, bytes);
    if (status != kIOReturnSuccess) {
        frameSource.release();
        return status;
    }

    auto *src = static_cast<uint32_t *>(frameSource.mapping());
    auto *dst = static_cast<uint32_t *>(frameDestination.mapping());
    for (size_t i = 0; i < bytes / sizeof(uint32_t); ++i) {
        src[i] = framePattern(i);
        dst[i] = ~src[i];
    }
    uint64_t sourceHandle = 0, destinationHandle = 0;
    result.step = 3;
    status = frameSource.publishForDevice(0, bytes, true);
    if (status == kIOReturnSuccess) status = frameDestination.publishForDevice(0, bytes, true);
    if (status == kIOReturnSuccess) {
        status = vm->map(&frameSource, 0, sourceIova, ArmSmmu4KRead, 0, 2, &sourceHandle);
    }
    if (status == kIOReturnSuccess) {
        result.step = 4;
        status = vm->map(&frameDestination, 0, destinationIova,
                         ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2, &destinationHandle);
    }
    if (status == kIOReturnSuccess) status = copyFrameRange(frameDestination, bytes, result, measureClock, true);
#ifdef ERHAI_S9_COLOR_READBACK
    if (status == kIOReturnSuccess && !measureClock) status = verifyS9Color(result);
#endif
    if (status != kIOReturnSuccess && (result.step == 5 || result.step == 6)) return status;

    const IOReturn unmapDestination = destinationHandle ? vm->unmap(destinationHandle) : kIOReturnSuccess;
    const IOReturn unmapSource = sourceHandle ? vm->unmap(sourceHandle) : kIOReturnSuccess;
    if (unmapDestination == kIOReturnSuccess) frameDestination.release();
    if (unmapSource == kIOReturnSuccess) frameSource.release();
    if (status != kIOReturnSuccess) return status;
    result.step = 8;
    return unmapDestination != kIOReturnSuccess ? unmapDestination : unmapSource;
}
#endif
}

#if defined(ERHAI_S9_READBACK)
extern "C" void erhai_gpu_s9_readback(char *buffer, unsigned capacity, bool measureClock)
{
    FrameResult result{};
    const IOReturn status = runS9Readback(result, measureClock);
    if (measureClock) {
        snprintf(buffer, capacity, "S9 HW result=0x%x fence=%u TS step=%u dev=%llu wall=%llu",
                 unsigned(status), result.fence, result.step, result.deviceUs, result.batchWallUs);
        return;
    }
    if (result.blitAttempted) {
        snprintf(buffer, capacity, "S9 HW result=0x%x fence=%u dma=%zu 2D=%zu/1024 step=%u",
                 unsigned(status), result.fence, result.verifiedBytes, result.blitWordsVerified, result.step);
        return;
    }
    snprintf(buffer, capacity, "S9 HW result=0x%x fence=%u bytes=%zu step=%u guard=%u",
             unsigned(status), result.fence, result.verifiedBytes, result.step, unsigned(result.displayFenceVerified));
}

// Read the existing bounded discovery telemetry exported by NativeAdrenoPublish.cpp.
struct NativeAdrenoAskerRecord { char name[20]; uint32_t reads; };
extern "C" NativeAdrenoAskerRecord native_adreno_metal_askers[64];
extern volatile uint32_t native_adreno_open_log_count;
extern volatile uint32_t native_adreno_mount_fail[4];
struct NativeAdrenoOpenRecord { char name[20]; uint32_t type, macf, res, attach, foreign; };
extern NativeAdrenoOpenRecord native_adreno_open_log[8];
extern NativeAdrenoClientRecord native_adreno_client_log[64];
extern volatile uint32_t erhai_s9_backboard_gpu[4];
extern volatile uint64_t erhai_s9_backboard_first_error;
/* Display-side swap verdict (NativeLegacyDisplay::validateSwap, recorded in LegacyDisplayProbe.cpp). A black desktop has to be
 * separated into "the compositor's swap was refused" and "no swap ever arrived", and the reject reason names the exact test that
 * failed: 1 prerequisites, 2 surface slot/layer state, 3 rectangles, 4 surface format/geometry, 5 blank swap. */
extern "C" volatile uint32_t native_legacy_swap_accepted_count, native_legacy_swap_rejected_count;
extern "C" volatile uint32_t native_legacy_rej_reason, native_legacy_rej_state[3], native_legacy_rej_options[3];
extern "C" volatile uint32_t native_legacy_rej_size[2];
extern "C" volatile uint64_t native_legacy_rej_surface[7];
extern "C" char native_legacy_rej_class[32];
/* What the plane of an accepted swap holds: [0] per-mille opaque alpha bytes, [1] first pixel word, [2] width | height<<16. */
extern "C" volatile uint32_t native_legacy_plane_probe[5];
extern "C" uint32_t native_legacy_dpu_src_format(uint32_t);
extern "C" uint32_t native_legacy_dpu_read(uint32_t, uint32_t);
extern "C" uint64_t native_legacy_dpu_src_address(uint32_t);
extern "C" uint64_t native_legacy_framebuffer_physical;
extern "C" volatile uint32_t native_legacy_copy_paths[4];
extern "C" volatile uint32_t native_legacy_dpu_pipes;
extern "C" volatile uint32_t native_legacy_dpu_repairs;
extern "C" uint32_t native_legacy_dpu_scan_mask(unsigned, unsigned);
extern "C" volatile uint64_t native_legacy_copy_n, native_legacy_copy_last, native_legacy_copy_max, native_legacy_copy_bytes_last;
extern "C" volatile uint32_t native_legacy_b3a8_ready;
extern "C" uint32_t native_legacy_b3a8_copy[6];
extern "C" volatile uint64_t native_legacy_frame_validation, native_legacy_frame_mapping;
extern "C" volatile uint32_t native_legacy_b3a8_stage;
/* The brightness service's counters, filled in by ErhaiBacklight.inc in the display object. */
extern "C" volatile uint32_t erhai_backlight_stats[24];
extern "C" volatile uint32_t native_legacy_display_props_calls,native_legacy_display_props_keys;
extern "C" volatile uint32_t native_legacy_display_props_by_key[4];
extern "C" volatile uint32_t erhai_backlight_nits_dict, erhai_backlight_nits_single, erhai_backlight_nits_raw;
extern "C" volatile uint32_t erhai_display_nits_requests;
extern "C" volatile uint32_t erhai_backlight_fade_fallbacks;

/* Panel backlight, milestone A: one KTZ8868 register read over GENI I2C and nothing written to the panel. The device tree puts the chip at
 * address 0x11 on two buses - the I2C hub's SE0 (i2c@980000, GCC_QUPV3_I2C_S0_CLK 63, core 62, wrapper s_ahb 83) and GENI SE3 of wrap2
 * (i2c@88c000, GCC_QUPV3_WRAP2_S3_CLK 115) - one per panel variant, so both are tried and the one that acknowledges is the populated chip.
 * The transport, the register offsets and the level encoding are the ones the upstream sheng backlight service uses
 * (GeniI2c.c, AppleARMBacklight.cpp) and mainline's ktz8866 driver: BL_BRT_LSB 0x04 holds the low three bits of an 11-bit level, BL_BRT_MSB
 * 0x05 the upper eight, and kinetic,enable-lcd-bias is LCD_BIAS_CFG1 (0x09) = 0x9F. Nothing here waits on an interrupt: the engine is fed
 * its own status in a bounded polling loop, so a missing chip costs milliseconds and never hangs the boot page. */
struct BlBus {uint64_t se;uint32_t voteReg,voteMask;uint32_t halt[3];unsigned halts;};
static const BlBus blBuses[2] = {
    {0x00980000ull, 0x52008u, (1u << 10) | (1u << 8) | (1u << 7), {0x17004u, 0x23004u, 0x23000u}, 3},
    {0x0088c000ull, 0x52010u, (1u << 7), {0x1e3b8u}, 1},
};
enum {BlOk = 0, BlErrMap, BlErrBus, BlErrTimeout, BlErrState, BlErrFirmware, BlErrClock, BlErrNoData};

/* The kernel's busy-wait, declared here because this unit reaches it through no header of its own. */
extern "C" void IODelay(unsigned int microseconds);
/* The boot-argument reader, same reason. */
extern "C" int PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg_size);

static IOMemoryMap *blMap(uint64_t physical, uint64_t size) {
    IOMemoryDescriptor *range = IOMemoryDescriptor::withPhysicalAddress(physical, size, kIODirectionOutIn);
    if (!range) return nullptr;
    IOMemoryMap *map = range->map(kIOMapInhibitCache);
    range->release();
    return map;
}
static inline uint32_t blRd(volatile uint32_t *base, uint32_t reg) {return base[reg / 4];}
static inline void blWr(volatile uint32_t *base, uint32_t reg, uint32_t value) {
    base[reg / 4] = value;
    __asm__ volatile("dsb sy" ::: "memory");
}
/* The engine's own setup, as geni_i2c_prepare does it: refuse unless the boot loader's I2C firmware, clock and SCL timing are in place, then
 * select FIFO mode with 8-bit packing and enable exactly the status bits this loop reads. */
static unsigned blPrepare(volatile uint32_t *se, uint32_t *detail) {
    const uint32_t firmware = blRd(se, 0x68), clock = blRd(se, 0x48);
    *detail = ((firmware >> 8) & 0xFFu) << 16 | (clock & 0xFFFFu);
    if (((firmware >> 8) & 0xFFu) != 3u) return BlErrFirmware;
    if ((blRd(se, 0x64) & 1u) || !(clock & 1u) || !blRd(se, 0x278)) return BlErrClock;
    blWr(se, 0x258, 0);
    blWr(se, 0x260, 0x7f8feu); blWr(se, 0x264, 0xffefeu);
    blWr(se, 0x284, 0x7f8feu); blWr(se, 0x288, 0xffefeu);
    blWr(se, 0x254, 0);
    blWr(se, 0x80c, 0);
    blWr(se, 0x618, 0xFFFFFFFFu);
    blWr(se, 0x614, (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 4) | (1u << 5) | (0x3Fu << 9) | (1u << 30));
    blWr(se, 0xe1c, blRd(se, 0xe1c) | (1u << 2));
    return BlOk;
}
/* A register read is a one-byte write of {register} that holds the stop condition, then a one-byte read; both transfers report through
 * M_IRQ_STATUS, which this loop reads and clears itself. */
static unsigned blReadRegister(volatile uint32_t *se, uint32_t address, uint32_t reg, uint32_t *value) {
    const uint32_t errors = (1u << 1) | (1u << 2) | (1u << 3) | (0x3Fu << 9);
    blWr(se, 0x80c, 0);
    blWr(se, 0x618, 0xFFFFFFFFu);
    blWr(se, 0x26c, 1);
    blWr(se, 0x600, (1u << 27) | (address << 9) | (1u << 2));
    blWr(se, 0x80c, 1);
    unsigned phase = 1;
    for (unsigned spin = 0; spin < 500; ++spin) {
        const uint32_t status = blRd(se, 0x610);
        if (status) blWr(se, 0x618, status);
        if (status & errors) {blWr(se, 0x80c, 0); return BlErrBus;}
        if (phase == 1) {
            if (status & (1u << 30)) {blWr(se, 0x700, reg); blWr(se, 0x80c, 0); phase = 2;}
            if (!(status & 1u)) {IODelay(40); continue;}
            if (phase == 1) {blWr(se, 0x80c, 0); return BlErrState;}
        }
        if (!(status & 1u)) {IODelay(40); continue;}
        if (phase == 2) {blWr(se, 0x270, 1); blWr(se, 0x600, (2u << 27) | (address << 9)); phase = 3; IODelay(40); continue;}
        if (!(blRd(se, 0x804) & 0x1ffffffu)) return BlErrNoData;
        *value = blRd(se, 0x780) & 0xFFu;
        return BlOk;
    }
    blWr(se, 0x80c, 0);
    blWr(se, 0x604, 1u << 2);
    IODelay(200);
    blWr(se, 0x604, 1u << 1);
    IODelay(200);
    return BlErrTimeout;
}
/* A register write is a two-byte write {register, value}: the data goes in when the engine asks for it, and the command ends on CMD_DONE. */
static unsigned blWriteRegister(volatile uint32_t *se, uint32_t address, uint32_t reg, uint32_t value) {
    const uint32_t errors = (1u << 1) | (1u << 2) | (1u << 3) | (0x3Fu << 9);
    blWr(se, 0x80c, 0);
    blWr(se, 0x618, 0xFFFFFFFFu);
    blWr(se, 0x26c, 2);
    blWr(se, 0x600, (1u << 27) | (address << 9));
    blWr(se, 0x80c, 1);
    bool sent = false;
    for (unsigned spin = 0; spin < 500; ++spin) {
        const uint32_t status = blRd(se, 0x610);
        if (status) blWr(se, 0x618, status);
        if (status & errors) {blWr(se, 0x80c, 0); return BlErrBus;}
        if (!sent && (status & (1u << 30))) {blWr(se, 0x700, reg | (value << 8)); blWr(se, 0x80c, 0); sent = true;}
        if (status & 1u) {
            if (!sent) {blWr(se, 0x80c, 0); return BlErrState;}
            return BlOk;
        }
        IODelay(40);
    }
    blWr(se, 0x80c, 0);
    blWr(se, 0x604, 1u << 2);
    IODelay(200);
    blWr(se, 0x604, 1u << 1);
    IODelay(200);
    return BlErrTimeout;
}
/* One bus: vote its engine's clocks, wait out any gated branch, then read the controller's identity, enable, bias and level registers. */
static bool blBusRow(unsigned bus, char *out, unsigned capacity) {
    const BlBus &b = blBuses[bus];
    IOMemoryMap *gcc = blMap(0x100000ull, 0x60000ull), *se = blMap(b.se, 0x4000ull);
    if (!gcc || !se) {
        snprintf(out, capacity, "BL %c map-fail", 'A' + (int)bus);
        if (se) {se->release();}
        if (gcc) {gcc->release();}
        return false;
    }
    volatile uint32_t *g = reinterpret_cast<volatile uint32_t *>(gcc->getVirtualAddress());
    volatile uint32_t *s = reinterpret_cast<volatile uint32_t *>(se->getVirtualAddress());
    const uint32_t before = blRd(g, b.voteReg);
    blWr(g, b.voteReg, before | b.voteMask);
    unsigned gated = 0;
    for (unsigned i = 0; i < b.halts; ++i) {
        if (blRd(g, b.halt[i]) & 2u) continue;
        unsigned us = 0;
        while ((blRd(g, b.halt[i]) & 0x80000000u) && us < 200) {IODelay(1); ++us;}
        if (us >= 200) ++gated;
    }
    uint32_t detail = 0;
    unsigned result = blPrepare(s, &detail);
    uint32_t regs[5] = {0, 0, 0, 0, 0};
    static const uint32_t wanted[5] = {0x01, 0x08, 0x09, 0x04, 0x05};
    unsigned step = 0;
    if (result == BlOk)
        for (unsigned i = 0; i < 5; ++i) {
            uint32_t value = 0;
            result = blReadRegister(s, 0x11, wanted[i], &value);
            if (result != BlOk) {step = i + 1; break;}
            regs[i] = value;
        }
    /* Milestone B, opt-in: sheng-bl-level=<0..2047> writes that level to the controller, reads it back and leaves it there, so the panel
     * dims where the user can see it and the row carries both the value written and the one the chip reports. Every other boot stays a read. */
    static unsigned requestedLevel = 0;
    static bool requestedRead = false;
    if (!requestedRead) {requestedRead = true; unsigned v = 0; PE_parse_boot_argn("sheng-bl-level", &v, sizeof v); requestedLevel = v;}
    unsigned oldLevel = 0, readback = 0, cfg1 = 0, cfg2 = 0;
    if (result == BlOk && requestedLevel) {
        oldLevel = (regs[4] << 3) | (regs[3] & 7u);
        const unsigned target = requestedLevel > 2047u ? 2047u : requestedLevel;
        uint32_t lsb = 0, msb = 0, c1 = 0, c2 = 0;
        if ((result = blWriteRegister(s, 0x11, 0x04, target & 7u)) == BlOk &&
            (result = blWriteRegister(s, 0x11, 0x05, (target >> 3) & 0xFFu)) == BlOk &&
            (result = blReadRegister(s, 0x11, 0x04, &lsb)) == BlOk &&
            (result = blReadRegister(s, 0x11, 0x05, &msb)) == BlOk &&
            (result = blReadRegister(s, 0x11, 0x02, &c1)) == BlOk &&
            (result = blReadRegister(s, 0x11, 0x03, &c2)) == BlOk) {
            readback = (msb << 3) | (lsb & 7u);
            /* BL_CFG1/BL_CFG2 decide how the chip dims: if the level reads back but the panel does not change, these two say whether it is
             * following the register at all or still dimming by PWM. */
            cfg1 = c1; cfg2 = c2;
        } else
            step = 6;
    }
    if (result == BlOk && readback)
        snprintf(out, capacity, "BL %c %u>%u rd=%u cfg=%02x%02x en=%02x b=%02x", 'A' + (int)bus, oldLevel, requestedLevel, readback,
                 cfg1, cfg2, regs[1], regs[2]);
    else if (result == BlOk)
        snprintf(out, capacity, "BL %c dev=%02x en=%02x bias=%02x lvl=%u", 'A' + (int)bus, regs[0], regs[1], regs[2],
                 (regs[4] << 3) | (regs[3] & 7u));
    else
        snprintf(out, capacity, "BL %c err=%u@%u fw=%05x vote=%x gate=%u", 'A' + (int)bus, result, step, detail, before, gated);
    se->release();
    gcc->release();
    return result == BlOk;
}

extern "C" void erhai_gpu_s9_client_banner(char *buffer, unsigned capacity, unsigned counters)
{
    if (counters == 7) {
        const auto validation = __atomic_load_n(&native_legacy_frame_validation, __ATOMIC_RELAXED);
        const auto mapping = __atomic_load_n(&native_legacy_frame_mapping, __ATOMIC_RELAXED);
        const char *const results[] = {"none", "blocked", "failed", "ok", "gpu", "range"};
        const auto result = uint32_t(mapping >> 32);
        const auto verdict = int(validation >> 48) - 1;
        snprintf(buffer, capacity, "FB fmt=%08x p=%u v=%d map=%08x/%s",
                 uint32_t(validation), uint32_t(validation >> 32) & 0xffff, verdict,
                 uint32_t(mapping), result < sizeof(results) / sizeof(results[0]) ? results[result] : "?");
        return;
    }
    if (counters == 8) {
        if (__atomic_load_n(&native_legacy_b3a8_ready, __ATOMIC_ACQUIRE)) {
            const auto *copy = native_legacy_b3a8_copy;
            snprintf(buffer, capacity, "B3A8 cp=%x/%u sf=%u/%x mid=%08x/%08x",
                     copy[0], copy[1], copy[2], copy[3], copy[4], copy[5]);
        } else if (__atomic_load_n(&native_legacy_b3a8_stage, __ATOMIC_RELAXED) == 0) {
            /* No two-plane frame ever arrived, so this row carries the copy cost instead: counter ticks at 24 MHz, so us = t/24. */
            /* The copy cost and the two VIG fetch formats: a format whose colour bytes are already B-G-R is what lets the GPU client
             * copy the surface untouched. */
            /* Copy cost per frame and the live channel order: with u=03000102 the surface is copied verbatim (and handed to the GPU). */
            const uint64_t ticks = __atomic_load_n(&native_legacy_copy_last, __ATOMIC_RELAXED);
            const uint64_t frames = __atomic_load_n(&native_legacy_copy_n, __ATOMIC_RELAXED);
            /* u = pipe 0 first-rectangle unpack, w = pipe 0 second-rectangle unpack, z = pipes 2 and 3 (read only): a seam down the
             * middle means one of these still carries the boot loader's B,G,R,A value. */
            snprintf(buffer, capacity, "CPY n=%u %ums u=%x v=%x d=%x f=%u",
                     unsigned(frames), unsigned(ticks / 24000), native_legacy_dpu_read(0, 0x34u),
                     native_legacy_dpu_scan_mask(0, 4), native_legacy_dpu_scan_mask(4, 10),
                     __atomic_load_n(&native_legacy_dpu_repairs, __ATOMIC_RELAXED));
        } else {
            const char *const stages[] = {"unseen", "rejected", "queued", "blocked", "map-fail", "mapped", "gpu", "sample-range"};
            const auto stage = __atomic_load_n(&native_legacy_b3a8_stage, __ATOMIC_RELAXED);
            snprintf(buffer, capacity, "B3A8 %s", stage < sizeof(stages) / sizeof(stages[0]) ? stages[stage] : "?");
        }
        return;
    }
    unsigned bb_opens = 0, bb_refused = 0, bb_last_refusal = 0;
    for (const auto &client : native_adreno_client_log) {
        if (strncmp(client.name, "backboardd", sizeof(client.name)) == 0) {
            bb_opens = __atomic_load_n(&client.opens, __ATOMIC_RELAXED);
            bb_refused = __atomic_load_n(&client.refused, __ATOMIC_RELAXED);
            bb_last_refusal = __atomic_load_n(&client.last_refusal, __ATOMIC_RELAXED);
            break;
        }
    }
    if (counters == 6) {
        const auto failure = __atomic_load_n(&erhai_s9_backboard_first_error, __ATOMIC_RELAXED);
        if (!failure) {
            const auto count = __atomic_load_n(&native_adreno_open_log_count, __ATOMIC_RELAXED);
            const unsigned retained = count < 8 ? count : 8;
            for (unsigned offset = 0; offset < retained; ++offset) {
                const auto &entry = native_adreno_open_log[(count - 1 - offset) % 8];
                const auto type = __atomic_load_n(&entry.type, __ATOMIC_RELAXED);
                if (type != NativeAdrenoPluginOpenType ||
                    strncmp(entry.name, "backboardd", sizeof(entry.name)) != 0)
                    continue;
#ifdef ERHAI_STANDARD_GPU_PERMISSIONS
                snprintf(buffer, capacity, "GPU BB t=%x a=%u o=%u",
                         type, __atomic_load_n(&entry.attach, __ATOMIC_RELAXED), bb_opens);
#else
                snprintf(buffer, capacity, "GPU BB t=%x a=%u o=%u g=%u/%u",
                         type, __atomic_load_n(&entry.attach, __ATOMIC_RELAXED), bb_opens,
                         __atomic_load_n(&native_sandbox_grant_grants, __ATOMIC_RELAXED),
                         __atomic_load_n(&native_sandbox_grant_services, __ATOMIC_RELAXED));
#endif
                return;
            }
        }
        if (failure) {
#ifdef ERHAI_STANDARD_GPU_PERMISSIONS
            snprintf(buffer, capacity, "GPU BB o=%u m=%u rc=%x",
                     bb_opens, uint32_t(failure >> 32), uint32_t(failure));
#else
            snprintf(buffer, capacity, "GPU BB o=%u g=%u/%u m=%u rc=%x", bb_opens,
                     __atomic_load_n(&native_sandbox_grant_grants, __ATOMIC_RELAXED),
                     __atomic_load_n(&native_sandbox_grant_services, __ATOMIC_RELAXED),
                     uint32_t(failure >> 32), uint32_t(failure));
#endif
            return;
        }
        /* No failure and no backboardd open record to report: say instead what the display made of the compositor's swaps. */
        const unsigned accepted = __atomic_load_n(&native_legacy_swap_accepted_count, __ATOMIC_RELAXED);
        const unsigned rejected = __atomic_load_n(&native_legacy_swap_rejected_count, __ATOMIC_RELAXED);
        const unsigned reason = __atomic_load_n(&native_legacy_rej_reason, __ATOMIC_RELAXED);
        if (reason == 4) {
            /* geometry first, then the format/plane pair nativeBgra() tests, then the surface's class: a slot that does not hold an
             * IOSurface at all would mean the request layout this validator reads does not match what the compositor sent. */
            const auto word = [](volatile uint64_t &cell) {return __atomic_load_n(&cell, __ATOMIC_RELAXED);};
            snprintf(buffer, capacity, "SW a=%u r=%u rs=4 %ux%u f=%x p=%u %.10s",
                     accepted, rejected,
                     uint32_t(word(native_legacy_rej_surface[0])), uint32_t(word(native_legacy_rej_surface[1])),
                     uint32_t(word(native_legacy_rej_surface[2])), uint32_t(word(native_legacy_rej_surface[3])),
                     native_legacy_rej_class);
        } else if (__atomic_load_n(&native_legacy_rej_surface[2], __ATOMIC_RELAXED) == 0x26424741u) {
            /* The compositor's one-plane compressed spelling: report the stride, allocation and descriptor it really carries. */
            const auto cell = [](volatile uint64_t &v) {return __atomic_load_n(&v, __ATOMIC_RELAXED);};
            snprintf(buffer, capacity, "SW a=%u r=%u f=26424741 s=%x a=%x b=%x",
                     accepted, rejected, uint32_t(cell(native_legacy_rej_surface[4])),
                     uint32_t(cell(native_legacy_rej_surface[5])), uint32_t(cell(native_legacy_rej_surface[6])));
        } else {
            /* Accepted: the plane's geometry and whether its fourth byte is opaque everywhere (32-bit BGRA) or not (packed 10-bit). */
            const uint32_t geometry = __atomic_load_n(&native_legacy_plane_probe[2], __ATOMIC_RELAXED);
            const uint32_t mode = __atomic_load_n(&native_legacy_plane_probe[3], __ATOMIC_RELAXED);
            snprintf(buffer, capacity, "SW a=%u r=%u %ux%u d=%ux%u al=%u p=%x",
                     accepted, rejected, geometry & 0xFFFF, geometry >> 16,
                     mode & 0xFFFF, mode >> 16,
                     __atomic_load_n(&native_legacy_plane_probe[0], __ATOMIC_RELAXED),
                     __atomic_load_n(&native_legacy_plane_probe[1], __ATOMIC_RELAXED));
        }
        return;
    }
    if (counters == 5) {
        snprintf(buffer, capacity, "GPU BB o=%u s=%u e=%u r=%u l=%x", bb_opens,
                 __atomic_load_n(&erhai_s9_backboard_gpu[0], __ATOMIC_RELAXED),
                 __atomic_load_n(&erhai_s9_backboard_gpu[1], __ATOMIC_RELAXED),
                 bb_refused, bb_last_refusal);
        return;
    }
    if (counters == 1) {
        const auto submissions = __atomic_load_n(&adreno830_status.submits, __ATOMIC_RELAXED);
        const uint32_t completedFence = g830.fence.completed();
        const auto timeouts = __atomic_load_n(&adreno830_status.wait_timeouts, __ATOMIC_RELAXED);
        const auto openChecks = __atomic_load_n(&native_adreno_open_log_count, __ATOMIC_RELAXED);
        const auto mountError = __atomic_load_n(&native_adreno_mount_fail[1], __ATOMIC_RELAXED);
        snprintf(buffer, capacity, "GPU submit=%llu fence=%u timeout=%llu open=%u mErr=%x",
                 (unsigned long long)submissions, completedFence,
                 (unsigned long long)timeouts, openChecks, mountError);
        return;
    }

    char rows[3][Adreno830StatusRowBytes] = {};
    const bool hasReport = native_adreno_report_rows(rows) == 3;
    if (counters == 2 || counters == 3) {
        /* Row A reads the controller over I2C directly; row B reports the brightness service when one is running (sheng-backlight=1), so a
         * boot shows both the wire-level answer and what CoreBrightness is doing with it. */
        static char cached[Adreno830StatusRowBytes];
        static unsigned attempts;
        static bool settled;
        if (counters == 3) {
            /* Is the brightness service visible as AppleARMBacklight from inside the kernel (m), and has anything asked the framebuffer
             * itself for a brightness (d = calls/keys)? CoreBrightness reaches a backlight through setProperties; a zero request count with
             * a visible service means it decided not to use it, and requests arriving at the framebuffer would say it addresses that. */
            static unsigned matching = 0, probes = 0;
            if (!matching && probes < 5) {
                ++probes;
                OSDictionary *match = IOService::serviceMatching("AppleARMBacklight");
                if (match) {
                    OSIterator *iterator = IOService::getMatchingServices(match);
                    if (iterator) {
                        while (iterator->getNextObject()) ++matching;
                        iterator->release();
                    }
                    match->release();
                }
            }
            snprintf(buffer, capacity, "BL s %u rq=%u sg=%u gr=%u p=%u w=%u",
                     __atomic_load_n(&erhai_backlight_stats[0], __ATOMIC_RELAXED),
                     __atomic_load_n(&erhai_backlight_stats[1], __ATOMIC_RELAXED),
                     __atomic_load_n(&erhai_backlight_stats[8], __ATOMIC_RELAXED),
                     __atomic_load_n(&erhai_backlight_stats[10], __ATOMIC_RELAXED),
                     __atomic_load_n(&erhai_backlight_stats[9], __ATOMIC_RELAXED),
                     __atomic_load_n(&erhai_backlight_stats[2], __ATOMIC_RELAXED));
            return;
        }
        unsigned service = 0;
        PE_parse_boot_argn("sheng-backlight", &service, sizeof service);
        if (service == 1) {
            // The service owns the GENI engines, so its diagnostics must not start parallel transfers.
            snprintf(buffer, capacity, "BL A boot=%u last=%u err=%u cut=%u",
                     __atomic_load_n(&erhai_backlight_stats[7], __ATOMIC_RELAXED),
                     __atomic_load_n(&erhai_backlight_stats[2], __ATOMIC_RELAXED),
                     __atomic_load_n(&erhai_backlight_stats[3], __ATOMIC_RELAXED),
                     __atomic_load_n(&erhai_backlight_fade_fallbacks, __ATOMIC_RELAXED));
            return;
        }
        if (!settled) {
            ++attempts;
            settled = blBusRow(0, cached, sizeof cached) || attempts >= 3;
        }
        snprintf(buffer, capacity, "%s", cached);
        return;
    }
    if (counters == 0) {
        /* Upstream brightness-nits requests by entry point and the last raw service value. */
        snprintf(buffer, capacity, "BL N d=%u s=%u fb=%u raw=%x",
                 __atomic_load_n(&erhai_backlight_nits_dict, __ATOMIC_RELAXED),
                 __atomic_load_n(&erhai_backlight_nits_single, __ATOMIC_RELAXED),
                 __atomic_load_n(&erhai_display_nits_requests, __ATOMIC_RELAXED),
                 __atomic_load_n(&erhai_backlight_nits_raw, __ATOMIC_RELAXED));
        return;
    }
    if (counters == 0 && hasReport && strncmp(rows[2], "CLI ", 4) == 0) {
        snprintf(buffer, capacity, "GPU %s", rows[2]);
    } else {
        unsigned total = 0, springboard = 0, backboard = 0;
        for (const auto &asker : native_adreno_metal_askers) {
            const unsigned reads = __atomic_load_n(&asker.reads, __ATOMIC_RELAXED);
            total += reads;
            if (strncmp(asker.name, "SpringBoard", sizeof(asker.name)) == 0) springboard += reads;
            if (strncmp(asker.name, "backboardd", sizeof(asker.name)) == 0) backboard += reads;
        }
        const auto openChecks = __atomic_load_n(&native_adreno_open_log_count, __ATOMIC_RELAXED);
        if (openChecks) {
            const auto &last = native_adreno_open_log[(openChecks - 1) % 8];
            snprintf(buffer, capacity, "GPU OPEN reads=%u SB=%u BB=%u last=%.16s/%x",
                     total, springboard, backboard, last.name,
                     __atomic_load_n(&last.type, __ATOMIC_RELAXED));
        } else {
            snprintf(buffer, capacity, "GPU OPEN checks=0 reads=%u SB=%u BB=%u", total, springboard, backboard);
        }
    }
}
#endif

extern "C" void erhai_gpu_frame_probe(char *buffer, unsigned capacity)
{
    FrameResult result{};
    const IOReturn status = runFrameCheck(result);
    snprintf(buffer, capacity, "FRAME result=0x%x step=%u fence=%u us=%llu verified_bytes=%zu mismatch_word=%zu\n",
             unsigned(status), result.step, result.fence, result.microseconds,
             result.verifiedBytes, result.mismatchWord);
}
