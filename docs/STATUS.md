# Status

Target: OnePlus Pad 2 Pro **OPD2413** (`erhai`, SM8750 / Adreno 830), iPadOS **17.7.11 (21H461)**, booted with
`fastboot boot`. Last reviewed **2026-11-30**.

"Verified" means a line or picture observed on the device — not a build succeeding. Anything without that is
listed as pending even when the code is written.

| Layer | State | Evidence |
| --- | --- | --- |
| Boot chain | ✅ | UEFI + DarwinBoot + ADT; `fastboot boot` returns `OKAY`; no partition written, no slot change |
| Kernel | ✅ | 8 CPUs: `cpus=8 sheng-smp=1 sheng-smp-gic=1 armcpu-self-ipi=1` in the boot config of every image that reached the Home Screen |
| System volume | ✅ | boots from the local UFS volume with no host serving blocks |
| Display output | ✅ | DPU direct scan-out: `DPU END target offer=120 newQ=120 retired=120 reject=0` |
| GPU compositing | ✅ | `GPU BB o=2 s=523 e=0 r=0`, hand-off `NGP 260/260/0`, CPU copy only on the first frame (`CPY n=1`) |
| Colour | ✅ | `SYSMEM + BGRX` (`sheng-tu-debug=sysmem,nocb`, `sheng-dpu-pat=50462721`): App Store / App Library / Dock blue correct (2026-11-29) |
| Touch | ✅ | NT36536 firmware loaded, HID reports dispatched; 243 events with 0 errors in one logged run |
| Buttons | ✅ | power and volume-up via PMIC PON `PWRKEY`/`RESIN`, volume-down via PM8550 GPIO6; reported as HID Report 2 |
| Backlight | 🟡 | native slider changes real brightness (2026-11-30), service registered as `AppleARMBacklight`; diagnostic floor still clamps at 400, full range / Control Centre / sleep-off and wake not tested |
| GPU acceptance | 🟡 | no sustained frame-rate, interaction-time copy or fence-timeout numbers yet; intermittent stuck-at-logo is still unexplained (`retired=4~5`, `HID=0`, `timeout≈submit`) |
| CPU topology / DVFS | ❌ | 8 cores run, but asymmetric (2+6) scheduling, frequency scaling and thermal behaviour are not implemented or measured |
| Wi-Fi | ❌ | PCIe0 probe stopped before DBI: `WIFI S=1 PD=0 CLKOFF=1ff RST=0`. Power-domain votes and QMP/PHY bring-up are the next step |
| Audio, battery gauge, Bluetooth, USB host | ❌ | no device evidence in this repository yet |

## Baseline image

`Mu-erhai-local-ufs-smp8-a830-ngp-dmac-sysmem-bgrx.img`

```
SHA-256 193e085f2ece70c7c0183a4350368ba4837f8870d6225fe796f268c2523e0617
kernel  c69ea0533793a665210a143c3f17ad2d751e8c6715dcad20756e99ec904d9b23
addon   57c3b3a6c485a10747a22cfcc810c002ecf47ec5e4458794211b466fa2365cb5
```

This image is what the list above was measured on, except the backlight and button rows, which were verified on
`…-ngp-blauth.img` (`82a1e48f…`) and `…-ngp-buttons.img` (`ebae3111…`).

## Reproduction check (2026-11-30)

A kernel built **from this repository's `drivers/` sources** (`scripts/build-image.py`, flags
`--auto-s9 --s9-readback`) links and prelinks cleanly, and the resulting kernel carries the current feature set:
`backlight` (47 symbols), `wifi` (25), `button` (4), `native_legacy_dpu_scan_mask`, `native_legacy_b3a8_copy`.

```
kernel.compressed  fee9b8caca660865a0fceef61b4499700c5333be67fb9e0289ffd504de97a878
image              f071c140f7695856ecfcede4ffc839b9ff17aedfbc53094fa97ee01ac10d36d9
```

The image above is `ngp-buttons.img` with only the kernel replaced; it has **not** been booted yet. Two inputs in
that run were not repo-built: the display archive came from the maintainer's workspace, and the baseline device
repo was the maintainer's working tree. See `docs/BUILD.md` for what remains to be made hermetic.

## What a reviewer should check first

1. Does the display path still produce `NGP x/x/0` with `CPY n=1`? If `CPY` climbs, the CPU is copying frames.
2. Does `DPU END` report `reject=0` and `retired` equal to the target count?
3. Are the three blue icons still blue? A colour regression shows up first on the App Store icon.
