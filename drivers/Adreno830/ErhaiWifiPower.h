/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef ERHAI_WIFI_POWER_H
#define ERHAI_WIFI_POWER_H

#include "Sm8750Rpmh.h"

namespace ErhaiWifiPower {

// The OPD2413 DTB supply graph, with a parent listed before its children.
// DT bounds are board constraints, never a request to change an existing vote.
enum Supply : unsigned { Smpd1, Smpd4, Smpf5, Smpg3, Smpi7, Ldof1, Ldof2, Ldof3, Ldog3, SupplyCount };
struct Rail {
    const char *resource;
    Supply parent;
    uint16_t minimumMv, maximumMv;
};

constexpr Rail rails[] = {
    {"smpd1", SupplyCount, 880, 1100},
    {"smpd4", SupplyCount, 852, 1036},
    {"smpf5", SupplyCount, 852, 1000},
    {"smpg3", SupplyCount, 1856, 2000},
    {"smpi7", SupplyCount, 1224, 1340},
    {"ldof1", Smpd1, 880, 920},
    {"ldof2", Smpi7, 1200, 1200},
    {"ldof3", Smpg3, 1800, 1800},
    {"ldog3", Smpi7, 1200, 1256},
};
static_assert(sizeof rails / sizeof *rails == SupplyCount, "supply map size");

struct Preflight {
    uint32_t addr[SupplyCount];
    uint32_t resolved;
    uint32_t ready;
};

static inline Preflight resolve(const Sm8750CmdDb *db) {
    Preflight plan{};
    for (unsigned i = 0; i < SupplyCount; ++i) {
        uint32_t address = 0;
        if (Sm8750CmdDbVrm(db, rails[i].resource, &address) != Sm8750RpmhOk || !address)
            continue;
        plan.addr[i] = address;
        plan.resolved |= 1u << i;
    }
    // An alias between distinct rails makes both addresses unsafe to use.
    uint32_t ambiguous = 0;
    for (unsigned i = 0; i < SupplyCount; ++i) {
        if (!plan.addr[i]) continue;
        for (unsigned j = 0; j < i; ++j) {
            if (plan.addr[i] == plan.addr[j]) ambiguous |= (1u << i) | (1u << j);
        }
    }
    plan.resolved &= ~ambiguous;
    for (unsigned i = 0; i < SupplyCount; ++i) {
        const auto parent = rails[i].parent;
        const auto bit = 1u << i;
        if (!(plan.resolved & bit)) continue;
        if (parent == SupplyCount || (plan.ready & (1u << parent))) plan.ready |= bit;
    }
    return plan;
}


// A VRM resource holds the set point in mV at +0, the enable at +4 and the mode at +8; 7 is the normal power mode. The same layout the
// board's own macOS port votes with (PianoWcnRails.h), so a rail enabled there is described the same way here.
enum : uint8_t { VrmVoltage = 0, VrmEnable = 4, VrmMode = 8 };
constexpr uint32_t VrmModeNormal = 7;

struct Vote {
    uint32_t addr;
    uint8_t reg;
    uint32_t value;
};

struct VotePlan {
    Vote cmd[SupplyCount * 3];
    unsigned count;
    uint32_t off;       /* rails that read disabled */
    uint32_t touched;   /* rails this plan sends at least one command for */
};

// What to send so the rails the OS needs are on. Only a rail whose enable bit reads 0 is touched: an enabled rail keeps whatever the
// boot chain left it at, and a voltage below the board minimum is raised to that minimum, never lowered. `sample[i]` packs mV in [15:0]
// and the enable bit in [24], the SPMI observer's layout. A rail missing from `ready`, or not sampled at all, gets no command.
inline VotePlan planEnables(const Preflight &plan, const uint32_t *sample)
{
    VotePlan out{};
    if (!sample) return out;
    for (unsigned i = 0; i < SupplyCount; ++i) {
        const uint32_t bit = 1u << i;
        if (!(plan.ready & bit)) continue;
        const uint32_t millivolts = sample[i] & 0xffffu;
        if ((sample[i] >> 24) & 1u) continue;          /* already enabled: leave it as the boot chain set it */
        out.off |= bit;
        if (out.count + 3 > sizeof out.cmd / sizeof *out.cmd) break;
        if (millivolts < rails[i].minimumMv) out.cmd[out.count++] = {plan.addr[i], VrmVoltage, rails[i].minimumMv};
        out.cmd[out.count++] = {plan.addr[i], VrmMode, VrmModeNormal};
        out.cmd[out.count++] = {plan.addr[i], VrmEnable, 1};
        out.touched |= bit;
    }
    return out;
}
} // namespace ErhaiWifiPower
#endif
