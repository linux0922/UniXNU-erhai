// SPDX-License-Identifier: BSD-2-Clause-Patent
// Panel brightness service for this board (boot argument sheng-backlight=1), included by NativeLegacyDisplay.cpp so that its metaclass is
// registered inside the same preModLoad/postModLoad window as the display's.
//
// The controller is the Kinetic KTZ8868 the device tree names, at I2C address 0x11 on both candidate buses (i2c@980000 on the I2C hub and
// i2c@88c000 on wrap2 SE3); both answered on hardware with the same identity, enable, bias and level, so both are driven together. The level
// is 11 bits over BL_BRT_LSB (0x04, low three) and BL_BRT_MSB (0x05, upper eight), the encoding mainline's ktz8866 driver uses and the
// read-only pass confirmed.
//
// What the OS expects here is the contract the upstream sheng backlight service implements: IODisplayParameters.brightness {min,max,value},
// the backlight-control boolean, an object that answers the AppleARMBacklight metaclass (CoreBrightness only takes a service it finds that
// way, and only for it does it start the libEDR server QuartzCore waits on), and setProperties accepting "brightness" plus "FadePeriod".
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/clock.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSData.h>
#include <sys/proc.h>

// What the boot row reports: [0] state, [1] requests, [2] last level written, [3] write failures, [4] published, [5] usable buses,
// [6] impersonated, [7] level read at start.
extern "C" volatile uint32_t erhai_backlight_stats[24] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
extern "C" {
volatile uint32_t erhai_backlight_nits_dict;
volatile uint32_t erhai_backlight_nits_single;
volatile uint32_t erhai_backlight_nits_raw;
volatile uint32_t erhai_backlight_fade_fallbacks;
volatile uint32_t erhai_backlight_policy_accepts;
}
// Set while this file publishes, so the property reads that publish causes itself are not counted as a client asking.
static bool ebPublishing;
extern "C" void IODelay(unsigned int microseconds);

namespace {
struct EbBus {uint64_t se;uint32_t voteReg,voteMask;uint32_t halt[3];unsigned halts;};
// The two buses the device tree gives the controller, with the SM8750 GCC branches each engine runs on (gcc-sm8750.c): the hub's SE0 clock,
// its core clock and the wrapper's AHB branch, and wrap2's SE3 clock.
const EbBus ebBuses[2] = {
    {0x00980000ull, 0x52008u, (1u << 10) | (1u << 8) | (1u << 7), {0x17004u, 0x23004u, 0x23000u}, 3},
    {0x0088c000ull, 0x52010u, (1u << 7), {0x1e3b8u}, 1},
};
const uint32_t ebAddress = 0x11, ebBrtLsb = 0x04, ebBrtMsb = 0x05, ebMaxLevel = 2047;
constexpr uint32_t ebNominalMaxNits = 500u << 16;
// The range CoreBrightness works in (upstream kMinNits/kMaxNits): the panel luminance is not measured, so these set the slider scale only.
constexpr uint32_t ebMinNits = 2, ebMaxNits = 500;
constexpr uint32_t ebFadeLimitMs = 5000, ebFadeStepMs = 16;
// Use the original startup guard for all requests until the system has restored brightness.
constexpr uint64_t ebBootHoldMs = 20000;
constexpr uint32_t ebDiagnosticFloor = 400;
uint32_t ebBootLevel;
uint64_t ebBootDeadline;
constexpr uint64_t ebRequestPending = 1ull << 63;
IORegistryEntry *ebRegisteredService;

constexpr uint32_t ebLevel(int32_t value) {
    return value <= 0 ? 0u : (uint32_t)value > ebMaxLevel ? ebMaxLevel : (uint32_t)value;
}

constexpr uint32_t ebNitsLevel(int32_t value) {
    if (value <= 0) return 0;
    if ((uint32_t)value >= ebNominalMaxNits) return ebMaxLevel;
    const uint32_t level = (uint64_t)value * ebMaxLevel / ebNominalMaxNits;
    return level ? level : 1;
}

constexpr uint32_t ebFadeMs(uint32_t value) {
    const uint64_t ms = (uint64_t)value * 1000 >> 16;
    return ms > ebFadeLimitMs ? ebFadeLimitMs : (uint32_t)ms;
}

constexpr uint32_t ebInterpolate(uint32_t from, uint32_t to, uint64_t elapsed, uint64_t duration) {
    if (elapsed >= duration) return to;
    return (uint32_t)((int64_t)from + ((int64_t)to - from) * (int64_t)elapsed / (int64_t)duration);
}
const uint32_t ebErrors = (1u << 1) | (1u << 2) | (1u << 3) | (0x3Fu << 9);

uint32_t ebRd(volatile uint32_t *base, uint32_t reg) {return base[reg / 4];}
void ebWr(volatile uint32_t *base, uint32_t reg, uint32_t value) {
    base[reg / 4] = value;
    __asm__ volatile("dsb sy" ::: "memory");
}

extern "C" bool erhai_backlight_is_service(const IORegistryEntry *entry) {
    return entry && entry == __atomic_load_n(&ebRegisteredService, __ATOMIC_ACQUIRE);
}
// The engine's own setup, as geni_i2c_prepare does it: refuse unless the boot loader's I2C firmware, clock and SCL timing are in place, then
// select FIFO mode with 8-bit packing and enable exactly the status bits the transfers below read.
int ebPrepare(volatile uint32_t *se) {
    const uint32_t firmware = ebRd(se, 0x68), clock = ebRd(se, 0x48);
    if (((firmware >> 8) & 0xFFu) != 3u) return -1;
    if ((ebRd(se, 0x64) & 1u) || !(clock & 1u) || !ebRd(se, 0x278)) return -1;
    ebWr(se, 0x258, 0);
    ebWr(se, 0x260, 0x7f8feu); ebWr(se, 0x264, 0xffefeu);
    ebWr(se, 0x284, 0x7f8feu); ebWr(se, 0x288, 0xffefeu);
    ebWr(se, 0x254, 0);
    ebWr(se, 0x80c, 0);
    ebWr(se, 0x618, 0xFFFFFFFFu);
    ebWr(se, 0x614, (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 4) | (1u << 5) | (0x3Fu << 9) | (1u << 30));
    ebWr(se, 0xe1c, ebRd(se, 0xe1c) | (1u << 2));
    return 0;
}
// One register read: a one-byte write of {register} that holds the stop condition, then a one-byte read. Both report through M_IRQ_STATUS,
// which this loop reads and clears itself, so no interrupt is needed.
bool ebRead(volatile uint32_t *se, uint32_t reg, uint32_t *value) {
    ebWr(se, 0x80c, 0);
    ebWr(se, 0x618, 0xFFFFFFFFu);
    ebWr(se, 0x26c, 1);
    ebWr(se, 0x600, (1u << 27) | (ebAddress << 9) | (1u << 2));
    ebWr(se, 0x80c, 1);
    unsigned phase = 1;
    for (unsigned spin = 0; spin < 500; ++spin) {
        const uint32_t status = ebRd(se, 0x610);
        if (status) ebWr(se, 0x618, status);
        if (status & ebErrors) {ebWr(se, 0x80c, 0); return false;}
        if (phase == 1) {
            if (status & (1u << 30)) {ebWr(se, 0x700, reg); ebWr(se, 0x80c, 0); phase = 2;}
            if (!(status & 1u)) {IODelay(40); continue;}
            if (phase == 1) {ebWr(se, 0x80c, 0); return false;}
        }
        if (!(status & 1u)) {IODelay(40); continue;}
        if (phase == 2) {ebWr(se, 0x270, 1); ebWr(se, 0x600, (2u << 27) | (ebAddress << 9)); phase = 3; IODelay(40); continue;}
        if (!(ebRd(se, 0x804) & 0x1ffffffu)) return false;
        *value = ebRd(se, 0x780) & 0xFFu;
        return true;
    }
    ebWr(se, 0x80c, 0); ebWr(se, 0x604, 1u << 2); IODelay(200); ebWr(se, 0x604, 1u << 1); IODelay(200);
    return false;
}
// One register write: two bytes {register, value}, the data handed to the engine when it asks for it.
bool ebWrite(volatile uint32_t *se, uint32_t reg, uint32_t value) {
    ebWr(se, 0x80c, 0);
    ebWr(se, 0x618, 0xFFFFFFFFu);
    ebWr(se, 0x26c, 2);
    ebWr(se, 0x600, (1u << 27) | (ebAddress << 9));
    ebWr(se, 0x80c, 1);
    bool sent = false;
    for (unsigned spin = 0; spin < 500; ++spin) {
        const uint32_t status = ebRd(se, 0x610);
        if (status) ebWr(se, 0x618, status);
        if (status & ebErrors) {ebWr(se, 0x80c, 0); return false;}
        if (!sent && (status & (1u << 30))) {ebWr(se, 0x700, reg | (value << 8)); ebWr(se, 0x80c, 0); sent = true;}
        if (status & 1u) {
            if (!sent) {ebWr(se, 0x80c, 0); return false;}
            return true;
        }
        IODelay(40);
    }
    ebWr(se, 0x80c, 0); ebWr(se, 0x604, 1u << 2); IODelay(200); ebWr(se, 0x604, 1u << 1); IODelay(200);
    return false;
}
}


// Who touched the service: [12] from backboardd, [13] from another user process, [14] from kernel context, [15] the pid of the last user
// caller. The user-space property path builds OSSymbol keys, so the four entry points are all counted here, not just the C-string ones.
static void ebNoteCaller(void) {
    if (__atomic_load_n(&ebPublishing, __ATOMIC_RELAXED)) return;
    char name[24] = {0};
    const int pid = proc_selfpid();
    if (pid > 0) proc_name(pid, name, sizeof name);
    if (pid > 0) erhai_backlight_stats[9] = (uint32_t)pid;
    if (pid <= 0) erhai_backlight_stats[14] = erhai_backlight_stats[14] + 1;
    else if (name[0] && !strncmp(name, "backboardd", 10)) erhai_backlight_stats[12] = erhai_backlight_stats[12] + 1;
    else erhai_backlight_stats[13] = erhai_backlight_stats[13] + 1;
}

// The service presents itself as AppleARMBacklight: its vtable is copied and getMetaClass answers that metaclass, because CoreBrightness
// looks the backlight up by conformance and the sandbox decides iokit-set-properties by walking that same superclass chain by name.
class ErhaiBacklight : public IOService {
    OSDeclareDefaultStructors(ErhaiBacklight)
    IOMemoryMap *gccMap = nullptr, *seMap[2] = {nullptr, nullptr};
    volatile uint32_t *gcc = nullptr, *se[2] = {nullptr, nullptr};
    bool usable[2] = {false, false};
    uint32_t level = 0;
    IOWorkLoop *loop = nullptr;
    IOTimerEventSource *timer = nullptr;
    uint64_t pending = 0, started = 0;
    uint32_t from = 0, goal = 0, durationMs = 0;

    static inline const OSMetaClass *appleClass = nullptr;
    static const OSMetaClass *answerAppleClass(const OSMetaClassBase *) {return appleClass;}

    bool impersonate() {
        enum {kSlots = 320, kGetMetaClass = 7};
        const OSSymbol *name = OSSymbol::withCString("AppleARMBacklight");
        appleClass = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
        OSSafeReleaseNULL(name);
        if (!appleClass) return false;
        uintptr_t *copy = static_cast<uintptr_t *>(IOMalloc(kSlots * sizeof(uintptr_t)));
        if (!copy) return false;
        memcpy(copy, *reinterpret_cast<uintptr_t **>(this), kSlots * sizeof(uintptr_t));
        copy[kGetMetaClass] = reinterpret_cast<uintptr_t>(&answerAppleClass);
        __asm__ volatile("dmb ish" ::: "memory");
        *reinterpret_cast<uintptr_t **>(this) = copy;
        return true;
    }
    bool bringup(unsigned bus) {
        const EbBus &description = ebBuses[bus];
        IOMemoryDescriptor *range = IOMemoryDescriptor::withPhysicalAddress(description.se, 0x4000ull, kIODirectionOutIn);
        if (!range) return false;
        seMap[bus] = range->map(kIOMapInhibitCache);
        range->release();
        if (!seMap[bus] || !seMap[bus]->getVirtualAddress()) return false;
        se[bus] = reinterpret_cast<volatile uint32_t *>(seMap[bus]->getVirtualAddress());
        ebWr(gcc, description.voteReg, ebRd(gcc, description.voteReg) | description.voteMask);
        for (unsigned i = 0; i < description.halts; ++i) {
            if (ebRd(gcc, description.halt[i]) & 2u) continue;
            unsigned us = 0;
            while ((ebRd(gcc, description.halt[i]) & 0x80000000u) && us < 200) {IODelay(1); ++us;}
        }
        return ebPrepare(se[bus]) == 0;
    }
    void publish(uint32_t value) {
        __atomic_store_n(&ebPublishing, true, __ATOMIC_RELAXED);
        OSDictionary *brightness = OSDictionary::withCapacity(3), *milliNits = OSDictionary::withCapacity(3);
        OSDictionary *parameters = OSDictionary::withCapacity(2);
        OSNumber *min = OSNumber::withNumber(0ULL, 32), *max = OSNumber::withNumber((uint64_t)ebMaxLevel, 32);
        OSNumber *current = OSNumber::withNumber((uint64_t)value, 32);
        // Upstream publishes the nits range beside the levels ("BrightnessControl takes the nits range and the current nits from here on"),
        // and a service that only offers levels is read and then declined: this board saw the read without any following write.
        OSNumber *minMilli = OSNumber::withNumber((uint64_t)ebMinNits * 1000ULL, 32);
        OSNumber *maxMilli = OSNumber::withNumber((uint64_t)ebMaxNits * 1000ULL, 32);
        OSNumber *currentMilli = OSNumber::withNumber((uint64_t)value * ebMaxNits * 1000ULL / ebMaxLevel, 32);
        if (brightness && milliNits && parameters && min && max && current && minMilli && maxMilli && currentMilli) {
            brightness->setObject("min", min);
            brightness->setObject("max", max);
            brightness->setObject("value", current);
            milliNits->setObject("min", minMilli);
            milliNits->setObject("max", maxMilli);
            milliNits->setObject("value", currentMilli);
            parameters->setObject("brightness", brightness);
            parameters->setObject("BrightnessMilliNits", milliNits);
            setProperty("IODisplayParameters", parameters);
            erhai_backlight_stats[4] = 1;
        }
        OSSafeReleaseNULL(min); OSSafeReleaseNULL(max); OSSafeReleaseNULL(current);
        OSSafeReleaseNULL(minMilli); OSSafeReleaseNULL(maxMilli); OSSafeReleaseNULL(currentMilli);
        OSSafeReleaseNULL(brightness); OSSafeReleaseNULL(milliNits); OSSafeReleaseNULL(parameters);
        __atomic_store_n(&ebPublishing, false, __ATOMIC_RELAXED);
        erhai_backlight_stats[11] = erhai_backlight_stats[11] + 1;
    }
    bool writeLevel(uint32_t value) {
        bool ok = false;
        for (unsigned bus = 0; bus < 2; ++bus) {
            if (!usable[bus]) continue;
            if (ebWrite(se[bus], ebBrtLsb, value & 7u) && ebWrite(se[bus], ebBrtMsb, (value >> 3) & 0xFFu)) ok = true;
            else erhai_backlight_stats[3] = erhai_backlight_stats[3] + 1;
        }
        if (ok) erhai_backlight_stats[2] = value;
        return ok;
    }
    void requestLevel(uint32_t target, uint32_t ms = 0) {
        const uint32_t hold = ebBootLevel ? ebBootLevel : ebDiagnosticFloor;
        if (target < hold && mach_absolute_time() < ebBootDeadline) target = hold;
        else if (!target) return; // A late zero restore must not overwrite the active brightness.
        const uint64_t request = ebRequestPending | ((uint64_t)target << 16) | ms;
        __atomic_store_n(&pending, request, __ATOMIC_RELEASE);
        timer->setTimeoutUS(1);
    }

    static void applyRequest(OSObject *owner, IOTimerEventSource *sender) {
        auto *self = static_cast<ErhaiBacklight *>(owner);
        const uint64_t now = mach_absolute_time();
        const uint64_t request = __atomic_exchange_n(&self->pending, 0, __ATOMIC_ACQ_REL);
        if (request & ebRequestPending) {
            self->from = self->level;
            self->goal = (uint32_t)(request >> 16);
            self->durationMs = (uint16_t)request;
            self->started = now;
        }
        uint64_t elapsedNs = 0;
        absolutetime_to_nanoseconds(now - self->started, &elapsedNs);
        const uint64_t durationNs = (uint64_t)self->durationMs * NSEC_PER_MSEC;
        const uint32_t next = ebInterpolate(self->from, self->goal, elapsedNs, durationNs);
        if (next != self->level && self->writeLevel(next)) {
            self->level = next;
            self->publish(next);
        }
        if (elapsedNs < durationNs) sender->setTimeoutMS(ebFadeStepMs);
    }

    void setBrightnessKey(const char *key, OSObject *value) {
        noteKey(key, value);
        OSNumber *number = OSDynamicCast(OSNumber, value);
        if (!key || !number || !timer) return;
        const int32_t raw = (int32_t)number->unsigned32BitValue();
        if (!strcmp(key, "brightness")) requestLevel(ebLevel(raw));
        if (!strcmp(key, "brightness-nits")) requestLevel(ebNitsLevel(raw));
    }

    void free() override {
        OSSafeReleaseNULL(timer);
        OSSafeReleaseNULL(loop);
        for (auto &map : seMap) OSSafeReleaseNULL(map);
        OSSafeReleaseNULL(gccMap);
        IOService::free();
    }
public:
    bool initService() {
        IOMemoryDescriptor *range = IOMemoryDescriptor::withPhysicalAddress(0x100000ull, 0x60000ull, kIODirectionOutIn);
        if (range) {gccMap = range->map(kIOMapInhibitCache); range->release();}
        if (!gccMap || !gccMap->getVirtualAddress()) {erhai_backlight_stats[0] = 2; return false;}
        gcc = reinterpret_cast<volatile uint32_t *>(gccMap->getVirtualAddress());
        for (unsigned bus = 0; bus < 2; ++bus) {
            usable[bus] = bringup(bus);
            if (usable[bus]) erhai_backlight_stats[5] |= 1u << bus;
        }
        if (!usable[0] && !usable[1]) {erhai_backlight_stats[0] = 2; return false;}
        uint32_t lsb = 0, msb = 0;
        level = ebMaxLevel / 2;
        for (unsigned bus = 0; bus < 2; ++bus)
            if (usable[bus] && ebRead(se[bus], ebBrtLsb, &lsb) && ebRead(se[bus], ebBrtMsb, &msb)) {
                level = (msb << 3) | (lsb & 7u);
                erhai_backlight_stats[7] = level;
                break;
            }
        ebBootLevel = level;
        nanoseconds_to_absolutetime(ebBootHoldMs * NSEC_PER_MSEC, &ebBootDeadline);
        ebBootDeadline += mach_absolute_time();
        goal = level;
        loop = IOWorkLoop::workLoop();
        timer = IOTimerEventSource::timerEventSource(this, &ErhaiBacklight::applyRequest);
        if (!loop || !timer || loop->addEventSource(timer) != kIOReturnSuccess) {
            erhai_backlight_stats[0] = 6;
            return false;
        }
        uint32_t control = 1;
        if (!PE_parse_boot_argn("backlight-control", &control, sizeof control))
            PE_parse_boot_argn("sheng-backlight-control", &control, sizeof control);
        if (control == 1 && impersonate()) {
#ifndef ERHAI_STANDARD_DISPLAY_PERMISSIONS
            // The grant names the processes the patched property path accepts; the conformance above is what makes CoreBrightness take
            // this service at all.
            setProperty("NativeSandboxGrantProcess", "backboardd,WindowServer,corebrightnessd");
#endif
            setProperty("backlight-control", true);
            // Upstream measured this on hardware (UniXNU-sheng aef0a0e3, 2026-11-21, "enable macOS WindowServer/corebrightnessd backlight
            // control"): BrightnessControl's BCAppleBacklightBrtControl setNits:error: refuses to write an AppleARMBacklight directly unless
            // dfr-brightness-control or force-brightness-control is present as a one-byte non-zero OSData. Without it the service is found,
            // its parameters are read, and no write ever arrives - which is exactly what this board showed.
            const uint8_t force = 1;
            if (OSData *data = OSData::withBytes(&force, sizeof force)) {
                setProperty("force-brightness-control", data);
                data->release();
            }
            erhai_backlight_stats[6] = 1;
        }
        publish(level);
        __atomic_store_n(&ebRegisteredService, static_cast<IORegistryEntry *>(this), __ATOMIC_RELEASE);
        registerService();
        erhai_backlight_stats[0] = 1;
        return true;
    }
    // CoreBrightness normally hands a whole dictionary to setProperties, but the singular entry point is what a single key goes through.
    // Both are counted, and a bare "brightness" number is applied here, so a client that uses either form reaches the panel.
    using IOService::getProperty;
    // A client that finds this service reads the published parameters from it; counting those reads says whether CoreBrightness
    // looked at all, which is the one thing the request counters cannot tell apart from a client that looked and declined.
    OSObject *getProperty(const char *key) const override {
        ebNoteCaller();
        if (key && !strcmp(key, "IODisplayParameters") && !__atomic_load_n(&ebPublishing, __ATOMIC_RELAXED)) {
            erhai_backlight_stats[10] = erhai_backlight_stats[10] + 1;
        }
        return IOService::getProperty(key);
    }
    using IOService::setProperty;
    OSObject *getProperty(const OSSymbol *key) const override {
        ebNoteCaller();
        if (key && !__atomic_load_n(&ebPublishing, __ATOMIC_RELAXED) && !strcmp(key->getCStringNoCopy(), "IODisplayParameters"))
            erhai_backlight_stats[23] = erhai_backlight_stats[23] + 1;
        return IOService::getProperty(key);
    }
    // The string overloads canonicalize their keys and dispatch here.
    bool setProperty(const OSSymbol *key, OSObject *value) override {
        ebNoteCaller();
        if (key) setBrightnessKey(key->getCStringNoCopy(), value);
        return IOService::setProperty(key, value);
    }
    // Count backlight-level and backlight-nits separately from the upstream brightness-nits request.
    void noteKey(const char *key, OSObject *value) {
        if (!key || __atomic_load_n(&ebPublishing, __ATOMIC_RELAXED)) return;
        OSNumber *number = OSDynamicCast(OSNumber, value);
        if (!strcmp(key, "brightness")) {
            erhai_backlight_stats[8] = erhai_backlight_stats[8] + 1;
        } else if (!strcmp(key, "backlight-level")) {
            erhai_backlight_stats[16] = erhai_backlight_stats[16] + 1;
            if (number) erhai_backlight_stats[17] = number->unsigned32BitValue();
            if (number && timer) requestLevel(ebLevel((int32_t)number->unsigned32BitValue()));
        } else if (!strcmp(key, "backlight-nits")) {
            erhai_backlight_stats[18] = erhai_backlight_stats[18] + 1;
            if (number) erhai_backlight_stats[19] = number->unsigned32BitValue();
        } else if (!strcmp(key, "brightness-nits")) {
            if (number) __atomic_store_n(&erhai_backlight_nits_raw, number->unsigned32BitValue(), __ATOMIC_RELAXED);
            __atomic_fetch_add(&erhai_backlight_nits_single, 1, __ATOMIC_RELAXED);
        } else if (!strcmp(key, "FadePeriod")) {
            erhai_backlight_stats[20] = erhai_backlight_stats[20] + 1;
        } else if (!strcmp(key, "backlight-control")) {
            erhai_backlight_stats[21] = erhai_backlight_stats[21] + 1;
        } else {
            erhai_backlight_stats[22] = erhai_backlight_stats[22] + 1;
        }
    }
    IOReturn setProperties(OSObject *properties) override {
        ebNoteCaller();
        OSDictionary *dictionary = OSDynamicCast(OSDictionary, properties);
        if (!dictionary) return kIOReturnBadArgument;
        OSObject *nitsObject = dictionary->getObject("brightness-nits");
        OSNumber *nits = OSDynamicCast(OSNumber, nitsObject);
        if (nitsObject) {
            if (nits) __atomic_store_n(&erhai_backlight_nits_raw, nits->unsigned32BitValue(), __ATOMIC_RELAXED);
            __atomic_fetch_add(&erhai_backlight_nits_dict, 1, __ATOMIC_RELAXED);
        }
        OSNumber *brightness = OSDynamicCast(OSNumber, dictionary->getObject("brightness"));
        if (!brightness && !nits) return kIOReturnSuccess;
        OSNumber *fade = OSDynamicCast(OSNumber, dictionary->getObject("FadePeriod"));
        const uint32_t target = brightness ? ebLevel((int32_t)brightness->unsigned32BitValue())
                                           : ebNitsLevel((int32_t)nits->unsigned32BitValue());
        __atomic_fetch_add(&erhai_backlight_stats[1], 1, __ATOMIC_RELAXED);
        erhai_backlight_stats[9] = (uint32_t)proc_selfpid();
        requestLevel(target, fade ? ebFadeMs(fade->unsigned32BitValue()) : 0);
        return kIOReturnSuccess;
    }
};
OSDefineMetaClassAndStructors(ErhaiBacklight, IOService)

static ErhaiBacklight *erhaiBacklightService;

// Called from the display's start once the panel is up, so the service attaches after the framebuffer the slider belongs to.
extern "C" void erhai_backlight_probe(IOService *anchor) {
    if (erhaiBacklightService) return;
    // The service is published under the platform expert, as the upstream service is. Attaching it under the display's own provider instead
    // was tried on hardware: the attach inside the display's start deadlocks on the registry plane and the boot stops at the logo, so the
    // anchor argument is deliberately ignored.
    (void)anchor;
    IOService *platform = IOService::getPlatform();
    erhai_backlight_stats[15] = 2;
    if (!platform) {erhai_backlight_stats[0] = 4; return;}
    ErhaiBacklight *service = new ErhaiBacklight;
    if (!service) {erhai_backlight_stats[0] = 3; return;}
    if (!service->init()) {service->release(); erhai_backlight_stats[0] = 3; return;}
    if (!service->attach(platform)) {service->release(); erhai_backlight_stats[0] = 5; return;}
    if (!service->initService()) {service->release(); erhai_backlight_stats[0] = 2; return;}
    erhaiBacklightService = service;
}
