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

## Reproduction check (2026-11-30 → 12-01)

An image whose **kernel is built from this repository** booted on OPD2413 and reached the desktop with the GPU
engaged and the native brightness slider working (maintainer-confirmed on device). Display, touch, buttons and
backlight are unchanged from the baseline because only the kernel entry was replaced.

```
image    20803584 B   46f277ac55f693de91c08d1995ee9da170334e313711229b6732e186389e7cde
kernel                25605f7da177af5e7b76758786fc46f9f60699031102cb1335f59535ef7076a8
inputs                5e2cf5bf73df71ead8b2ba6e3ccdd21a810992c9f2254c8808e8b9d426653f76
```

What it took: the first attempt used the diagnostic flags `--auto-s9 --s9-readback`. That image reached the lock
screen with working backlight (`BL … AUTH=12 W=1481`) and a passing self-test (`S9 HW result=0x0 fence=11`), but no
GPU at all — `GPU submit=0 fence=11 timeout=0 open=0 mErr=0`, panel stuck at `Metal: waiting for probe log`. A symbol
diff explained it: the baseline kernel carries `native_gpu_addon_install/prepare/same`, the diagnostic build does
not, so the Metal plugin is never installed. The desktop profile adds `--gpu-addon-reader <GpuAddonReader.o>
--gpu-addon-install --early-touch --s9-register-before-launchd`, and `scripts/build-image.py` now defaults to it.

Still open:

- **Byte reproducibility.** Down from "every build differs" to **8 bytes**. Two causes were found and fixed:
  both the probe and the link stage used `tempfile.mkdtemp`, and the random directory name was embedded in the
  objects and in the linked image; `PYTHONHASHSEED` was unset, so generated list ordering could change between
  runs. All object files are now byte-identical across builds. The remaining difference is 8 scattered bytes in
  `source-kernel.macho` (high-entropy values, offsets around 14.4–16.0 MB) — the field is not identified yet, so
  image hashes still differ.
- **Inputs outside the repository.** `GpuAddonReader.o`, the display archive, the base image with its addon and
  trust bundle, and the prepared UniXNU tree. Until they are generated from source, "rebuild from the link" means
  "rebuild the kernel", not "rebuild everything".
- **Counters not captured.** The successful boot was confirmed by using the device, not by photographing the
  diagnostic panel, so `CPY n=1` / `NGP x/x/0` for this exact kernel are not on record.

## What a reviewer should check first

1. Does the display path still produce `NGP x/x/0` with `CPY n=1`? If `CPY` climbs, the CPU is copying frames.
2. Does `DPU END` report `reject=0` and `retired` equal to the target count?
3. Are the three blue icons still blue? A colour regression shows up first on the App Store icon.
