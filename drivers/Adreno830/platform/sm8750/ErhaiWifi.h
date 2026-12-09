/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
#include "ErhaiPcie.h"
#include "ErhaiPcieGcc.h"
#include "ErhaiQmpV7.h"
#include "ErhaiWifiPower.h"

namespace ErhaiWifi {
enum class Stage { Idle, Preflight, Reset, Interconnect, Clock, Controller, Phy, Radio, Endpoint, Ready };
struct Io {
    void *context;
    const Sm8750CmdDb *commandDb;
    const Sm8750RpmhIo *rpmh;
    ErhaiPcieGcc::Io gcc;
    ErhaiPcie::Io pcie;
    ErhaiQmpV7::Io phy;
    bool (*setWlanEnable)(void *, bool);
    bool (*setClockRequest)(void *, bool);
    // The caller owns the APPS DRV vote for SN4 and restores its previous vote on release.
    // A failed acquisition must leave that vote unchanged.
    bool (*setInterconnect)(void *, const Sm8750RpmhRequest &);
    bool (*releaseInterconnect)(void *);
    // What the board's own power monitor sees (SPMI on this board): index is ErhaiWifiPower::Supply, mV and the enable bit are the
    // hardware state. Optional. Without it the preflight falls back to the APPS DRV's RPMh votes, which only describe what this OS
    // voted - on a board whose rails were already turned on by the boot chain those read as zero.
    bool (*readRail)(void *, unsigned index, uint32_t *millivolts, bool *enabled);
};
struct State {
    ErhaiPcieGcc::State gcc{};
    ErhaiPcie::Result pcie{};
    Stage stage{};
    uint32_t railMask{}, railError{}, sn4{};
    ErhaiQmpV7::Status phyStatus{};
    bool perstTouched{}, clockRequestTouched{}, linkAttempted{}, nocHeld{}, phyStarted{}, wlanChanged{}, cleanupFailed{};
    ErhaiQmpV7::Io phyIo{};
    ErhaiPcieGcc::Io gccIo{};
};

int makeSn4Request(const Sm8750CmdDb *, Sm8750RpmhRequest &);
bool start(const Io &, State &);
bool stop(const Io &, State &);
} // namespace ErhaiWifi
