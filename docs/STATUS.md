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

Verified from a **fresh download of `main`**, with only `scripts/fetch-inputs.py` and four environment paths:

```bash
curl -L https://codeload.github.com/linux0922/UniXNU-erhai/tar.gz/refs/heads/main | tar xz --strip-components=1
python3 scripts/fetch-inputs.py --work inputs
python3 scripts/build-image.py --base <ngp-buttons.img> --out out/repro.img \
    --tree <prepared UniXNU tree> --a830-home <A830 archives> \
    --baseline inputs/baseline --reference inputs/reference \
    --display-archive <libErhaiPresentDisplay.late.a>
```

The run links 51 GPU objects, prelinks, and packages an image whose kernel carries `backlight` (47 symbols),
`button` (4), `native_legacy_dpu_scan_mask` and `native_legacy_b3a8_copy`.

The Wi-Fi code is linked but **inert** in this image: `erhai_wifi_vrm_*` only runs when `erhai-wifi-vrm-read=1`,
and the display-side probe only when `erhai-wifi-probe=1`; the base image sets neither. A Wi-Fi-enabled profile
has not reached the desktop on hardware, so it is outside the acceptance scope here:

```
image    20795392 B   e759af230bc7d13e50f5a4af8387c7e31346934f6cfa3cae1c39d7c754c488be
kernel                87048dc44923b0253f00352f8459057378be4b257e735d6f174c8a9b9de92eef
inputs                081f0e9d5b654fd71c9cb6348106bbe5215609fe97c012279586592e661f2189
```

**The build is not byte-reproducible.** Four runs from the same sources gave four different kernels
(`fee9b8ca…`, `3d39f32f…`, `6a4c4785…`, `87048dc4…`), including two runs in the *same* build directory. Known
contributors and what is already done about them:

- 71 absolute build paths are still embedded in the kernel (`…/drivers/Adreno830/…`, `…/work/build/…`).
  `scripts/dev/build-erhai-smp8-s9.sh` now exports `ERHAI_REPRO_FLAGS` (`-ffile-prefix-map=…`) and both compile
  paths apply it, but some objects are still compiled outside that path.
- Same-directory rebuilds differ, so there is at least one more source (timestamp or ordering) that is **not**
  identified.

Until that is fixed, compare builds by the `inputs` digest (sources + base + display archive + flags), not by the
image hash. The image above has **not been booted**.

Still outside the repository: the display archive, the base image with its GPU addon and trust bundle, the
prebuilt `libErhaiS9Metal639.a`, and the prepared UniXNU tree.

## What a reviewer should check first

1. Does the display path still produce `NGP x/x/0` with `CPY n=1`? If `CPY` climbs, the CPU is copying frames.
2. Does `DPU END` report `reject=0` and `retired` equal to the target count?
3. Are the three blue icons still blue? A colour regression shows up first on the App Store icon.
