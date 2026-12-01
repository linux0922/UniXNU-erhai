/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
#include "ErhaiWifi.h"

namespace ErhaiWifiMmio {
enum class Window { Gcc, Tcsr, Parf, Dbi, Atu, Config, Phy, Wlan, Perst, ClockRequest, Count };
struct Range { uint64_t address; uint32_t bytes; };
constexpr Range ranges[] = {
    {0x00100000, 0x6d000}, {0x0f204008, 4}, {0x01c00000, 0x3000},
    {0x40000000, 0xf1c}, {0x40001000, 0x1000}, {0x40100000, 0x100000},
    {0x01c06000, 0x2000}, {0x0f110000, 8}, {0x0f166000, 8}, {0x0f167000, 8},
};
static_assert(sizeof ranges / sizeof *ranges == unsigned(Window::Count), "one range per window");

struct Bus {
    void *context;
    uint32_t (*read)(void *, Window, uint32_t offset);
    void (*write)(void *, Window, uint32_t offset, uint32_t value);
    void (*delayUs)(void *, unsigned);
};
struct MappedBus {
    // One Device-nGnRE mapping per range, in Window order.
    volatile uint32_t *base[unsigned(Window::Count)]{};
    void (*delayUs)(unsigned){};
};
Bus bindMappedBus(MappedBus &);
struct Interconnect {
    void *context;
    bool (*acquire)(void *, const Sm8750RpmhRequest &);
    bool (*release)(void *);
};
struct Board {
    Bus bus;
    Interconnect noc;
    uint32_t savedClockRequest{};
    bool clockRequestSaved{};
};
ErhaiWifi::Io bind(Board &, const Sm8750CmdDb *, const Sm8750RpmhIo *);
} // namespace ErhaiWifiMmio
