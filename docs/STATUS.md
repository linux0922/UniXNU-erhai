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

**First boot test — partial.** An image built from this repository (kernel only) booted on OPD2413 and reached the
lock screen. Backlight works: `BL IN=13 DEN=0 OUT=13 REG=0 AUTH=12 CUT=0 RQ=13 W=1481 P=55 backb K=d OTHER=30/0`,
with `W=1481` above the old 400 floor. The S9 self-test passed (`S9 HW result=0x0 fence=11 bytes=4096 step=8 guard=1`).
**The GPU did not engage**: `GPU submit=0 fence=11 timeout=0 open=0 mErr=0`, and the panel sat at
`Metal: waiting for probe log`.

Cause: that image was built with the diagnostic flags `--auto-s9 --s9-readback`. Comparing kernels shows the
baseline carries `native_gpu_addon_install/prepare/same` and the build did not — the addon-install path is what puts
`NativeAdrenoMetal` in front of `backboardd`, so without it there is no Metal device at all. Display, touch and
backlight are independent of that path, which is why they worked.

The desktop profile is `--auto-s9 --s9-readback --gpu-addon-reader <GpuAddonReader.o> --gpu-addon-install
--early-touch --s9-register-before-launchd`, and `scripts/build-image.py` now defaults to it. Rebuilt image not yet
booted:

```
image    20803584 B   46f277ac55f693de91c08d1995ee9da170334e313711229b6732e186389e7cde
kernel                25605f7da177af5e7b76758786fc46f9f60699031102cb1335f59535ef7076a8
inputs                5e2cf5bf73df71ead8b2ba6e3ccdd21a810992c9f2254c8808e8b9d426653f76
```

`GpuAddonReader.o` is a prebuilt object outside the repository (`/root/erhai-addon-reader-0rij4eit/`), one of the
inputs still to be brought in. The build is still not byte-reproducible: five runs gave five kernels.

## What a reviewer should check first

1. Does the display path still produce `NGP x/x/0` with `CPY n=1`? If `CPY` climbs, the CPU is copying frames.
2. Does `DPU END` report `reject=0` and `retired` equal to the target count?
3. Are the three blue icons still blue? A colour regression shows up first on the App Store icon.
