#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>

namespace {
constexpr unsigned displayAsid = 0xe003;
constexpr unsigned displayCb = 0x83000, cbFsr = 0x58;
constexpr unsigned haltControl = 0x200, haltStatus = 0x204;
constexpr uint32_t displayXin = 0x1111;
IOBufferMemoryDescriptor *retainedIdentityTables;

void displayWrite(volatile uint8_t *base, unsigned offset, uint32_t value)
{
    *reinterpret_cast<volatile uint32_t *>(base + offset) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}

uint64_t readTtbr(const volatile uint8_t *cb, unsigned offset)
{
    return *reinterpret_cast<const volatile uint64_t *>(cb + offset);
}

bool displayAsidAvailable(const volatile uint8_t *smmu)
{
    bool visited[83]{};
    for (unsigned slot = 0; slot < 132; ++slot) {
        if (!(dpuRead(smmu, 0x800 + 4 * slot) & (1u << 31))) continue;
        const auto route = dpuRead(smmu, 0xc00 + 4 * slot);
        if (route & 0x30000) continue;
        const unsigned bank = route & 0xff;
        if (bank >= 83) return false;
        if (bank == 3 || visited[bank]) continue;
        visited[bank] = true;
        const auto *cb = smmu + (128 + bank) * 4096;
        if (!(dpuRead(cb, 0) & 1) || !((dpuRead(smmu, 0x1000 + bank * 4) >> 16) & 3)) continue;
        if (readTtbr(cb, 0x20) >> 48 == displayAsid || readTtbr(cb, 0x28) >> 48 == displayAsid)
            return false;
    }
    return true;
}

struct DisplayBankState {
    uint32_t control, tcr, tcr2, mair0, mair1;
    uint64_t ttbr0, ttbr1;
};

DisplayBankState readDisplayBank(const volatile uint8_t *cb)
{
    return {dpuRead(cb, 0), dpuRead(cb, 0x30), dpuRead(cb, 0x10),
            dpuRead(cb, 0x38), dpuRead(cb, 0x3c), readTtbr(cb, 0x20), readTtbr(cb, 0x28)};
}

bool writeDisplayBank(volatile uint8_t *cb, const DisplayBankState &state)
{
    displayWrite(cb, 0, state.control & ~1u);
    if (dpuRead(cb, 0) & 1) return false;
    displayWrite(cb, 0x10, state.tcr2);
    displayWrite(cb, 0x30, state.tcr);
    *reinterpret_cast<volatile uint64_t *>(cb + 0x20) = state.ttbr0;
    *reinterpret_cast<volatile uint64_t *>(cb + 0x28) = state.ttbr1;
    displayWrite(cb, 0x38, state.mair0);
    displayWrite(cb, 0x3c, state.mair1);
    displayWrite(cb, 0x618, 0);       // Context-local TLBIALL.
    displayWrite(cb, 0x7f0, ~0u);
    for (unsigned i = 0; i < 500 && (dpuRead(cb, 0x7f4) & 1u); ++i) IODelay(1);
    if (dpuRead(cb, 0x7f4) & 1u) return false;
    const auto actual = readDisplayBank(cb);
    if (actual.tcr != state.tcr || (actual.tcr2 != state.tcr2 && actual.tcr2 != (state.tcr2 | 0x60)) ||
        actual.mair0 != state.mair0 || actual.mair1 != state.mair1 ||
        actual.ttbr0 != state.ttbr0 || actual.ttbr1 != state.ttbr1) return false;
    displayWrite(cb, 0, state.control);
    const auto control = dpuRead(cb, 0);
    return control == state.control || ((state.control & 1) && control == (state.control & ~(1u << 12)));
}

bool fetchPaused(const volatile uint8_t *vbif, uint32_t expected)
{
    for (unsigned i = 0; i < 100; ++i) {
        if ((dpuRead(vbif, haltStatus) & displayXin) == expected) return true;
        IODelay(10);
    }
    return false;
}

bool stopAndDrainDisplay(volatile uint8_t *mdp, volatile uint8_t *vbif)
{
    if (!stopDisplayTiming(mdp)) return false;
    displayWrite(vbif, haltControl, displayXin);
    return fetchPaused(vbif, displayXin);
}

bool resumeOriginalFrame(volatile uint8_t *mdp, volatile uint8_t *vbif, unsigned &frames)
{
    displayWrite(vbif, haltControl, 0);
    const bool drained = fetchPaused(vbif, 0) && !dpuRead(vbif, haltControl);
    if (!runningInterfaces(mdp) && !dpuRead(mdp, ctl0Flush))
        selectFlipAddress(mdp, originalAddress);
    startDisplayTiming(mdp);
    return waitFlip(mdp, originalAddress, frames) && frames < 120 &&
        drained && runningInterfaces(mdp) == 3 && expectedDisplay(mdp);
}

struct IdentitySwitchResult {
    const ArmSmmu4KContextImage &image;
    uint32_t scanout;
    unsigned stage = 0, mappedFrames = 0, colorFrames = 0, restoredFrames = 0;
    uint32_t fsr = 0, control = 0;
    bool retain = false, restored = false;
    unsigned holdMs = 1500;
    unsigned rounds = 1, flips = 0;
    uint64_t totalTicks = 0, peakTicks = 0;
};

bool flipIdentityFrame(volatile uint8_t *mdp, const volatile uint8_t *cb, uint32_t address,
                       IdentitySwitchResult &result)
{
    if (dpuRead(mdp, ctl0Flush)) return false;
    const auto start = dpuTicks();
    selectFlipAddress(mdp, address);
    unsigned frames = 0;
    if (!waitFlip(mdp, address, frames) || frames >= 120 || (dpuRead(cb, cbFsr) & ~0x600u)) return false;
    const auto elapsed = dpuTicks() - start;
    ++result.flips;
    result.totalTicks += elapsed;
    if (elapsed > result.peakTicks) result.peakTicks = elapsed;
    if (address != originalAddress) result.colorFrames = frames;
    return true;
}

IOReturn switchIdentity(volatile uint8_t *mdp, volatile uint8_t *vbif,
                        volatile uint8_t *smmu, IdentitySwitchResult &result)
{
    auto *cb = smmu + displayCb;
    if (!displayBankExclusive(smmu) || !displayAsidAvailable(smmu) ||
        (dpuRead(cb, cbFsr) & ~0x600u) || !expectedDisplay(mdp) ||
        runningInterfaces(mdp) != 3 || dpuRead(vbif, 0) != 0x10000000 ||
        dpuRead(vbif, haltControl) || (dpuRead(vbif, haltStatus) & displayXin) ||
        dpuRead(vbif, 0x190) || dpuRead(vbif, 0x194)) return kIOReturnNotReady;
    const auto original = readDisplayBank(cb);
    result.stage = 1;
    if (!stopAndDrainDisplay(mdp, vbif)) {
        result.restored = resumeOriginalFrame(mdp, vbif, result.restoredFrames);
        return kIOReturnTimeout;
    }
    result.stage = 2;
    const auto &image = result.image;
    // Poll context faults; use terminate mode and keep the context IRQ disabled.
    const DisplayBankState active{image.sctlr & ~(1u << 6), image.tcr, image.tcr2,
                                  image.mair0, image.mair1, image.ttbr0, image.ttbr1};
    result.retain = true;
    bool mapped = false;
    bool sampled = result.scanout == originalAddress;
    bool canRestore = true;
    if (writeDisplayBank(cb, active)) {
        result.stage = 3;
        mapped = resumeOriginalFrame(mdp, vbif, result.mappedFrames);
        result.fsr = dpuRead(cb, cbFsr);
        mapped = mapped && !(result.fsr & ~0x600u);
        if (mapped) {
            result.stage = 4;
            if (result.scanout != originalAddress) {
                for (unsigned round = 0; round < result.rounds; ++round) {
                    sampled = flipIdentityFrame(mdp, cb, result.scanout, result);
                    if (sampled) IOSleep(result.holdMs);
                    if (!sampled || !flipIdentityFrame(mdp, cb, originalAddress, result)) break;
                    if (round + 1 < result.rounds) IOSleep(result.holdMs);
                }
                sampled = result.flips == result.rounds * 2;
                // Recover the original address while translation is still active.
                canRestore = sampled;
                if (!canRestore && !dpuRead(mdp, ctl0Flush)) {
                    selectFlipAddress(mdp, originalAddress);
                    unsigned originalFrames = 0;
                    canRestore = waitFlip(mdp, originalAddress, originalFrames) && originalFrames < 120;
                }
            } else {
                IOSleep(900);
            }
        }
        result.fsr = dpuRead(cb, cbFsr);
        canRestore = canRestore && stopAndDrainDisplay(mdp, vbif);
    }
    if (canRestore && writeDisplayBank(cb, original)) {
        result.retain = false;
        result.stage = 5;
    }
    result.control = dpuRead(cb, 0);
    const bool resumed = resumeOriginalFrame(mdp, vbif, result.restoredFrames);
    result.restored = resumed && !result.retain && result.control == original.control;
    const bool success = mapped && sampled && !(result.fsr & ~0x600u) && result.restored &&
        !dpuRead(vbif, 0x190) && !dpuRead(vbif, 0x194);
    if (success) result.stage = 6;
    return success ? kIOReturnSuccess : kIOReturnTimeout;
}

IOReturn identitySwitchAction(OSObject *, void *context, void *, void *, void *)
{
    auto &result = *static_cast<IdentitySwitchResult *>(context);
    constexpr uint64_t ranges[][2] = {{erhaiMdpBase, erhaiMdpBytes}, {0x0aeb0000, 0x2008}, {0x15000000, 0x100000}};
    IOMemoryMap *maps[3]{};
    volatile uint8_t *registers[3]{};
    for (size_t index = 0; index < 3; ++index) {
        auto *memory = IODeviceMemory::withRange(ranges[index][0], ranges[index][1]);
        if (!memory) break;
        maps[index] = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
        memory->release();
        if (!maps[index]) break;
        registers[index] = reinterpret_cast<volatile uint8_t *>(maps[index]->getVirtualAddress());
        if (!registers[index]) break;
    }
    const auto status = registers[2] ? switchIdentity(registers[0], registers[1], registers[2], result)
                                     : kIOReturnNoMemory;
    for (auto *mapping : maps)
        if (mapping) mapping->release();
    return status;
}

bool runIdentitySwitch(const ArmSmmu4KContextImage &image, IOBufferMemoryDescriptor *buffer, uint32_t scanout,
                       char *out, unsigned capacity)
{
    auto *display = reinterpret_cast<IOService *>(native_legacy_object);
    auto *loop = display ? display->getWorkLoop() : nullptr;
    IdentitySwitchResult result{image, scanout};
    const auto status = loop && !retainedIdentityTables ?
        loop->runAction(identitySwitchAction, display, &result) : kIOReturnNotReady;
    snprintf(out, capacity, "DPU identity switch result=%x stage=%u mapped=%u color=%u restored_frames=%u fsr=%08x control=%08x restored=%u retained=%u\n",
             unsigned(status), result.stage, result.mappedFrames, result.colorFrames, result.restoredFrames, result.fsr,
             result.control, unsigned(result.restored), unsigned(result.retain));
    if (result.retain) retainedIdentityTables = buffer;
    return result.retain;
}
}

#ifdef ERHAI_DPU_REAL_SURFACE
// The presentation hook calls this on the display workloop while it owns the frame.
extern "C" bool erhai_dpu_show_surface(const ArmSmmu4KContextImage &image, uint32_t scanout,
                                        char *out, unsigned capacity)
{
    IdentitySwitchResult result{image, scanout};
    result.holdMs = 100;
    result.rounds = 4;
    const auto status = identitySwitchAction(nullptr, &result, nullptr, nullptr, nullptr);
    uint64_t frequency = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    const auto meanUs = result.flips && frequency ? result.totalTicks * 1000000 / frequency / result.flips : 0;
    const auto peakUs = frequency ? result.peakTicks * 1000000 / frequency : 0;
    if (status == kIOReturnSuccess) {
        snprintf(out, capacity, "DPU FLIPS %u/%u restore=%u avg=%lluus max=%lluus",
                 result.flips, result.rounds * 2, unsigned(result.restored), meanUs, peakUs);
    } else {
        snprintf(out, capacity, "DPU FLIPS %u/%u rc=%x s=%u restore=%u fsr=%x hold=%u",
                 result.flips, result.rounds * 2, unsigned(status), result.stage,
                 unsigned(result.restored), result.fsr, unsigned(result.retain));
    }
    return result.retain;
}
#endif

#ifdef ERHAI_DPU_STREAM
namespace {
// Serialized by the display workloop. Roots stay installed for the whole burst.
struct DpuLiveBank {
    IOMemoryMap *maps[3]{};
    volatile uint8_t *regs[3]{};
    DisplayBankState original{};
    uint32_t submittedAddress = originalAddress;
    bool changed = false;
} liveBank;

void closeLiveRegisters()
{
    for (unsigned i = 0; i < 3; ++i) {
        OSSafeReleaseNULL(liveBank.maps[i]);
        liveBank.regs[i] = nullptr;
    }
}

bool openLiveRegisters()
{
    constexpr uint64_t ranges[][2] = {{erhaiMdpBase, erhaiMdpBytes}, {0x0aeb0000, 0x2008}, {0x15000000, 0x100000}};
    for (unsigned i = 0; i < 3; ++i) {
        auto *memory = IODeviceMemory::withRange(ranges[i][0], ranges[i][1]);
        if (!memory) break;
        liveBank.maps[i] = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
        memory->release();
        if (!liveBank.maps[i]) break;
        liveBank.regs[i] = reinterpret_cast<volatile uint8_t *>(liveBank.maps[i]->getVirtualAddress());
        if (!liveBank.regs[i]) break;
    }
    if (liveBank.regs[2]) return true;
    closeLiveRegisters();
    return false;
}
}

extern "C" IOReturn erhai_dpu_live_bank_start(const ArmSmmu4KContextImage &image)
{
    if (liveBank.changed || !openLiveRegisters()) return kIOReturnNotReady;
    auto *mdp = liveBank.regs[0], *vbif = liveBank.regs[1], *smmu = liveBank.regs[2];
    auto *cb = smmu + displayCb;
    if (!displayBankExclusive(smmu) || !displayAsidAvailable(smmu) ||
        (dpuRead(cb, cbFsr) & ~0x600u) || !expectedDisplay(mdp) ||
        runningInterfaces(mdp) != 3 || dpuRead(vbif, 0) != 0x10000000 ||
        dpuRead(vbif, haltControl) || (dpuRead(vbif, haltStatus) & displayXin) ||
        dpuRead(vbif, 0x190) || dpuRead(vbif, 0x194)) {
        closeLiveRegisters();
        return kIOReturnNotReady;
    }
    liveBank.original = readDisplayBank(cb);
    liveBank.submittedAddress = originalAddress;
    if (!stopAndDrainDisplay(mdp, vbif)) {
        unsigned frames = 0;
        resumeOriginalFrame(mdp, vbif, frames);
        closeLiveRegisters();
        return kIOReturnTimeout;
    }
    liveBank.changed = true;
    const DisplayBankState active{image.sctlr & ~(1u << 6), image.tcr, image.tcr2,
                                  image.mair0, image.mair1, image.ttbr0, image.ttbr1};
    unsigned frames = 0;
    return writeDisplayBank(cb, active) && resumeOriginalFrame(mdp, vbif, frames) ?
        kIOReturnSuccess : kIOReturnTimeout;
}

extern "C" IOReturn erhai_dpu_live_bank_flip(uint32_t address)
{
    auto *mdp = liveBank.regs[0], *vbif = liveBank.regs[1];
    if (!liveBank.changed || dpuRead(mdp, ctl0Flush) || runningInterfaces(mdp) != 3)
        return kIOReturnNotReady;
    liveBank.submittedAddress = address;
    selectFlipAddress(mdp, address);
    unsigned frames = 0;
    const auto *cb = liveBank.regs[2] + displayCb;
    return waitFlip(mdp, address, frames) && frames < 120 && !(dpuRead(cb, cbFsr) & ~0x600u) &&
        !dpuRead(vbif, 0x190) && !dpuRead(vbif, 0x194) ? kIOReturnSuccess : kIOReturnTimeout;
}

extern "C" bool erhai_dpu_live_bank_restore()
{
    if (!liveBank.changed) return true;
    auto *mdp = liveBank.regs[0], *vbif = liveBank.regs[1], *cb = liveBank.regs[2] + displayCb;
    unsigned frames = 0;
    if (dpuRead(mdp, ctl0Flush)) {
        if (runningInterfaces(mdp) != 3 || !waitFlip(mdp, liveBank.submittedAddress, frames)) return false;
    }
    if (!allVigAt(mdp, originalAddress)) {
        if (runningInterfaces(mdp) != 3) return false;
        liveBank.submittedAddress = originalAddress;
        selectFlipAddress(mdp, originalAddress);
        if (!waitFlip(mdp, originalAddress, frames)) return false;
    }
    if (!stopAndDrainDisplay(mdp, vbif) || !writeDisplayBank(cb, liveBank.original))
        return false;
    if (!resumeOriginalFrame(mdp, vbif, frames)) return false;
    liveBank.changed = false;
    closeLiveRegisters();
    return true;
}
#endif
