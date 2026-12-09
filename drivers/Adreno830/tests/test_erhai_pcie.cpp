#include <initializer_list>
/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "ErhaiPcie.h"
#include <cassert>
#include <map>

using namespace ErhaiPcie;
struct Machine {
    std::map<unsigned, uint32_t> regs[3];
    bool accessible = true, perst = true, trained = true, atuStall = false, flap = false;
    bool corruptAssignment = false, stallClose = false;
    unsigned configReads = 0, writes = 0, elapsed = 0;
    uint32_t target = 0x110e17cb;
    uint32_t command = 0x00100000, bar = 4, upper = 0;
    uint32_t maskLow = 0xffff0004, maskHigh = UINT32_MAX;

    Machine() {
        regs[1][0] = 0x011017cb;
        regs[1][0x34] = 0x40;
        regs[1][0x40] = 0x10;
        regs[1][0x50] = 0x00220000; // link speed 2, width x2
    }

    Io io() {
        return {this,
            [](void *p) { return static_cast<Machine *>(p)->accessible; },
            [](void *p, Window w, uint32_t offset) {
                auto &m = *static_cast<Machine *>(p);
                assert(m.accessible);
                const bool ltssm = (m.regs[0][0x1b0] & 0x100) != 0;
                const bool l0 = ltssm && !m.perst && m.trained && (!m.flap || m.configReads == 0);
                if (w == Window::Dbi && offset == 0x728) return l0 ? 0x11u : 0u;
                if (w == Window::Dbi && offset == 0x72c) return l0 ? 0x10u : 0u;
                if (w == Window::Config) {
                    assert(l0);
                    assert(m.regs[2][4] & 0x80000000u);
                    assert(m.regs[2][8] == 0x40100000 && m.regs[2][0x10] == 0x401fffff);
                    assert(m.regs[2][0x14] == 0x01000000 && m.regs[2][0] == 4);
                    if (offset == 0) return m.configReads++ == 0 ? 0xffff0001u : m.target;
                    if (offset == 4) return m.command;
                    if (offset == 0x10) return m.bar == UINT32_MAX ? m.maskLow : m.bar;
                    if (offset == 0x14) return m.upper == UINT32_MAX ? m.maskHigh : m.upper;
                    return 0u;
                }
                return m.regs[unsigned(w)][offset];
            },
            [](void *p, Window w, uint32_t offset, uint32_t value) {
                auto &m = *static_cast<Machine *>(p);
                assert(m.accessible);
                if (w == Window::Config) {
                    assert(m.regs[2][4] & (1u << 31));
                    if (offset == 0x10) m.bar = m.corruptAssignment && value == 0x40300004 ? 0x40400004 : value;
                    else if (offset == 0x14) m.upper = value;
                    else if (offset == 4) {
                        assert(value <= 2);
                        m.command = (m.command & 0xffff0000u) | value;
                    } else assert(false);
                    return;
                }
                if (w == Window::Dbi && offset == 4) assert(value <= 2);
                if (w == Window::Atu && offset == 4 && value != 0 && m.atuStall) return;
                if (w == Window::Atu && offset == 4 && value == 0 && m.stallClose) return;
                ++m.writes;
                m.regs[unsigned(w)][offset] = value;
            },
            [](void *p, bool asserted) {
                auto &m = *static_cast<Machine *>(p);
                if (!asserted) assert(m.elapsed >= 100000 && (m.regs[0][0x1b0] & 0x100) == 0);
                m.perst = asserted;
                return true;
            },
            [](void *p, unsigned us) { static_cast<Machine *>(p)->elapsed += us; },
        };
    }
};

int main() {
    Machine gated;
    Result result;
    gated.accessible = false;
    assert(!prepare(gated.io(), result) && gated.writes == 0);
    assert(!identify(gated.io(), result));

    Machine ok;
    assert(prepare(ok.io(), result) && identify(ok.io(), result));
    assert(result.stage == Stage::Found && result.endpointId == 0x110e17cb && result.linkStatus == 0x22);
    assert(ok.configReads == 2 && ok.regs[2][4] == 0 && !ok.perst && ok.regs[1][4] == 0);
    assert(result.config[4] == 4);
    assert(configureBar(ok.io(), result, 0x40300000));
    assert(result.barSize == 0x10000 && result.config[4] == 0x40300004 && result.config[5] == 0);
    assert(ok.command == 0x00100000 && ok.regs[2][4] == 0 && !result.cleanupFailed);

    Machine largeBar;
    result = {};
    largeBar.maskLow = 0xffe00004;
    assert(prepare(largeBar.io(), result) && identify(largeBar.io(), result));
    assert(!configureBar(largeBar.io(), result, 0x63f00000));
    assert(largeBar.bar == 4 && largeBar.upper == 0 && largeBar.regs[2][4] == 0);
    assert(configureBar(largeBar.io(), result, 0x40300000));
    assert(result.barSize == 0x200000 && result.config[4] == 0x40400004);
    largeBar.regs[1][0x20] = 0x0000fff0;
    MhiSnapshot snapshot;
    const auto readMhi = [](void *ctx, uint32_t off) {
        auto &m = *static_cast<Machine *>(ctx);
        assert(m.regs[1][0x20] == 0x40504040);
        assert(m.regs[1][4] == 2 && (m.command & 0xffffu) == 2);
        assert(m.regs[2][0x204] == 0x80000000 && m.regs[2][0x208] == 0x40400000);
        assert(m.regs[2][0x210] == 0x405fffff && m.regs[2][0x214] == 0x40400000);
        switch (off) {
        case 0x00: return 0x100u;
        case 0x08: return 0x01000000u;
        case 0x28: return 0x100u;
        case 0x2c: return 0x224u;
        case 0x48: return 1u;
        case 0x128: return 0u; // PBL is a valid zero value.
        default: assert(false); return UINT32_MAX;
        }
    };
    assert(probeBar(largeBar.io(), result, readMhi, &largeBar, snapshot) == BarProbe::Ready);
    assert(snapshot.length == 0x100 && snapshot.status == 1 && !result.cleanupFailed);
    assert(snapshot.version == 0x01000000 && snapshot.bhiOffset == 0x100 &&
           snapshot.bhieOffset == 0x224 && snapshot.execEnv == 0);
    assert(largeBar.command == 0x100000 && largeBar.regs[1][4] == 0 && largeBar.regs[1][0x20] == 0xfff0);
    assert(largeBar.regs[2][4] == 0 && largeBar.regs[2][0x204] == 0);
    const auto guardedMhi = [](void *ctx, uint32_t off) -> uint32_t {
        switch (off) {
        case 0x00: return 0x100;
        case 0x28: return *static_cast<uint32_t *>(ctx);
        case 0x08: case 0x2c: case 0x48: return 0;
        default: assert(false); return UINT32_MAX;
        }
    };
    for (uint32_t offset : {0u, 0x80u, 0x101u, 0xfd8u, UINT32_MAX}) {
        assert(probeBar(largeBar.io(), result, guardedMhi, &offset, snapshot) == BarProbe::Ready);
        assert(snapshot.bhiOffset == offset && snapshot.execEnv == UINT32_MAX);
        assert(largeBar.command == 0x100000 && largeBar.regs[2][0x204] == 0);
    }
    const auto missingMhi = [](void *, uint32_t) { return UINT32_MAX; };
    assert(probeBar(largeBar.io(), result, missingMhi, nullptr, snapshot) == BarProbe::Registers);
    assert(largeBar.command == 0x100000 && largeBar.regs[2][0x204] == 0);

    Machine badBar;
    result = {};
    assert(prepare(badBar.io(), result) && identify(badBar.io(), result));
    badBar.maskHigh = 0; // A full 64-bit mask would need more than the board window.
    assert(!configureBar(badBar.io(), result, 0x40300000) && result.barSize == 0);
    assert(badBar.bar == 4 && badBar.upper == 0 && badBar.regs[2][4] == 0);
    badBar.maskHigh = UINT32_MAX;
    badBar.corruptAssignment = true;
    assert(!configureBar(badBar.io(), result, 0x40300000));
    assert(badBar.bar == 4 && badBar.upper == 0 && badBar.regs[2][4] == 0 && !result.cleanupFailed);
    badBar.corruptAssignment = false;
    badBar.stallClose = true;
    assert(!configureBar(badBar.io(), result, 0x40300000));
    assert(badBar.bar == 4 && badBar.upper == 0 && result.cleanupFailed);

    Machine noLink;
    result = {};
    noLink.trained = false;
    assert(prepare(noLink.io(), result) && !identify(noLink.io(), result));
    assert(result.stage == Stage::Training && noLink.configReads == 0);
    assert(noLink.perst && noLink.regs[0][0x1b0] == 0 && !result.cleanupFailed);

    Machine noAtu;
    result = {};
    noAtu.atuStall = true;
    assert(prepare(noAtu.io(), result) && !identify(noAtu.io(), result));
    assert(result.stage == Stage::Translation && noAtu.configReads == 0 && noAtu.perst);

    Machine wrong;
    result = {};
    wrong.target = 0x110717cb;
    assert(prepare(wrong.io(), result) && !identify(wrong.io(), result));
    assert(result.endpointId == wrong.target && wrong.configReads == 2 && wrong.regs[2][4] == 0 && wrong.perst);

    Machine lost;
    result = {};
    lost.flap = true;
    assert(prepare(lost.io(), result) && !identify(lost.io(), result));
    assert(lost.configReads == 1 && lost.regs[2][4] == 0 && lost.perst);

    Machine existing;
    result = {};
    existing.regs[2][4] = 0x80000000;
    assert(prepare(existing.io(), result) && !identify(existing.io(), result));
    assert(existing.configReads == 0 && existing.regs[2][4] == 0x80000000);
}
