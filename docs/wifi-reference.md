# The Wi-Fi endpoint as a working driver leaves it

Measured on 2026-12-09 from the tablet's own Android side (OPD2413, `OPD2413_16.0.10.600(CN01)`,
kernel 6.6.118), with Wi-Fi associated and the endpoint awake. This is the state a port has to
reproduce — same silicon, same board, same firmware — so it replaces inference from other machines.

Raw capture: `F:/erhai-sync/dump/wifidump` (idle) and `F:/erhai-sync/dump/wifilive` (awake).

## Endpoint

| | value |
| --- | --- |
| BDF | `0000:01:00.0`, `17cb:110e`, class `028000` |
| driver | `cnss_pci` |
| link | **5.0 GT/s, width 1** (Gen2 x1) |
| BAR0 | `0x40400000`, 2 MiB, 64-bit memory |
| BAR2 | `0x40300000`, 32 KiB, 64-bit memory |
| IOMMU | group 14, supplier `platform:15000000.apps-smmu` |
| command | `0x0406` — memory + bus master + INTx |
| power | `D0`, enabled |

Two BARs, not one: the port maps only BAR0. Whatever sits in the 32 KiB BAR2 has never been
looked at, and it is the first place to check if an MHI register reads as zero.

## MSI — it is not a GIC SPI

The handoff expected MSI on GIC SPIs 141–148. It is not: every vector is delivered through the
**GICv3 ITS**, and `/proc/interrupts` names them `ITS-MSI`.

| | value |
| --- | --- |
| capability | offset `0x50`, next `0x70` |
| message control | `0x035b` — enabled, 32 vectors granted, 32 capable |
| addressing | **32-bit**, message address `0x18000040` |
| message data | `0x0000` |
| per-vector masking | capable, **mask register `0x00000000`** (none masked) |
| pending | `0x00441108` |
| MSI-X | present at `0xb0`, table 32 entries, **disabled** |

`0x18000040` is the ITS `GITS_TRANSLATER` (ITS base `0x18000000` + `0x40`), which means delivery
needs an ITS device entry for this endpoint's stream and an event table — not an SPI.

Vector assignment, read off the interrupt names (Linux IRQ → ITS hardware id → owner):

| vectors | owner |
| --- | --- |
| 1–2 | `mhi` |
| 3–10 | `pci0_wlan_ce_1` … `ce_8` — the eight copy engines |
| 12 | `wlan_wake_irq` |
| 13–28 | `pci0_wlan_grp_dp_0` … `dp_15` — data-path groups |

**So: do not implement MSI for the first milestone.** Without ITS the message has nowhere to land,
and the whole of MHI bring-up can be driven by polling `BHI`/`BHIE` and the channel rings, which is
what the Piano port does anyway. MSI stays off until the device is out of PBL.

## MHI is in mission mode here

`/sys/bus/mhi/devices/mhi_110e_00.01.00` exists with channels `ADSP_0..3`, `IPCR`, `LOOPBACK`, so on
this side the firmware is loaded and running. The port's `EE=0` (PBL) is the state *before* any of
that, and the only way forward is the BHI image transfer.

## What this changes in the plan

1. MSI: defer. Poll BHI/BHIE. The SPI 141–148 route was a wrong target.
2. BAR: check BAR2 (32 KiB) before concluding an MHI register is missing.
3. SMMU: the endpoint is on `apps-smmu@0x15000000`, group 14, alone. The stream entry the port
   needs is in that SMMU, not in the GPU's.
4. Link: Gen2 x1 at 5 GT/s. A port that trains for wider/faster will fail where this one works.
