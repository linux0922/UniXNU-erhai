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

} // namespace ErhaiWifiPower
#endif
