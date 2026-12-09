/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "ErhaiWifi.h"
#include <cassert>
#include <cstring>
#include <map>

extern "C" { volatile uint32_t sm8750_gcc_vote_owner = 0; }
static unsigned disabledRail = ErhaiWifiPower::SupplyCount;
static uint32_t bcmUnit = 100000;
extern "C" int Sm8750CmdDbVrm(const Sm8750CmdDb *, const char *name, uint32_t *addr) {
    for (unsigned i = 0; i < ErhaiWifiPower::SupplyCount; ++i) {
        if (!std::strcmp(name, ErhaiWifiPower::rails[i].resource)) {
            *addr = 0x40100 + i * 16;
            return Sm8750RpmhOk;
        }
    }
    return Sm8750RpmhNotFound;
}
extern "C" int Sm8750CmdDbBcm(const Sm8750CmdDb *, const char *name, uint32_t *addr, uint32_t *unit,
                              uint16_t *width, uint8_t *vcd) {
    assert(!std::strcmp(name, "SN4"));
    *addr = 0x50020; *unit = bcmUnit; *width = 8; *vcd = 0;
    return Sm8750RpmhOk;
}
extern "C" uint32_t Sm8750BcmCommand(int commit, int valid, uint32_t x, uint32_t y) {
    assert(commit == 1 && valid == 1 && x == 0 && y <= 0x3fff);
    return 0x60000000 | y;
}
extern "C" int Sm8750RpmhReadVrm(const Sm8750RpmhIo *, uint32_t addr, uint32_t *data, Sm8750RpmhResult *) {
    unsigned index = (addr - 0x40100) / 16;
    assert(index < ErhaiWifiPower::SupplyCount);
    *data = (addr & 4) ? unsigned(index != disabledRail) : ErhaiWifiPower::rails[index].minimumMv;
    return Sm8750RpmhOk;
}

struct Machine {
    static Sm8750CmdDb db;
    static Sm8750RpmhIo rpmh;
    std::map<uint32_t, uint32_t> gcc{{0, 1u << 31}, {0x5214c, 5}};
    std::map<uint32_t, uint32_t> qmp, pcie[4];
    uint32_t ref{};
    bool perst = false, wlan = false, noc = false, linkFault = false, releaseFault = false;
    unsigned pinWrites = 0, configReads = 0;

    Machine() {
        pcie[1][0] = 0x010017cb;
        pcie[1][0x34] = 0x40;
        pcie[1][0x40] = 0x10;
    }
    ErhaiWifi::Io io() {
        using Gw = ErhaiPcieGcc::Window;
        using Pw = ErhaiPcie::Window;
        const auto delay = [](void *, unsigned) {};
        const auto perst = [](void *p, bool value) {
            auto &m = *static_cast<Machine *>(p);
            if (!value) assert(m.wlan && m.noc && m.gcc[0x6b080] == 0);
            ++m.pinWrites;
            m.perst = value;
            return true;
        };
        const auto access = [](void *p) {
            auto &m = *static_cast<Machine *>(p);
            return m.noc && (m.gcc[0x5214c] & 5) == 0;
        };
        return {this, &db, &rpmh,
            {this,
                [](void *p, Gw w, uint32_t off) {
                    auto &m = *static_cast<Machine *>(p);
                    assert(m.noc);
                    if (w == Gw::Tcsr) return m.ref;
                    if (off == 0x6b008 || off == 0x6c004)
                        return (m.gcc[0x5214c] & (off == 0x6b008 ? 1 : 4)) ? 0u : 1u << 16;
                    return m.gcc[off];
                },
                [](void *p, Gw w, uint32_t off, uint32_t data) {
                    auto &m = *static_cast<Machine *>(p);
                    assert(m.noc && m.perst);
                    if (w == Gw::Tcsr) m.ref = data;
                    else m.gcc[off] = off == 0x6b068 || off == 0x6b084 ? data & ~1u : data;
                }, delay},
            {this, access,
                [](void *p, Pw w, uint32_t off) {
                    auto &m = *static_cast<Machine *>(p);
                    const bool linked = !m.perst && !m.linkFault && m.pcie[0][0x1b0];
                    if (w == Pw::Dbi && off == 0x728) return linked ? 0x11u : 0;
                    if (w == Pw::Dbi && off == 0x72c) return linked ? 0x10u : 0;
                    if (w == Pw::Config) {
                        assert(linked && m.wlan && (m.pcie[2][4] >> 31));
                        if (off == 0) { ++m.configReads; return 0x110e17cbu; }
                        return 0u;
                    }
                    return m.pcie[unsigned(w)][off];
                },
                [](void *p, Pw w, uint32_t off, uint32_t data) {
                    assert(w != Pw::Config);
                    static_cast<Machine *>(p)->pcie[unsigned(w)][off] = data;
                }, perst, delay},
            {this, access,
                [](void *p, uint32_t off) { return static_cast<Machine *>(p)->qmp[off]; },
                [](void *p, uint32_t off, uint32_t data) {
                    auto &m = *static_cast<Machine *>(p);
                    assert(m.perst);
                    m.qmp[off] = data;
                }, nullptr, delay},
            [](void *p, bool enable) {
                auto &m = *static_cast<Machine *>(p);
                assert(m.perst && m.noc);
                m.wlan = enable;
                ++m.pinWrites;
                return true;
            },
            [](void *, bool) { return true; },
            [](void *p, const Sm8750RpmhRequest &vote) {
                auto &m = *static_cast<Machine *>(p);
                assert(m.perst && !m.noc);
                assert(vote.count == 1 && vote.wait_mask == 1 && vote.cmd[0].addr == 0x50020);
                assert(vote.cmd[0].data == 0x60002710);
                m.noc = true;
                return true;
            },
            [](void *p) {
                auto &m = *static_cast<Machine *>(p);
                assert(m.perst && !m.wlan && m.gcc[0x5214c] == 5);
                if (m.releaseFault) return false;
                m.noc = false;
                return true;
            }, nullptr};
    }
};
Sm8750CmdDb Machine::db{};
Sm8750RpmhIo Machine::rpmh{};

int main() {
    ErhaiWifi::State state{};
    Machine badRail;
    disabledRail = ErhaiWifiPower::Ldof1;
    assert(!ErhaiWifi::start(badRail.io(), state) && state.railError == (1u << disabledRail));
    assert(badRail.pinWrites == 0 && !badRail.noc);
    assert(ErhaiWifi::stop(badRail.io(), state));
    disabledRail = ErhaiWifiPower::SupplyCount;

    bcmUnit = 0;
    assert(!ErhaiWifi::start(badRail.io(), state) && badRail.pinWrites == 0);
    assert(ErhaiWifi::stop(badRail.io(), state));
    bcmUnit = 100000;

    Machine ok;
    assert(ErhaiWifi::start(ok.io(), state) && state.stage == ErhaiWifi::Stage::Ready);
    assert(ok.configReads == 1 && ok.noc && ok.wlan);
    ok.releaseFault = true;
    assert(!ErhaiWifi::stop(ok.io(), state) && state.cleanupFailed && ok.noc && !ok.wlan);
    ok.releaseFault = false;
    assert(ErhaiWifi::stop(ok.io(), state) && state.stage == ErhaiWifi::Stage::Idle);
    assert(ok.perst && !ok.noc);

    Machine observer;
    auto observerIo = observer.io();
    observerIo.readRail = [](void *, unsigned index, uint32_t *mv, bool *enabled) {
        *mv = ErhaiWifiPower::rails[index].minimumMv;
        *enabled = true;
        return true;
    };
    disabledRail = ErhaiWifiPower::Ldof1;
    assert(ErhaiWifi::start(observerIo, state) && state.railMask == 0x1ff);
    assert(ErhaiWifi::stop(observerIo, state));
    disabledRail = ErhaiWifiPower::SupplyCount;

    Machine failed;
    failed.linkFault = true;
    assert(!ErhaiWifi::start(failed.io(), state) && state.stage == ErhaiWifi::Stage::Endpoint);
    assert(failed.perst && !failed.wlan && !failed.noc && !failed.configReads && !state.cleanupFailed);
}
