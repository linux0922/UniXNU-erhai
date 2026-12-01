// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2413 WCN7860 stage 1: record PCIe0 state left by firmware.
namespace {
constexpr uint64_t wifiGcc = 0x00100000, wifiTlmm = 0x0f100000, wifiDbi = 0x40000000;
constexpr uint64_t wifiTcsrClockRef = 0x0f204008;
constexpr unsigned wifiWlanEnable = 16, wifiPerst = 102, wifiWake = 104;
// GCC halt registers for the controller's eight clocks, PHY PIPE and PHY rate-change clock.
constexpr uint32_t wifiClockBranches[] = {
    0x6b020, 0x6b030, 0x6b040, 0x6b044, 0x6b054, 0x6b01c, 0x1007c, 0x10068, 0x10058, 0x6b064,
};
constexpr uint32_t wifiClockRefOff = 1u << (sizeof wifiClockBranches / sizeof *wifiClockBranches);
constexpr uint32_t wifiPcieGdsc = 0x6b004, wifiPhyGdsc = 0x6c000;
constexpr uint32_t wifiPcieReset = 0x6b000, wifiPhyReset = 0x6c01c;
constexpr uint32_t wifiPowerUpComplete = 1u << 16, wifiClockOff = 1u << 31;

struct WifiSnapshot {
    int stage;
    uint32_t power, clocksOff, reset, pins, rcId, link;
};
WifiSnapshot wifiSnapshot{};

static IOMemoryMap *mapWifiRegisters(uint64_t address, uint64_t bytes) {
    auto *range = IOMemoryDescriptor::withPhysicalAddress(address, bytes, kIODirectionIn);
    if (!range) return nullptr;
    auto *mapping = range->map(kIOMapInhibitCache);
    range->release();
    if (mapping && !mapping->getVirtualAddress()) OSSafeReleaseNULL(mapping);
    return mapping;
}

static uint32_t wifiPinState(unsigned pin) {
    auto *mapping = mapWifiRegisters(wifiTlmm + 0x1000 * pin, 0x1000);
    if (!mapping) return 0xf;
    const auto *regs = reinterpret_cast<const volatile uint32_t *>(mapping->getVirtualAddress());
    const uint32_t state = ((regs[0] >> 9) & 1u) << 2 | (regs[1] & 3u);
    mapping->release();
    return state;
}

static constexpr bool wifiCanReadRoot(uint32_t power, uint32_t clocksOff, uint32_t reset) {
    return power == 3u && !clocksOff && !reset;
}

static void snapshotErhaiWifi() {
    if (wifiSnapshot.stage) return;
    auto *mapping = mapWifiRegisters(wifiGcc, 0x6d000);
    if (!mapping) {
        wifiSnapshot.stage = -1;
        return;
    }
    const auto *gcc = reinterpret_cast<const volatile uint32_t *>(mapping->getVirtualAddress());
    // Both SM8750 domains have POLL_CFG_GDSCR. GDSCR bit 31 does not certify power-up completion.
    wifiSnapshot.power = ((gcc[(wifiPcieGdsc + 4) / 4] & wifiPowerUpComplete) ? 1u : 0u) |
                         ((gcc[(wifiPhyGdsc + 4) / 4] & wifiPowerUpComplete) ? 2u : 0u);
    for (unsigned i = 0; i < sizeof wifiClockBranches / sizeof *wifiClockBranches; ++i)
        if (gcc[wifiClockBranches[i] / 4] & wifiClockOff) wifiSnapshot.clocksOff |= 1u << i;
    wifiSnapshot.reset = (gcc[wifiPcieReset / 4] & 1u) | ((gcc[wifiPhyReset / 4] & 1u) << 1);
    mapping->release();
    if (auto *ref = mapWifiRegisters(wifiTcsrClockRef, sizeof(uint32_t))) {
        const auto *reg = reinterpret_cast<const volatile uint32_t *>(ref->getVirtualAddress());
        const uint32_t value = *reg;
        if (value == UINT32_MAX || !(value & 1u)) wifiSnapshot.clocksOff |= wifiClockRefOff;
        ref->release();
    } else {
        wifiSnapshot.clocksOff |= wifiClockRefOff;
    }
    wifiSnapshot.pins = wifiPinState(wifiWlanEnable) << 8 | wifiPinState(wifiPerst) << 4 | wifiPinState(wifiWake);
    wifiSnapshot.stage = 1;
    if (!wifiCanReadRoot(wifiSnapshot.power, wifiSnapshot.clocksOff, wifiSnapshot.reset)) return;

    auto *dbi = mapWifiRegisters(wifiDbi, 0x1000);
    if (!dbi) {
        wifiSnapshot.stage = -2;
        return;
    }
    const auto *root = reinterpret_cast<const volatile uint32_t *>(dbi->getVirtualAddress());
    wifiSnapshot.rcId = root[0];
    const uint32_t vendor = wifiSnapshot.rcId & 0xffffu;
    if (vendor != 0 && vendor != 0xffffu) {
        wifiSnapshot.link = root[0x72c / 4]; // DesignWare Port Logic DEBUG1
        wifiSnapshot.stage = 2;
    } else {
        wifiSnapshot.stage = -3;
    }
    dbi->release();
}
}
