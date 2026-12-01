/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "ErhaiPcie.h"

namespace ErhaiPcie {
namespace {
constexpr auto parf = Window::Parf, dbi = Window::Dbi, atu = Window::Atu, cfg = Window::Config;
constexpr uint32_t ltssm = 0x1b0, train = 1u << 8, regionControl = 4, regionEnable = 1u << 31;
constexpr uint32_t endpoint = 0x110e17cb;

bool write(const Io &io, Window window, uint32_t reg, uint32_t value)
{
    io.write(io.context, window, reg, value);
    return io.read(io.context, window, reg) == value;
}

bool update(const Io &io, Window window, uint32_t reg, uint32_t mask, uint32_t value)
{
    const uint32_t old = io.read(io.context, window, reg);
    if (old == UINT32_MAX) return false;
    if ((old & mask) == value) return true;
    io.write(io.context, window, reg, (old & ~mask) | value);
    const uint32_t current = io.read(io.context, window, reg);
    return current != UINT32_MAX && (current & mask) == value;
}

uint32_t pcieCapability(const Io &io)
{
    uint32_t offset = io.read(io.context, dbi, 0x34) & 0xfc;
    for (unsigned count = 0; count < 48 && offset >= 0x40; ++count) {
        const uint32_t cap = io.read(io.context, dbi, offset);
        if (cap == UINT32_MAX) break;
        if ((cap & 0xff) == 0x10) return offset;
        offset = (cap >> 8) & 0xfc;
    }
    return 0;
}

bool linkUp(const Io &io, Result &r)
{
    r.debug0 = io.read(io.context, dbi, 0x728);
    r.debug1 = io.read(io.context, dbi, 0x72c);
    constexpr uint32_t linkUpBit = 1u << 4, trainingBit = 1u << 29;
    return r.debug0 != UINT32_MAX && r.debug1 != UINT32_MAX && (r.debug0 & 0x3f) == 0x11 &&
        (r.debug1 & (linkUpBit | trainingBit)) == linkUpBit;
}

bool regionEnabled(const Io &io, bool enabled)
{
    for (unsigned retries = 0; retries != 5; ++retries) {
        const uint32_t value = io.read(io.context, atu, regionControl);
        if (value == UINT32_MAX) return false;
        if (((value & regionEnable) != 0) == enabled) return true;
        io.delayUs(io.context, 1000);
    }
    return false;
}

bool configureRegion(const Io &io)
{
    // Outbound region zero. CPU 0x40100000..0x401fffff becomes a CFG0 TLP to 01:00.0.
    constexpr struct { uint32_t reg, value; } settings[] = {
        {8, 0x40100000}, {0xc, 0}, {0x10, 0x401fffff}, {0x20, 0},
        {0x14, 1u << 24}, {0x18, 0}, {0, 4},
    };
    for (const auto &setting : settings)
        if (!write(io, atu, setting.reg, setting.value)) return false;
    io.write(io.context, atu, regionControl, regionEnable);
    return regionEnabled(io, true);
}
}

bool prepare(const Io &io, Result &r)
{
    if (r.stage != Stage::Idle || !io.controllerAccessible || !io.read || !io.write ||
        !io.setPerst || !io.delayUs || !io.controllerAccessible(io.context))
        return false;
    r.stage = Stage::Wrapper;
    const uint32_t state = io.read(io.context, parf, ltssm);
    if (state == UINT32_MAX || (state & train)) return false;
    return update(io, parf, 0x1000, 0xf, 4) && update(io, parf, 0x40, 1, 0) &&
        write(io, parf, 0x350, 0x40000000) && write(io, parf, 0x354, 0) &&
        write(io, parf, 0x634, 0x40001000) && write(io, parf, 0x638, 0) &&
        write(io, parf, 0x358, 0) && write(io, parf, 0x35c, 0x80000000) &&
        update(io, parf, 0, 1u << 29, 0) && update(io, parf, 0x174, 1u << 4, 1u << 4) &&
        update(io, parf, 0x1a8, 1u << 31, 1u << 31) && (r.stage = Stage::RootPort, true);
}

bool identify(const Io &io, Result &r)
{
    if (r.stage != Stage::RootPort || !io.controllerAccessible(io.context)) return false;
    r.rootId = io.read(io.context, dbi, 0);
    if (!(r.rootId & 0xffff) || (r.rootId & 0xffff) == 0xffff) return false;
    const uint32_t command = io.read(io.context, dbi, 4);
    if (command == UINT32_MAX || (command & 7)) return false;
    if (!update(io, dbi, 0x18, 0x00ffffff, 0x00010100)) return false;
    const uint32_t cap = pcieCapability(io);
    if (!cap) return false;
    const uint32_t linkControl2 = io.read(io.context, dbi, cap + 0x30);
    if (linkControl2 == UINT32_MAX) return false;
    // Write zero to the status half of this word. Restrict initial training to Gen2.
    io.write(io.context, dbi, cap + 0x30, (linkControl2 & 0xfff0) | 2);
    if ((io.read(io.context, dbi, cap + 0x30) & 0xf) != 2) return false;

    bool ownsRegion = false;
    const auto failed = [&]() {
        if (ownsRegion) io.write(io.context, atu, regionControl, 0);
        const bool regionOff = !ownsRegion || regionEnabled(io, false);
        const bool stopped = update(io, parf, ltssm, train, 0);
        const bool reset = io.setPerst(io.context, true);
        r.cleanupFailed = !regionOff || !stopped || !reset;
        return false;
    };
    r.stage = Stage::Reset;
    io.delayUs(io.context, 100000); // PERST# stays asserted after supplies and the PHY are ready.
    if (!io.setPerst(io.context, false)) return failed();
    io.delayUs(io.context, 1000);
    r.stage = Stage::Training;
    if (!update(io, parf, ltssm, train, train)) return failed();
    for (unsigned ms = 0; !linkUp(io, r); ++ms) {
        if (ms == 1000 || r.debug0 == UINT32_MAX || r.debug1 == UINT32_MAX) return failed();
        io.delayUs(io.context, 1000);
    }
    r.linkStatus = io.read(io.context, dbi, cap + 0x10) >> 16;
    r.stage = Stage::Translation;
    if (!regionEnabled(io, false)) return failed();
    ownsRegion = true;
    if (!configureRegion(io)) return failed();
    r.stage = Stage::Endpoint;
    for (unsigned retry = 0; retry < 100; ++retry) {
        if (!linkUp(io, r)) return failed();
        r.endpointId = io.read(io.context, cfg, 0);
        if (r.endpointId == endpoint) {
            io.write(io.context, atu, regionControl, 0);
            if (!regionEnabled(io, false)) return failed();
            r.stage = Stage::Found;
            return true;
        }
        if (r.endpointId != 0 && r.endpointId != UINT32_MAX && r.endpointId != 0xffff0001)
            return failed();
        io.delayUs(io.context, 10000);
    }
    return failed();
}
bool stopTraining(const Io &io)
{
    return io.controllerAccessible(io.context) && update(io, parf, ltssm, train, 0);
}
} // namespace ErhaiPcie
