/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "ErhaiPcieGcc.h"
#include "ErhaiQmpV7.h"
#include <cassert>
#include <map>

extern "C" { volatile uint32_t sm8750_gcc_vote_owner = 0; }
using namespace ErhaiPcieGcc;

struct Device {
    std::map<uint32_t, uint32_t> regs;
    uint32_t ref = 0;
    unsigned elapsed = 0, writes = 0, phyWrites = 0;
    bool domainStall = false, rcgStall = false;
    State state;

    Device() : regs{{0, 1u << 31}, {0x5214c, 0xf}, {0x52000, 1u << 15},
                    {0x52008, 1u << 13}, {0x6b080, 2}, {0x6b06c, 1}, {0x6b000, 0x10}} {}
    Io io() {
        return {this,
            [](void *p, Window w, uint32_t reg) {
                auto &d = *static_cast<Device *>(p);
                if (w == Window::Tcsr) { assert(reg == 0); return d.ref; }
                if (reg == 0x5214c || reg == 0x52000 || reg == 0x52008)
                    assert(sm8750_gcc_vote_owner == 0x57494649);
                if (reg == 0x6b008 || reg == 0x6c004)
                    return d.domainStall || (d.regs[0x5214c] & (reg == 0x6b008 ? 1 : 4)) ? 0u : 1u << 16;
                if (reg == 0x6b068 || reg == 0x6b084) {
                    auto &state = d.regs[reg];
                    if (!d.rcgStall) state &= ~1u;
                    return state;
                }
                return d.regs[reg];
            },
            [](void *p, Window w, uint32_t reg, uint32_t value) {
                auto &d = *static_cast<Device *>(p);
                ++d.writes;
                if (w == Window::Tcsr) { assert(reg == 0); d.ref = value; return; }
                if (reg == 0x5214c || reg == 0x52000 || reg == 0x52008)
                    assert(sm8750_gcc_vote_owner == 0x57494649);
                d.regs[reg] = value;
            },
            [](void *p, unsigned us) { static_cast<Device *>(p)->elapsed += us; },
        };
    }
    ErhaiQmpV7::Io phy() {
        return {this,
            [](void *p) { return static_cast<Device *>(p)->state.phase == Phase::Ready; },
            [](void *, uint32_t) { return 0u; },
            [](void *p, uint32_t off, uint32_t value) {
                auto &d = *static_cast<Device *>(p);
                if (off == 0x444 && value == 3) assert((d.regs[0x6b080] & 3) == 0);
                ++d.phyWrites;
            },
            [](void *p, bool on) {
                auto &d = *static_cast<Device *>(p);
                assert(d.phyWrites >= 124);
                return setPipe(d.io(), d.state, on);
            },
            [](void *p, unsigned us) { static_cast<Device *>(p)->elapsed += us; },
        };
    }
};

int main() {
    Device d;
    assert(ErhaiQmpV7::start(d.phy()).status == ErhaiQmpV7::Status::MissingPrerequisite);
    assert(prepare(d.io(), d.state));
    assert(d.state.phase == Phase::Ready && d.elapsed == 4011 && d.ref == 1);
    assert(d.regs[0x5214c] == 0xa && d.regs[0x6b06c] == 0x605 && d.regs[0x6b080] == 2);
    assert(d.regs[0x52008] == ((1u << 13) | 0x7f));
    assert(d.regs[0x6b000] == 0x10 && sm8750_gcc_vote_owner == 0);
    assert(ErhaiQmpV7::start(d.phy()).status == ErhaiQmpV7::Status::Ready && d.phyWrites == 126);
    assert(d.regs[0x6b080] == 0);
    // The board stops the PHY before removing the clocks and domain votes.
    assert(setPipe(d.io(), d.state, false));
    d.regs[0x52008] |= 1u << 24; // Another driver may acquire a separate vote before teardown.
    assert(restore(d.io(), d.state));
    assert(d.state.phase == Phase::Idle && d.regs[0x5214c] == 0xf && d.regs[0x6b06c] == 1);
    assert(d.regs[0x52008] == ((1u << 13) | (1u << 24)) && d.ref == 0 && d.regs[0x6b080] == 2);

    Device lock;
    sm8750_gcc_vote_owner = 123;
    assert(!prepare(lock.io(), lock.state) && lock.writes == 0 && lock.elapsed == 50000);
    assert(sm8750_gcc_vote_owner == 123);
    sm8750_gcc_vote_owner = 0;

    Device domains;
    domains.domainStall = true;
    assert(!prepare(domains.io(), domains.state) && domains.state.phase == Phase::Domains);
    assert(domains.elapsed == 2000 && restore(domains.io(), domains.state));
    assert(domains.regs[0x5214c] == 0xf);

    Device rcg;
    rcg.rcgStall = true;
    assert(!prepare(rcg.io(), rcg.state) && rcg.state.phase == Phase::Sources);
    assert(!restore(rcg.io(), rcg.state)); // Clock update still owns the RCG.
    assert(rcg.state.phase == Phase::Restoring && !setPipe(rcg.io(), rcg.state, true));
    rcg.rcgStall = false;
    assert(restore(rcg.io(), rcg.state));
    assert(rcg.regs[0x6b068] == 0 && rcg.regs[0x6b06c] == 1 && rcg.regs[0x5214c] == 0xf);

    Device active;
    active.regs[0x5214c] &= ~1u;
    assert(!prepare(active.io(), active.state) && active.writes == 0);
}
