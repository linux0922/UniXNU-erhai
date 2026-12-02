# Status

Target: OnePlus Pad 2 Pro **OPD2413** (`erhai`, SM8750 / Adreno 830), iPadOS **17.7.11 (21H461)**, booted with
`fastboot boot`. Last reviewed **2026-12-02**.

"Verified" means a line or picture observed on the device — not a build succeeding. Anything without that is listed as
pending even when the code is written. Section order is current state first, history after.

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
| Backlight | ✅ | boots **lit** on the current baseline and the slider changes real brightness (2026-12-01); the 400 floor was removed; lock-screen off and wake recovery still untested |
| GPU acceptance | 🟡 | no sustained frame-rate, interaction-time copy or fence-timeout numbers yet; intermittent stuck-at-logo is still unexplained (`retired=4~5`, `HID=0`, `timeout≈submit`) |
| CPU topology / DVFS | ❌ | 8 cores run, but asymmetric (2+6) scheduling, frequency scaling and thermal behaviour are not implemented or measured |
| Wi-Fi | ❌ | nine rails sample over SPMI (`SPMI=1ff/1f9`), `smpd4`/`smpf5` are still disabled, PCIe0 reports `PD=0`. SN4 readback works — `SN4=2/0/20004001 TCS=0/9/1/10101` (error 0, TCS Done) — after fixing the RPMh poll that waited for an IRQ flag past command completion. The rail-vote candidate (`erhai-wifi-rails=1`) is built but not booted |
| Audio, battery gauge, Bluetooth, USB host | ❌ | no device evidence in this repository yet |

## Which image these rows describe

The table was measured on `Mu-erhai-local-ufs-smp8-a830-ngp-dmac-sysmem-bgrx.img`
(`193e085f2ece70c7c0183a4350368ba4837f8870d6225fe796f268c2523e0617`, kernel `c69ea053…`, addon
`57c3b3a6c485a10747a22cfcc810c002ecf47ec5e4458794211b466fa2365cb5`).

The **current bootable baseline** is `Mu-erhai-local-ufs-smp8-a830-ngp-wifi-spmi-blguard.img`
(`f2bbaa730410e3e8d75cec5558658de7e7d58ab9bb4157204b0eac42a7afe0cf`): it adds the Wi-Fi/SPMI work and boots **lit**
without help. Two findings from getting there:

- a dark panel is not a hang — `wifi-startlight` reached the system with the screen black until brightness was raised
  by hand;
- with `sheng-fb-gpu=1` a frame can be held by the presenter when the client never replies, and the timer that expires
  waiting for the next frame does not cancel the frame already handed over.

## Build from this repository

| Stage | State | Command |
| --- | --- | --- |
| Pinned third-party trees | ✅ | `tools/build inputs` — codeload at the revisions in `baseline/PIN`, avoids the blocked `github.com` |
| A830 archive | ✅ | `tools/build a830` — 49 members compiled here, 4 from `baseline/prebuilt/` |
| Kernel + packaging | ✅ | `tools/build image` — driver objects, relink, prelink, kernel swap, hashes |
| Container assembly | ✅ | `tools/build container --donor base.img --kernel work/build/kernel.compressed` |
| Offline verdict | ✅ | `tools/verify-build IMG --against <baseline.img>` |
| Display archive | ⚠️ input | needs a kernelcache from an IPSW for the ABI audit |
| Base container parts | ⚠️ input | prefix needs an EDK2 build; addon is signed on macOS; trust cache needs the owner key |
| `GpuAddonReader.o`, prepared tree | ⚠️ input | one prebuilt object and a prepared UniXNU checkout |

**Proven:** an image whose kernel and A830 archive both come from this repository builds, and the packaging is
byte-checked. **Not proven:** that the current image boots — the last hardware run was image `46f277ac…`
(kernel `25605f7d…`), which reached the desktop with the GPU engaged and the brightness slider working.

The first attempt at that run failed in an instructive way: it used the diagnostic flags `--auto-s9 --s9-readback`,
reached the lock screen with working backlight (`BL … AUTH=12 W=1481`) and a passing self-test
(`S9 HW result=0x0 fence=11`), but had no GPU at all (`GPU submit=0 fence=11 timeout=0 open=0 mErr=0`, panel at
`Metal: waiting for probe log`). The baseline kernel carries `native_gpu_addon_install/prepare/same` and that build
did not, so the Metal plugin was never installed. The desktop profile is `--auto-s9 --s9-readback --gpu-addon-install
--early-touch --erhai-buttons --s9-register-before-launchd` plus `--gpu-addon-reader`, and `scripts/build-image.py`
now defaults to it.

### The four members that are not compiled here

`baseline/prebuilt/` holds `NativeAdrenoMemory.o`, `ErhaiGpuInputsProbe.o`, `ErhaiGpuFirmware.o` and
`NativeAdrenoAccelerator.late.o`, each with a SHA-256 and a note on what would make it removable. The reason is not
effort: `NativeAdrenoMemory::importSurface(IOMemoryDescriptor*, unsigned long, unsigned int)` is called by
`Adreno830Start.cpp` and defined by no source on this machine — not in `drivers/`, not in the board tree, not in the
UniXNU checkout, not in the older driver snapshot, not in git history. `NativeAdrenoMemory.cpp` here is dated
2026-11-05 and predates the call, so the prebuilt member came from a newer source that was never written to disk here.

Reimplementing a memory-mapping method from disassembly, with no device available to test it, would be guesswork; it has
not been attempted. If that file is ever recovered, delete the corresponding member from `baseline/prebuilt/` and the
build goes back to compiling it.

Two symbol groups (`ArmSmmu4KBuild*`, `NativeAdrenoSha256::hash`) are renamed inside the archive because
`libErhaiUsbArmCpu.a` and the standalone `NativeAdrenoSha256.o` supply them as well; without that, the link reports
duplicates.

## Open problems

- **Not booted since `46f277ac…`.** Every image after that is "builds and passes structural checks", nothing more.
  `tools/verify-build` says so in its own output.
- **The display archive is a binary input.** Mixing a new kernel with an older `libErhaiPresentDisplay.late.a` produces
  images that boot but show nothing new, or boot dark. Building it needs the original kernelcache, which only comes
  from an IPSW.
- **Byte reproducibility is explained but not achieved.** Two builds from identical inputs differ in 12 bytes, all in
  `__LINKEDIT`: relocation entries whose symbol index moved by 28 while code, data and all 52,232 symbols stayed
  identical. Compare with `tools/compare-kernel`, not with `sha256sum`.
- **One successful boot was never photographed.** `CPY n=1` / `NGP x/x/0` for kernel `25605f7d…` are not on record;
  that boot was confirmed by using the device.
- **Wi-Fi has no working power path.** Nine rails readable, two enable bits zero, no PMIC/NoC writes, link training
  never started.
- **Two behaviours are only testable on hardware.** The 20 s boot-protection window in the backlight guard, and the
  frame-held-by-presenter case above, cannot be exercised by any check in this repository.

## What a reviewer should check first

1. Does the display path still produce `NGP x/x/0` with `CPY n=1`? If `CPY` climbs, the CPU is copying frames.
2. Does `DPU END` report `reject=0` and `retired` equal to the target count?
3. Are the three blue icons still blue? A colour regression shows up first on the App Store icon.

Then, for anything built from this repository, run `tools/verify-build <image> --against <the
wifi-spmi-blguard image>` before copying it to the device: a dropped boot argument, a changed part or missing
symbols are cheap to catch there and expensive to diagnose from a black screen.
