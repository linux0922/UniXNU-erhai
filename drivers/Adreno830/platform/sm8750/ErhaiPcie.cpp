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
            r.config[0] = r.endpointId;
            for (unsigned i = 1; i < 8; ++i) r.config[i] = io.read(io.context, cfg, i * 4);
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
bool configureBar(const Io &io, Result &r, uint32_t base)
{
    constexpr uint32_t memFirst = 0x40300000u, memLast = 0x63ffffffu;
    if (r.stage != Stage::Found || base < memFirst || base > memLast ||
        !io.controllerAccessible(io.context) || !linkUp(io, r) || !regionEnabled(io, false)) return false;
    const auto close = [&]() {
        io.write(io.context, atu, regionControl, 0);
        const bool closed = regionEnabled(io, false);
        if (!closed) r.cleanupFailed = true;
        return closed;
    };
    if (!configureRegion(io) || !linkUp(io, r) || io.read(io.context, cfg, 0) != endpoint) {
        close();
        return false;
    }
    const uint32_t command = io.read(io.context, cfg, 4);
    const uint32_t original = io.read(io.context, cfg, 0x10);
    const uint32_t originalUpper = io.read(io.context, cfg, 0x14);
    // This path owns an unassigned 64-bit BAR on a cold device. Leave Command unchanged.
    if (command == UINT32_MAX || (command & 7u) || original != 4u || originalUpper != 0) {
        close();
        return false;
    }
    const auto restore = [&]() {
        io.write(io.context, cfg, 0x14, originalUpper);
        io.write(io.context, cfg, 0x10, original);
        const bool restored = io.read(io.context, cfg, 0x10) == original &&
                              io.read(io.context, cfg, 0x14) == originalUpper;
        if (!restored) r.cleanupFailed = true;
        return restored;
    };
    io.write(io.context, cfg, 0x10, 0xffffffffu);
    io.write(io.context, cfg, 0x14, 0xffffffffu);
    const uint32_t maskLow = io.read(io.context, cfg, 0x10);
    const uint32_t maskHigh = io.read(io.context, cfg, 0x14);
    const uint64_t mask = (uint64_t(maskHigh) << 32) | (maskLow & ~0xfu);
    const uint64_t size = ~mask + 1;
    if (!restore() || (maskLow & 0xfu) != original || !size || (size & (size - 1)) ||
        size > uint64_t(memLast) - base + 1) {
        close();
        return false;
    }
    const uint64_t aligned = (base + size - 1) & ~(size - 1);
    if (aligned + size - 1 > memLast) {
        close();
        return false;
    }
    r.barSize = uint32_t(size);
    const uint32_t wanted = uint32_t(aligned) | original;
    io.write(io.context, cfg, 0x10, wanted);
    const uint32_t low = io.read(io.context, cfg, 0x10);
    const uint32_t high = io.read(io.context, cfg, 0x14);
    if (low != wanted || high != 0 || io.read(io.context, cfg, 4) != command) {
        restore();
        close();
        return false;
    }
    if (!close()) {
        if (regionEnabled(io, true) && linkUp(io, r)) restore();
        close();
        return false;
    }
    r.config[1] = command;
    r.config[4] = low;
    r.config[5] = high;
    return true;
}

BarProbe probeBar(const Io &io, Result &r, uint32_t (*readBar)(void *, uint32_t), void *context,
                  MhiSnapshot &snapshot)
{
    constexpr uint32_t memory = 2, memRegion = 0x200;
    const uint32_t base = r.config[4] & ~15u;
    snapshot = {};
    if (!readBar || r.stage != Stage::Found || r.barSize < MhiProbeMapBytes || r.config[5] ||
        base < 0x40300000 || r.barSize > 0x64000000 - uint64_t(base) || base >= 0x64000000 ||
        !io.controllerAccessible(io.context) || !linkUp(io, r) || !regionEnabled(io, false) ||
        io.read(io.context, atu, memRegion + regionControl) != 0) return BarProbe::Preconditions;

    const uint32_t limit = base + r.barSize - 1;
    const uint32_t bridgeWindow = ((base >> 16) & 0xfff0u) | (limit & 0xfff00000u);
    const uint32_t oldWindow = io.read(io.context, dbi, 0x20);
    const uint32_t rootCommand = io.read(io.context, dbi, 4) & 0xffffu;
    if (oldWindow == UINT32_MAX || rootCommand == 0xffffu || (rootCommand & 7u))
        return BarProbe::Preconditions;

    const auto setCommand = [&](Window win, uint32_t command) {
        // A zero status half does not acknowledge PCI Status W1C bits.
        io.write(io.context, win, 4, command);
        return (io.read(io.context, win, 4) & 0xffffu) == command;
    };
    const auto finish = [&](BarProbe result, bool endpointTouched, bool bridgeTouched) {
        const bool endpointOff = !endpointTouched || (linkUp(io, r) && setCommand(cfg, 0));
        const bool rootOff = !bridgeTouched || setCommand(dbi, rootCommand);
        const bool bridgeRestored = !bridgeTouched || write(io, dbi, 0x20, oldWindow);
        const bool memOff = write(io, atu, memRegion + regionControl, 0);
        io.write(io.context, atu, regionControl, 0);
        if (!endpointOff || !rootOff || !bridgeRestored || !memOff || !regionEnabled(io, false)) {
            r.cleanupFailed = true;
            return BarProbe::Cleanup;
        }
        return result;
    };
    if (!configureRegion(io) || !linkUp(io, r) || io.read(io.context, cfg, 0) != endpoint ||
        (io.read(io.context, cfg, 4) & 0xffffu) || io.read(io.context, cfg, 0x10) != r.config[4] ||
        io.read(io.context, cfg, 0x14) != 0) return finish(BarProbe::Mapping, false, false);

    constexpr uint32_t offsets[] = {0, 8, 0xc, 0x10, 0x14, 0x18, 0x20};
    const uint32_t settings[] = {0, base, 0, limit, base, 0, 0};
    for (unsigned i = 0; i < sizeof offsets / sizeof *offsets; ++i)
        if (!write(io, atu, memRegion + offsets[i], settings[i])) return finish(BarProbe::Mapping, false, false);
    io.write(io.context, atu, memRegion + regionControl, regionEnable);
    bool memEnabled = false;
    for (unsigned i = 0; i < 5 && !memEnabled; ++i) {
        memEnabled = io.read(io.context, atu, memRegion + regionControl) == regionEnable;
        if (!memEnabled) io.delayUs(io.context, 1000);
    }
    if (!memEnabled) return finish(BarProbe::Mapping, false, false);
    if (!write(io, dbi, 0x20, bridgeWindow) || !setCommand(dbi, rootCommand | memory))
        return finish(BarProbe::Mapping, false, true);
    if (!setCommand(cfg, memory) || !linkUp(io, r)) return finish(BarProbe::Mapping, true, true);

    snapshot.length = readBar(context, 0x00);
    snapshot.status = readBar(context, 0x48);
    const bool valid = snapshot.length >= 0x4c && snapshot.length <= r.barSize &&
                       !(snapshot.length & 3u) && snapshot.status != UINT32_MAX && linkUp(io, r);
    if (valid) {
        snapshot.version = readBar(context, 0x08);
        snapshot.bhiOffset = readBar(context, 0x28);
        snapshot.bhieOffset = readBar(context, 0x2c);
        // The device supplies BAR-relative offsets. The BHI block can start
        // at MHIREGLEN. Only dereference EXECENV within the mapped first page.
        constexpr uint32_t execEnvOffset = 0x28;
        const uint32_t bhi = snapshot.bhiOffset;
        if (bhi >= snapshot.length && !(bhi & 3u) &&
            bhi <= MhiProbeMapBytes - execEnvOffset - sizeof(uint32_t))
            snapshot.execEnv = readBar(context, bhi + execEnvOffset);
    }
    return finish(valid && linkUp(io, r) ? BarProbe::Ready : BarProbe::Registers, true, true);
}

bool stopTraining(const Io &io)
{
    return io.controllerAccessible(io.context) && update(io, parf, ltssm, train, 0);
}
} // namespace ErhaiPcie
