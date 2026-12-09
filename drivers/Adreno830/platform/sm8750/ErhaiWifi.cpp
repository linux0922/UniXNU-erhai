/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "ErhaiWifi.h"

namespace ErhaiWifi {
namespace {
constexpr uint32_t allRails = (1u << ErhaiWifiPower::SupplyCount) - 1;

bool checkRails(const Io &io, State &state)
{
    const auto plan = ErhaiWifiPower::resolve(io.commandDb);
    if (plan.ready != allRails) {
        state.railError = allRails & ~plan.ready;
        return false;
    }
    for (unsigned i = 0; i < ErhaiWifiPower::SupplyCount; ++i) {
        uint32_t voltage = 0, enabled = 0;
        Sm8750RpmhResult result{};
        const auto &rail = ErhaiWifiPower::rails[i];
        if (io.readRail) {
            uint32_t railMv = 0;
            bool railOn = false;
            if (!io.readRail(io.context, i, &railMv, &railOn) || !railOn ||
                railMv < rail.minimumMv || railMv > rail.maximumMv) {
                state.railError = 1u << i;
                return false;
            }
            state.railMask |= 1u << i;
            continue;
        }
        const int rc = Sm8750RpmhReadVrm(io.rpmh, plan.addr[i], &voltage, &result);
        const int enableRc = rc ? rc : Sm8750RpmhReadVrm(io.rpmh, plan.addr[i] + 4, &enabled, &result);
        const uint32_t millivolts = voltage & 0x1fff;
        if (enableRc || enabled == UINT32_MAX || !(enabled & 1) ||
            millivolts < rail.minimumMv || millivolts > rail.maximumMv) {
            state.railError = 1u << i;
            return false;
        }
        state.railMask |= 1u << i;
    }
    return true;
}

ErhaiQmpV7::Io bindPhy(State &state)
{
    return {&state,
        [](void *p) {
            const auto &s = *static_cast<State *>(p);
            return s.gcc.phase == ErhaiPcieGcc::Phase::Ready &&
                   s.phyIo.csrAccessible(s.phyIo.context);
        },
        [](void *p, uint32_t off) {
            const auto &phy = static_cast<State *>(p)->phyIo;
            return phy.read(phy.context, off);
        },
        [](void *p, uint32_t off, uint32_t value) {
            const auto &phy = static_cast<State *>(p)->phyIo;
            phy.write(phy.context, off, value);
        },
        [](void *p, bool on) {
            auto &s = *static_cast<State *>(p);
            return ErhaiPcieGcc::setPipe(s.gccIo, s.gcc, on);
        },
        [](void *p, unsigned us) {
            const auto &phy = static_cast<State *>(p)->phyIo;
            phy.delayUs(phy.context, us);
        }};
}
}

int makeSn4Request(const Sm8750CmdDb *db, Sm8750RpmhRequest &request)
{
    request = {};
    uint32_t address = 0, unit = 0;
    uint16_t width = 0;
    uint8_t vcd = 0;
    const int rc = Sm8750CmdDbBcm(db, "SN4", &address, &unit, &width, &vcd);
    if (rc) return rc;
    if (!unit || !width || !address) return Sm8750RpmhCorrupt;
    // Gen2 x2 = 1 GB/s. The SM8750 PCIe memory NoC node is 8 bytes wide.
    uint64_t peak = (1000000000ull * width + uint64_t(unit) * 8 - 1) / (uint64_t(unit) * 8);
    if (peak > Sm8750RpmhBcmVoteMask) peak = Sm8750RpmhBcmVoteMask;
    request.cmd[0] = {address, Sm8750BcmCommand(1, 1, 0, uint32_t(peak))};
    request.count = 1;
    request.wait_mask = 1;
    return Sm8750RpmhOk;
}

bool stop(const Io &io, State &state)
{
    const auto fail = [&state]() { state.cleanupFailed = true; return false; };
    if (state.perstTouched) {
        if (!io.pcie.setPerst(io.pcie.context, true)) return fail();
        state.perstTouched = false;
    }
    if (state.linkAttempted) {
        if (state.pcie.cleanupFailed || !ErhaiPcie::stopTraining(io.pcie)) return fail();
        state.linkAttempted = false;
    }
    if (state.wlanChanged) {
        if (!io.setWlanEnable(io.context, false)) return fail();
        state.wlanChanged = false;
    }
    if (state.phyStarted) {
        if (!ErhaiQmpV7::stop(bindPhy(state))) return fail();
        state.phyStarted = false;
    }
    if (!ErhaiPcieGcc::restore(io.gcc, state.gcc)) return fail();
    if (state.clockRequestTouched) {
        if (!io.setClockRequest(io.context, false)) return fail();
        state.clockRequestTouched = false;
    }
    if (state.nocHeld && !io.releaseInterconnect(io.context)) return fail();
    state = {};
    return true;
}

bool start(const Io &io, State &state)
{
    if (state.stage != Stage::Idle || !io.commandDb || !io.rpmh || !io.setWlanEnable ||
        !io.setClockRequest || !io.setInterconnect || !io.releaseInterconnect || !io.gcc.read || !io.gcc.write ||
        !io.gcc.delayUs || !io.pcie.controllerAccessible || !io.pcie.read || !io.pcie.write ||
        !io.pcie.setPerst || !io.pcie.delayUs || !io.phy.csrAccessible || !io.phy.read ||
        !io.phy.write || !io.phy.delayUs) return false;
    state.gccIo = io.gcc;
    state.phyIo = io.phy;
    state.stage = Stage::Preflight;
    Sm8750RpmhRequest request{};
    if (!checkRails(io, state) || makeSn4Request(io.commandDb, request)) return false;
    state.sn4 = request.cmd[0].data;
    const auto failed = [&]() {
        const State failure = state;
        // Keep the live ownership record if cleanup fails, and the failure checkpoint otherwise.
        if (stop(io, state)) {
            state.stage = failure.stage;
            state.railMask = failure.railMask;
            state.sn4 = failure.sn4;
            state.pcie = failure.pcie;
            state.gcc.lastOffset = failure.gcc.lastOffset;
            state.gcc.lastValue = failure.gcc.lastValue;
            state.phyStatus = failure.phyStatus;
        }
        return false;
    };
    state.stage = Stage::Reset;
    state.perstTouched = true;
    if (!io.pcie.setPerst(io.pcie.context, true)) return failed();
    state.clockRequestTouched = true;
    if (!io.setClockRequest(io.context, true)) return failed();
    state.stage = Stage::Interconnect;
    if (!io.setInterconnect(io.context, request)) return failed();
    state.nocHeld = true;
    state.stage = Stage::Clock;
    if (!ErhaiPcieGcc::prepare(io.gcc, state.gcc)) return failed();
    state.stage = Stage::Controller;
    if (!ErhaiPcie::prepare(io.pcie, state.pcie)) return failed();
    state.stage = Stage::Phy;
    const auto phy = ErhaiQmpV7::start(bindPhy(state));
    state.phyStatus = phy.status;
    // A failed PIPE rollback leaves the PHY active until stopped explicitly.
    state.phyStarted = phy.status == ErhaiQmpV7::Status::Ready || !phy.pipeReleased;
    if (phy.status != ErhaiQmpV7::Status::Ready) return failed();
    state.stage = Stage::Radio;
    state.wlanChanged = true; // A failed GPIO readback may still have changed the latch.
    if (!io.setWlanEnable(io.context, false)) return failed();
    io.pcie.delayUs(io.pcie.context, 150000);
    if (!io.setWlanEnable(io.context, true)) return failed();
    io.pcie.delayUs(io.pcie.context, 50000);
    state.stage = Stage::Endpoint;
    const bool identified = ErhaiPcie::identify(io.pcie, state.pcie);
    state.linkAttempted = state.pcie.stage >= ErhaiPcie::Stage::Reset;
    if (!identified) return failed();
    state.stage = Stage::Ready;
    return true;
}

} // namespace ErhaiWifi
