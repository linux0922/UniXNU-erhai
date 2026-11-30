#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/task.h>

extern "C" volatile uint64_t native_legacy_object;

namespace {
constexpr unsigned flipVig[] = {0x4000, 0x6000, 0x8000, 0xa000};
constexpr unsigned ctl0Flush = 0x15018;
constexpr uint32_t vigFlushMask = (1u << 18) | 7u;
constexpr uint32_t originalAddress = 0xfc800000;
constexpr size_t flipWidth = 3392, flipHeight = 2400;
#if !defined(ERHAI_DPU_PAUSE_TEST) && !defined(ERHAI_DPU_REFLUSH_ONLY) && !defined(ERHAI_DPU_TIMING_CYCLE)
constexpr size_t flipBytes = flipWidth * flipHeight * sizeof(uint32_t);
IOBufferMemoryDescriptor *retainedFlipBuffer;

struct DpuFlipResult {
    unsigned stage, firstFrames, restoreFrames;
    uint32_t address;
    bool restored;
};
#endif

#ifndef ERHAI_DPU_IDENTITY_SWITCH
bool displayRouteAllowsPhysical()
{
    auto *mapping = mapReadOnly(0x15000000, 0x100000);
    if (!mapping) return false;
    const auto *smmu = reinterpret_cast<const volatile uint8_t *>(mapping->getVirtualAddress());
    const bool physical =
        dpuRead(smmu, 0x20) == 0x4c017e84 && dpuRead(smmu, 0x24) == 0x60000053 &&
        !(dpuRead(smmu, 0) & (1u << 3)) &&
        dpuRead(smmu, 0x80c) == 0x80020800 && dpuRead(smmu, 0xc0c) == 3 &&
        dpuRead(smmu, 0x100c) == 0x0001f000 && !(dpuRead(smmu, 0x83000) & 1u);
    mapping->release();
    return physical;
}
#endif

bool allVigAt(const volatile uint8_t *base, uint32_t address)
{
    for (const auto offset : flipVig)
        if (dpuRead(base, offset + 0x14) != address) return false;
    return true;
}

bool expectedDisplay(const volatile uint8_t *base)
{
    if (dpuRead(base, 0) != 0xc0000000 || dpuRead(base, 0x150f4) != 6 ||
        dpuRead(base, 0x150fc) != 0xf0000 ||
        dpuRead(base, dsi[0] + timingEnable) != 1 || dpuRead(base, dsi[1] + timingEnable) != 1 ||
        dpuRead(base, ctl0Flush) || !allVigAt(base, originalAddress)) return false;
    for (size_t index = 0; index < 4; ++index) {
        const auto offset = flipVig[index];
        if (dpuRead(base, offset) != ((flipHeight << 16) | (flipWidth / 4)) ||
            dpuRead(base, offset + 0x08) != index * (flipWidth / 4) ||
            dpuRead(base, offset + 0x24) != flipWidth * sizeof(uint32_t) ||
            dpuRead(base, offset + 0x30) != 0x237ff ||
            dpuRead(base, offset + 0x38) != 0x80000000) return false;
    }
    return true;
}

void selectFlipAddress(volatile uint8_t *base, uint32_t address);

#ifdef ERHAI_DPU_PAUSE_TEST
constexpr unsigned haltRequest = 0x200, haltAck = 0x204;
constexpr uint32_t vigXinMask = 0x1111;

struct DpuPauseResult {
    unsigned stage;
    uint32_t ack, restoredAck, request, leftFrames, rightFrames, pendingError, sourceError;
    bool flushIssued;
    uint32_t flushReadback;
    uint32_t entry[2], exit[2];
};

struct BlankWindow {
    uint32_t first, end;
};

bool readBlankWindow(const volatile uint8_t *intf, BlankWindow &window)
{
    const auto cfg = dpuRead(intf, 4);
    const auto width = dpuRead(intf, 8) >> 16;
    const auto period = dpuRead(intf, 0xc);
    const auto start = dpuRead(intf, 0x1c);
    const auto end = dpuRead(intf, 0x24);
    if (!width || !period || period % width || start >= end || end >= period ||
        (cfg & (1u << 30)) || (end - start + 1) / width != flipHeight) return false;
    const auto prefetch = cfg & (1u << 31) ? dpuRead(intf, 0x170) : period;
    if (!prefetch || prefetch > period || prefetch <= end) return false;
    // Use whole lines after active video and before the next programmed fetch.
    window = {end / width + 4, prefetch / width};
    return window.end > window.first + 24;
}

bool sampleBlank(const volatile uint8_t *mdp, const BlankWindow (&windows)[2],
                 uint32_t (&lines)[2], unsigned margin)
{
    for (size_t i = 0; i < 2; ++i) lines[i] = dpuRead(mdp, dsi[i] + lineCount);
    return lines[0] >= windows[0].first && lines[0] < windows[0].end - margin &&
           lines[1] >= windows[1].first && lines[1] < windows[1].end - margin;
}

uint32_t waitVigAck(const volatile uint8_t *vbif, uint32_t expected)
{
    for (unsigned i = 0; i < 200; ++i) {
        const auto ack = dpuRead(vbif, haltAck);
        if ((ack & vigXinMask) == expected) return ack;
        IODelay(10);
    }
    return dpuRead(vbif, haltAck);
}

void writeHaltRequest(volatile uint8_t *vbif, uint32_t value)
{
    *reinterpret_cast<volatile uint32_t *>(vbif + haltRequest) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}

IOReturn pauseAction(OSObject *, void *context, void *, void *, void *)
{
    auto &result = *static_cast<DpuPauseResult *>(context);
    result.stage = 1;
    if (!displayRouteAllowsPhysical()) return kIOReturnNotReady;
    auto *mdpMemory = IODeviceMemory::withRange(erhaiMdpBase, erhaiMdpBytes);
    auto *display = mdpMemory ? mdpMemory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (mdpMemory) mdpMemory->release();
    if (!display || !display->getVirtualAddress()) {
        if (display) display->release();
        return kIOReturnNoMemory;
    }
    auto *mdp = reinterpret_cast<volatile uint8_t *>(display->getVirtualAddress());
    if (!expectedDisplay(mdp)) {
        display->release();
        return kIOReturnNotReady;
    }

    auto *memory = IODeviceMemory::withRange(0x0aeb0000, 0x2008);
    auto *mapping = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (memory) memory->release();
    if (!mapping || !mapping->getVirtualAddress()) {
        if (mapping) mapping->release();
        display->release();
        return kIOReturnNoMemory;
    }
    auto *vbif = reinterpret_cast<volatile uint8_t *>(mapping->getVirtualAddress());
    result.stage = 2;
    const auto request = dpuRead(vbif, haltRequest);
    result.request = request;
    result.ack = dpuRead(vbif, haltAck);
    result.pendingError = dpuRead(vbif, 0x190);
    result.sourceError = dpuRead(vbif, 0x194);
    IOReturn status = kIOReturnNotReady;
    if (dpuRead(vbif, 0) == 0x10000000 && !request && !(result.ack & vigXinMask) &&
        !result.pendingError && !result.sourceError) {
        BlankWindow windows[2]{};
        if (!readBlankWindow(mdp + dsi[0], windows[0]) ||
            !readBlankWindow(mdp + dsi[1], windows[1])) {
            mapping->release();
            display->release();
            return kIOReturnUnsupported;
        }
        uint64_t frequency;
        __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
        const auto began = dpuTicks();
        while (!sampleBlank(mdp, windows, result.entry, 24)) {
            if (dpuTicks() - began >= frequency / 50) {
                mapping->release();
                display->release();
                return kIOReturnTimeout;
            }
            IODelay(2);
        }
        result.stage = 3;
        const auto haltStart = dpuTicks();
        writeHaltRequest(vbif, vigXinMask);
        do {
            result.ack = dpuRead(vbif, haltAck);
        } while ((result.ack & vigXinMask) != vigXinMask &&
                 dpuTicks() - haltStart < frequency / 50000);
        // Restore the request even if only some or none of the fetches stopped.
        writeHaltRequest(vbif, request);
        const bool inBlank = sampleBlank(mdp, windows, result.exit, 0) &&
            result.exit[0] >= result.entry[0] && result.exit[1] >= result.entry[1];
        result.restoredAck = waitVigAck(vbif, 0);
        result.request = dpuRead(vbif, haltRequest);
        result.stage = 4;
        if (!result.request && !(result.restoredAck & vigXinMask) && expectedDisplay(mdp)) {
            selectFlipAddress(mdp, originalAddress);
            result.flushIssued = true;
        }
        const auto left = dpuRead(mdp, dsi[0] + frameCount);
        const auto right = dpuRead(mdp, dsi[1] + frameCount);
        IOSleep(30);
        result.leftFrames = dpuRead(mdp, dsi[0] + frameCount) - left;
        result.rightFrames = dpuRead(mdp, dsi[1] + frameCount) - right;
        result.pendingError = dpuRead(vbif, 0x190);
        result.sourceError = dpuRead(vbif, 0x194);
        result.flushReadback = dpuRead(mdp, ctl0Flush);
        const bool resumed = result.flushIssued && !result.flushReadback &&
            !result.request && !(result.restoredAck & vigXinMask) &&
            result.leftFrames >= 2 && result.rightFrames >= 2 && expectedDisplay(mdp) &&
            !result.pendingError && !result.sourceError;
        status = inBlank && resumed && (result.ack & vigXinMask) == vigXinMask ?
            kIOReturnSuccess : kIOReturnTimeout;
        if (resumed) result.stage = 5;
    }
    mapping->release();
    display->release();
    return status;
}
#endif
void selectFlipAddress(volatile uint8_t *base, uint32_t address)
{
    for (auto offset : flipVig)
        *reinterpret_cast<volatile uint32_t *>(base + offset + 0x14) = address;
    __asm__ volatile("dsb sy" ::: "memory");
    *reinterpret_cast<volatile uint32_t *>(base + ctl0Flush) = vigFlushMask;
    __asm__ volatile("dsb sy" ::: "memory");
}

#ifndef ERHAI_DPU_PAUSE_TEST
bool waitFlip(const volatile uint8_t *base, uint32_t address, unsigned &frames)
{
    uint32_t first[2] = {dpuRead(base, dsi[0] + frameCount), dpuRead(base, dsi[1] + frameCount)};
    for (unsigned i = 0; i < 100; ++i) {
        IOSleep(1);
        const auto left = dpuRead(base, dsi[0] + frameCount) - first[0];
        const auto right = dpuRead(base, dsi[1] + frameCount) - first[1];
        frames = left < right ? left : right;
        if (frames >= 2 && !(dpuRead(base, ctl0Flush) & vigFlushMask) && allVigAt(base, address)) return true;
    }
    return false;
}

#if defined(ERHAI_DPU_TIMING_CYCLE)
constexpr unsigned intfStatus = 0x26c;

unsigned runningInterfaces(const volatile uint8_t *base)
{
    return (dpuRead(base, dsi[0] + intfStatus) & 1u) |
          ((dpuRead(base, dsi[1] + intfStatus) & 1u) << 1);
}

bool stopDisplayTiming(volatile uint8_t *base)
{
    *reinterpret_cast<volatile uint32_t *>(base + dsi[1] + timingEnable) = 0;
    *reinterpret_cast<volatile uint32_t *>(base + dsi[0] + timingEnable) = 0;
    __asm__ volatile("dsb sy" ::: "memory");
    for (unsigned attempt = 0; attempt < 25 && runningInterfaces(base); ++attempt)
        IOSleep(1);
    if (runningInterfaces(base)) return false;
    const auto left = dpuRead(base, dsi[0] + frameCount);
    const auto right = dpuRead(base, dsi[1] + frameCount);
    IOSleep(2);
    return !runningInterfaces(base) &&
        left == dpuRead(base, dsi[0] + frameCount) && right == dpuRead(base, dsi[1] + frameCount);
}

void startDisplayTiming(volatile uint8_t *base)
{
    for (auto offset : dsi)
        *reinterpret_cast<volatile uint32_t *>(base + offset + timingEnable) = 1;
    __asm__ volatile("dsb sy" ::: "memory");
}

#ifndef ERHAI_DPU_IDENTITY_SWITCH
struct DpuTimingCycleResult {
    unsigned phase, stopped, resumed, frames;
    uint32_t flush, line[2];
};

IOReturn timingCycleAction(OSObject *, void *context, void *, void *, void *)
{
    auto &result = *static_cast<DpuTimingCycleResult *>(context);
    if (!displayRouteAllowsPhysical()) return kIOReturnNotReady;
    auto *memory = IODeviceMemory::withRange(erhaiMdpBase, erhaiMdpBytes);
    auto *map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (memory) memory->release();
    if (!map) return kIOReturnNoMemory;
    auto *base = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
    if (!base || !expectedDisplay(base) || runningInterfaces(base) != 3) {
        map->release();
        return kIOReturnNotReady;
    }

    result.phase = 1;
    result.stopped = stopDisplayTiming(base);
    if (result.stopped && !dpuRead(base, ctl0Flush) && allVigAt(base, originalAddress)) {
        selectFlipAddress(base, originalAddress);
        result.phase = 2;
    }
    // Always restore the original enable state, even if disable timed out.
    startDisplayTiming(base);
    const bool fetched = waitFlip(base, originalAddress, result.frames);
    result.resumed = runningInterfaces(base);
    result.flush = dpuRead(base, ctl0Flush);
    for (size_t i = 0; i < 2; ++i) result.line[i] = dpuRead(base, dsi[i] + lineCount);
    const bool success = result.phase == 2 && fetched && result.frames < 120 &&
        result.resumed == 3 && expectedDisplay(base);
    if (success) result.phase = 3;
    map->release();
    return success ? kIOReturnSuccess : kIOReturnTimeout;
}
#endif
#elif defined(ERHAI_DPU_REFLUSH_ONLY)
struct DpuReflushResult {
    unsigned frames;
    uint32_t immediate, after;
    bool issued;
};

IOReturn reflushAction(OSObject *, void *context, void *, void *, void *)
{
    auto &result = *static_cast<DpuReflushResult *>(context);
    if (!displayRouteAllowsPhysical()) return kIOReturnNotReady;
    auto *memory = IODeviceMemory::withRange(erhaiMdpBase, erhaiMdpBytes);
    auto *map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (memory) memory->release();
    if (!map) return kIOReturnNoMemory;
    auto *base = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
    IOReturn status = kIOReturnNotReady;
    if (base && expectedDisplay(base)) {
        selectFlipAddress(base, originalAddress);
        result.issued = true;
        result.immediate = dpuRead(base, ctl0Flush);
        status = waitFlip(base, originalAddress, result.frames) ? kIOReturnSuccess : kIOReturnTimeout;
        result.after = dpuRead(base, ctl0Flush);
    }
    map->release();
    return status;
}
#else
IOReturn flipAction(OSObject *, void *context, void *, void *, void *)
{
    auto &result = *static_cast<DpuFlipResult *>(context);
    result.stage = 1;
    if (retainedFlipBuffer || !displayRouteAllowsPhysical()) return kIOReturnNotReady;
    auto *memory = IODeviceMemory::withRange(erhaiMdpBase, erhaiMdpBytes);
    auto *map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (memory) memory->release();
    if (!map) return kIOReturnNoMemory;
    auto *base = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
    if (!base || !expectedDisplay(base)) {
        map->release();
        return kIOReturnNotReady;
    }
    result.stage = 2;
    const IOOptionBits options = IOOptionBits(kIODirectionOut) | IOOptionBits(kIOMemoryMapperNone) |
                                 IOOptionBits(kIOMemoryPhysicallyContiguous);
    auto *buffer = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, options, flipBytes, 0xfffff000);
    if (!buffer) {
        map->release();
        return kIOReturnNoMemory;
    }
    IOReturn status = buffer->prepare();
    if (status != kIOReturnSuccess) {
        buffer->release();
        map->release();
        return status;
    }
    auto *pixels = static_cast<uint32_t *>(buffer->getBytesNoCopy());
    IOByteCount length = 0;
    const auto physical = buffer->getPhysicalSegment(0, &length, kIOMemoryMapperNone);
    const bool overlapsBoot = physical < originalAddress + flipBytes && originalAddress < physical + flipBytes;
    if (!pixels || !physical || (physical & 4095u) || length < flipBytes ||
        physical > (1ull << 32) - flipBytes || overlapsBoot) {
        status = kIOReturnUnsupported;
    } else {
        result.stage = 3;
        constexpr uint32_t colors[] = {0xff23476a, 0xff21634c, 0xff633a58, 0xff766230};
        for (size_t y = 0; y < flipHeight; ++y)
            for (size_t x = 0; x < flipWidth; ++x)
                pixels[y * flipWidth + x] = (y >= 1152 && y < 1248) ? 0xffdde5eb : colors[x / (flipWidth / 4)];
        for (size_t offset = 0; offset < flipBytes; offset += 64)
            __asm__ volatile("dc cvac, %0" :: "r"(reinterpret_cast<const uint8_t *>(pixels) + offset) : "memory");
        __asm__ volatile("dsb sy" ::: "memory");
        result.stage = 4;
        result.address = uint32_t(physical);
        selectFlipAddress(base, result.address);
        const bool changed = waitFlip(base, result.address, result.firstFrames);
        if (changed) {
            result.stage = 5;
            IOSleep(1500);
        }
        selectFlipAddress(base, originalAddress);
        result.restored = waitFlip(base, originalAddress, result.restoreFrames);
        status = changed && result.restored ? kIOReturnSuccess : kIOReturnTimeout;
        if (!result.restored) {
            // The DPU can still own these pages if restore did not latch.
            retainedFlipBuffer = buffer;
            map->release();
            return status;
        }
        result.stage = 6;
    }
    const auto complete = buffer->complete();
    if (complete == kIOReturnSuccess) buffer->release();
    else retainedFlipBuffer = buffer;
    map->release();
    return status == kIOReturnSuccess ? complete : status;
}
#endif
#endif
}

#ifndef ERHAI_DPU_IDENTITY_SWITCH
extern "C" void erhai_dpu_flip_test(char *out, unsigned capacity)
{
    static bool ran;
    static char saved[192];
    if (!ran && native_legacy_stage == 10 && native_legacy_frame_count) {
        auto *display = reinterpret_cast<IOService *>(native_legacy_object);
        auto *loop = display ? display->getWorkLoop() : nullptr;
#ifdef ERHAI_DPU_PAUSE_TEST
        DpuPauseResult result{};
        const auto status = loop ? loop->runAction(pauseAction, display, &result) : kIOReturnNotReady;
        snprintf(saved, sizeof(saved),
                 "DPU pause result=%x stage=%u ack=%08x resumed=%08x req=%08x frames=%u/%u err=%08x/%08x flush=%u/%08x lines=%u/%u-%u/%u\n",
                 unsigned(status), result.stage, result.ack, result.restoredAck, result.request,
                 result.leftFrames, result.rightFrames, result.pendingError, result.sourceError,
                 unsigned(result.flushIssued), result.flushReadback,
                 result.entry[0], result.entry[1], result.exit[0], result.exit[1]);
#elif defined(ERHAI_DPU_TIMING_CYCLE)
        DpuTimingCycleResult result{};
        const auto status = loop ? loop->runAction(timingCycleAction, display, &result) : kIOReturnNotReady;
        snprintf(saved, sizeof(saved),
                 "DPU timing cycle result=%x phase=%u stopped=%u resumed=%u frames=%u flush=%08x line=%u/%u\n",
                 unsigned(status), result.phase, result.stopped, result.resumed,
                 result.frames, result.flush, result.line[0], result.line[1]);
#elif defined(ERHAI_DPU_REFLUSH_ONLY)
        DpuReflushResult result{};
        const auto status = loop ? loop->runAction(reflushAction, display, &result) : kIOReturnNotReady;
        snprintf(saved, sizeof(saved), "DPU reflush result=%x issued=%u frames=%u flush=%08x/%08x\n",
                 unsigned(status), unsigned(result.issued), result.frames, result.immediate, result.after);
#else
        DpuFlipResult result{};
        const auto status = loop ? loop->runAction(flipAction, display, &result) : kIOReturnNotReady;
        snprintf(saved, sizeof(saved), "DPU flip result=%x stage=%u address=%08x first_frames=%u restore_frames=%u restored=%u\n",
                 unsigned(status), result.stage, result.address, result.firstFrames, result.restoreFrames,
                 unsigned(result.restored));
#endif
        ran = true;
    }
    strlcpy(out, ran ? saved : "DPU flip display not ready\n", capacity);
}
#endif
