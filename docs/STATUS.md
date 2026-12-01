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
| Backlight | ✅ | boots **lit** on the current baseline and the slider changes real brightness (2026-12-01, `wifi-spmi-blguard`); the 400 floor was removed; lock-screen off and wake recovery still untested |
| GPU acceptance | 🟡 | no sustained frame-rate, interaction-time copy or fence-timeout numbers yet; intermittent stuck-at-logo is still unexplained (`retired=4~5`, `HID=0`, `timeout≈submit`) |
| CPU topology / DVFS | ❌ | 8 cores run, but asymmetric (2+6) scheduling, frequency scaling and thermal behaviour are not implemented or measured |
| Wi-Fi | ❌ | nine rails sample over SPMI (`SPMI=1ff/1f9`), `smpd4`/`smpf5` are still disabled, PCIe0 reports `PD=0`. SN4 readback now works — `SN4=2/0/20004001 TCS=0/9/1/10101` (error 0, TCS Done) — after fixing the RPMh poll that waited for an IRQ flag past command completion. A candidate adding minimal votes for the two missing rails is built (`erhai-wifi-rails=1`) but not yet documented or booted |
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

## 2026-12-01 overnight

Current bootable baseline is `…-ngp-wifi-spmi-blguard.img`
(`f2bbaa730410e3e8d75cec5558658de7e7d58ab9bb4157204b0eac42a7afe0cf`): booted with `fastboot boot`, screen lit on
its own, brightness adjustable, GPU hand-off enabled. It keeps the display initialisation of `wifi-spmi` and only
adds one rule — after the 20 s boot protection window, a zero-brightness request is skipped instead of written.

Why that rule exists: adding the Wi-Fi/backlight work broke the boot in a way that looked like a logo hang. Four
iterations chased it — `startlight` (wrote 1433 and a cold lamp sequence), `blrestore` (removed the deadline and
tied brightness to display power), `blhandoff` (restored the previous start path), `cpuscanout` (`sheng-fb-gpu=0`
control). Two findings worth keeping:

- the panel could be **dark rather than hung**: `wifi-startlight` reached the system with the screen black until
  the user raised brightness by hand;
- with `sheng-fb-gpu=1` a frame can be held by the presenter when the client never replies, and the timer that expires
  waiting for the next frame does not cancel the frame already handed over.

Wi-Fi state, unchanged in principle: nine rails readable over SPMI, `smpd4`/`smpf5` disabled, VRM readback
timeout, SN4 vote ownership unresolved, no PMIC/NoC writes, link training never started.

### Rebuild with the 12-01 sources: blocked at link

A build from the synced sources stops at the final link with two undefined symbols:

```
_erhai_button_stats      referenced by libErhaiPresentDisplay.late.a(NativeLegacyDisplay.late.o)
_erhai_spmi_wifi_rails   referenced by libErhaiS9Metal639.a(Adreno830Start.o)
```

Both are defined in `scripts/dev/ErhaiButtons.inc`, which is compiled into the USB/mux object, not into the display
archive or the A830 archive. This lane reuses the base image's prebuilt mux object, and that object predates the
12-01 button/SPMI work — so the repository can currently rebuild the 11-30 feature set, not the 12-01 one. Adding
`build-usb-kernel-objects.py` (in `baseline/scripts/`) to the pipeline is the next step; nothing here needs a device.

### Later on 12-01

- SN4 readback is no longer a timeout. The poll waited for the slot IRQ flag even after the command had completed and
  the TCS was idle, so a finished read was reported as `-110` and the slot was never released. `Sm8750Rpmh.c` now
  accepts idle + issued/completed, reads the response, clears the slot and restores the IRQ bit. On hardware:
  `SN4=2/0/20004001 TCS=0/9/1/10101`, i.e. response read, TCS Done, no error.
- `0x20004001` decodes as valid/X/Y set, commit clear. That is command shape, **not** proof of who owns the vote —
  it must not be written back as a restore value.
- The newest image (`…-ngp-wifi-rails.img`, built 15:32, `erhai-wifi-rails=1`) adds the minimal power vote for the two
  disabled rails. It is newer than this handoff's last entry and has not been booted or recorded yet, so treat it as
  in flight rather than a result.

## What a reviewer should check first

1. Does the display path still produce `NGP x/x/0` with `CPY n=1`? If `CPY` climbs, the CPU is copying frames.
2. Does `DPU END` report `reject=0` and `retired` equal to the target count?
3. Are the three blue icons still blue? A colour regression shows up first on the App Store icon.
