/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "ErhaiPcie.h"
#include <cassert>
#include <map>

using namespace ErhaiPcie;
struct Machine {
    std::map<unsigned, uint32_t> regs[3];
    bool accessible = true, perst = true, trained = true, atuStall = false, flap = false;
    unsigned configReads = 0, writes = 0, elapsed = 0;
    uint32_t target = 0x110e17cb;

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
                    assert(offset == 0 && l0);
                    assert(m.regs[2][4] & 0x80000000u);
                    assert(m.regs[2][8] == 0x40100000 && m.regs[2][0x10] == 0x401fffff);
                    assert(m.regs[2][0x14] == 0x01000000 && m.regs[2][0] == 4);
                    return m.configReads++ == 0 ? 0xffff0001u : m.target;
                }
                return m.regs[unsigned(w)][offset];
            },
            [](void *p, Window w, uint32_t offset, uint32_t value) {
                auto &m = *static_cast<Machine *>(p);
                assert(m.accessible && w != Window::Config);
                if (w == Window::Dbi && offset == 4) assert(false);
                if (w == Window::Atu && offset == 4 && value != 0 && m.atuStall) return;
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
