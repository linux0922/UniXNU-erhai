// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2413 buttons from the stock DTB. Read peripheral status through the
// SPMI v7 observer only, leaving PMIC pin setup and interrupt routing alone.
#include <IOKit/IOMemoryDescriptor.h>
#include "ErhaiSpmiObserver.h"

extern "C" { volatile int32_t erhai_button_stats[4]; }

namespace {
constexpr uint8_t powerKey = 1u << 1, volumeUp = 1u << 2, volumeDown = 1u << 3;
constexpr uint32_t ponPpid = 0x013, volumeDownPpid = 0x18d;

ErhaiSpmiObserver::State observerState;

IOMemoryMap *mapObserver(uint64_t address, uint64_t bytes)
{
    auto *range = IOMemoryDescriptor::withPhysicalAddress(address, bytes, kIODirectionInOut);
    if (!range) return nullptr;
    auto *mapping = range->map(kIOMapInhibitCache);
    range->release();
    return mapping;
}

bool readObserver(volatile uint32_t *registers, int apid, uint8_t reg, uint8_t *bytes, unsigned count)
{
    if (!registers || apid < 0) return false;
    return ErhaiSpmiObserver::read(observerState, unsigned(apid), reg, bytes, count,
        [&](uint32_t off) { return registers[off / 4]; },
        [&](uint32_t off, uint32_t word) {
            registers[off / 4] = word;
            __asm__ volatile("dsb sy" ::: "memory");
        },
        [](unsigned us) { IODelay(us); }) == ErhaiSpmiObserver::Result::Ok;
}

class ErhaiButtonReader {
    IOMemoryMap *observer = nullptr;
    volatile uint32_t *registers = nullptr;
    int pon = -1, gpio = -1;

    bool read(int apid, uint8_t &value) const {
        return readObserver(registers, apid, 0x10, &value, 1);
    }

public:
    bool prepare() {
        auto *core = mapObserver(0x0c400000, 0x3000);
        auto *owners = mapObserver(0x0c42d000, 0x4000);
        if (core && core->getVirtualAddress() && owners && owners->getVirtualAddress()) {
            auto *mmio = reinterpret_cast<volatile uint32_t *>(core->getVirtualAddress());
            auto *owner = reinterpret_cast<volatile uint32_t *>(owners->getVirtualAddress());
            const uint32_t version = mmio[0], count = mmio[1] & 0x7ffu;
            if (version >= 0x70000000u && version < 0x80000000u && count && count <= 1024) {
                for (unsigned apid = 0; apid < count; ++apid) {
                    const uint32_t entry = mmio[0x2000 / 4 + apid];
                    if (!(entry & (1u << 24)) || (owner[apid] & 7u)) continue;
                    const uint32_t ppid = (entry >> 8) & 0xfffu;
                    if (ppid == ponPpid) pon = (int)apid;
                    if (ppid == volumeDownPpid) gpio = (int)apid;
                }
                if (pon >= 0 && gpio >= 0)
                    observer = mapObserver(0x0c440000, ((uint64_t)count * 0x20 + 0xfff) & ~0xfffull);
            }
        }
        OSSafeReleaseNULL(core);
        OSSafeReleaseNULL(owners);
        if (observer) registers = reinterpret_cast<volatile uint32_t *>(observer->getVirtualAddress());
        if (!registers) OSSafeReleaseNULL(observer);
        return registers != nullptr;
    }

    void close() {
        registers = nullptr;
        pon = gpio = -1;
        OSSafeReleaseNULL(observer);
    }

    static constexpr uint8_t mask(uint8_t ponStatus, uint8_t gpioStatus) {
        return ((ponStatus & 0x80) ? powerKey : 0) |
               ((ponStatus & 0x40) ? volumeUp : 0) |
               ((gpioStatus & 1) ? 0 : volumeDown);
    }

    bool sample(uint8_t &keys) const {
        uint8_t ponStatus = 0, gpioStatus = 0;
        if (!read(pon, ponStatus) || !read(gpio, gpioStatus)) return false;
        keys = mask(ponStatus, gpioStatus);
        return true;
    }
};
}


// Order matches the local Command DB/VRM overlay. Page formulas and identity
// checks are from the same-board macOS PM8550VE observer survey.
extern "C" int erhai_spmi_wifi_rails(uint32_t *out, unsigned count)
{
    constexpr uint16_t ppid[] = {0x39b, 0x3a4, 0x5a7, 0x6a1, 0x8ad, 0x5c1, 0x5c2, 0x5c3, 0x6c3};
    constexpr unsigned rails = sizeof ppid / sizeof *ppid;
    if (!out || count != rails) return -22;
    for (unsigned i = 0; i < rails; ++i) out[i] = 0;
    auto *core = mapObserver(0x0c400000, 0x3000);
    auto *owners = mapObserver(0x0c42d000, 0x1000);
    auto *observer = mapObserver(0x0c440000, 0x8000);
    const auto address = [](IOMemoryMap *m) -> volatile uint32_t * {
        return m ? reinterpret_cast<volatile uint32_t *>(m->getVirtualAddress()) : nullptr;
    };
    auto *map = address(core);
    auto *owner = address(owners);
    auto *registers = address(observer);
    int result = -5;
    if (map && owner && registers) {
        const uint32_t version = map[0], apids = map[1] & 0x7ffu;
        if (version >= 0x70000000u && version < 0x80000000u && apids && apids <= ErhaiSpmiObserver::maxApids) {
            result = 0;
            for (unsigned rail = 0; rail < rails; ++rail) {
                int apid = -1;
                for (unsigned i = 0; i < apids; ++i) {
                    const uint32_t entry = map[0x2000 / 4 + i];
                    if (!entry || entry == UINT32_MAX || ((entry >> 8) & 0xfff) != ppid[rail]) continue;
                    if (apid < 0) apid = int(i);
                    if (!(owner[i] & 7)) { apid = int(i); break; }
                }
                if (apid < 0) continue;
                uint8_t identity[2]{}, repeat[2]{}, regs[7]{};
                if (!readObserver(registers, apid, 4, identity, 2) ||
                    !readObserver(registers, apid, 4, repeat, 2) ||
                    identity[0] != repeat[0] || identity[1] != repeat[1])
                    continue;
                const bool smps = rail < 5;
                if (identity[0] != (smps ? 0x1c : 0x04) || identity[1] != (smps ? 0x11 : 0xad) ||
                    !readObserver(registers, apid, 0x40, regs, 7) || (regs[0] == 0xff && regs[1] == 0xff))
                    continue;
                out[rail] = 0x80000000u | uint32_t(regs[0]) | (uint32_t(regs[1]) << 8) |
                            (uint32_t(regs[5]) << 16) | (uint32_t(!!(regs[6] & 0x80)) << 24);
                result |= 1u << rail;
            }
        }
    }
    OSSafeReleaseNULL(observer);
    OSSafeReleaseNULL(owners);
    OSSafeReleaseNULL(core);
    return result;
}
