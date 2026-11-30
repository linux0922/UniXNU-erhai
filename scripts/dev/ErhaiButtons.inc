// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2413 buttons from the stock DTB. Read peripheral status through the
// SPMI v7 observer only, leaving PMIC pin setup and interrupt routing alone.
#include <IOKit/IOMemoryDescriptor.h>

extern "C" { volatile int32_t erhai_button_stats[4]; }

namespace {
constexpr uint8_t powerKey = 1u << 1, volumeUp = 1u << 2, volumeDown = 1u << 3;
constexpr uint32_t ponPpid = 0x013, volumeDownPpid = 0x18d;

class ErhaiButtonReader {
    IOMemoryMap *observer = nullptr;
    volatile uint32_t *registers = nullptr;
    int pon = -1, gpio = -1;

    static IOMemoryMap *map(uint64_t address, uint64_t bytes) {
        auto *range = IOMemoryDescriptor::withPhysicalAddress(address, bytes, kIODirectionInOut);
        if (!range) return nullptr;
        auto *mapping = range->map(kIOMapInhibitCache);
        range->release();
        return mapping;
    }

    bool read(int apid, uint8_t &value) const {
        volatile uint32_t *channel = registers + (0x20u * (unsigned)apid) / 4;
        channel[0] = (1u << 27) | (0x10u << 4); // EXT_READL, RT_STS, one byte
        __asm__ volatile("dsb sy" ::: "memory");
        for (unsigned attempt = 0; attempt < 100; ++attempt) {
            const uint32_t status = channel[2];
            if (status & 1u) {
                if (status & 0xeu) return false;
                value = (uint8_t)channel[6];
                return true;
            }
            IODelay(1);
        }
        return false;
    }

public:
    bool prepare() {
        auto *core = map(0x0c400000, 0x3000);
        auto *owners = map(0x0c42d000, 0x4000);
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
                    observer = map(0x0c440000, ((uint64_t)count * 0x20 + 0xfff) & ~0xfffull);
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
