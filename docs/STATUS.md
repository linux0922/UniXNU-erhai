# Status

Target: OnePlus Pad 2 Pro **OPD2413** (`erhai`, SM8750 / Adreno 830), iPadOS **17.7.11 (21H461)**, booted with
`fastboot boot`. Last reviewed **2026-12-05**.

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
| Wi-Fi | 🟡 | WCN7860 enumerates and BAR0 reads back on `wifi-uiwait`. MHI READY remains clear and Wi-Fi connectivity is pending. |
| Audio, battery gauge, Bluetooth, USB host | ❌ | no device evidence in this repository yet |

## Which image these rows describe

The table was measured on `Mu-erhai-local-ufs-smp8-a830-ngp-dmac-sysmem-bgrx.img`
(`193e085f2ece70c7c0183a4350368ba4837f8870d6225fe796f268c2523e0617`, kernel `c69ea053…`, addon
`57c3b3a6c485a10747a22cfcc810c002ecf47ec5e4458794211b466fa2365cb5`).

On 2026-12-03, `wifi-uiwait` reached Settings → General with the backlight visible. The same boot
showed `CS=1/9/110e17cb B=40400004/100000/1/200000` and
`MHI MMIO=1 LEN=00000100 STATUS=00000000`. The `wifi-bhi` candidate adds read-only
`VER/BHI/BHIE/EE` after 16 retired frames with bus mastering disabled. Host tests and image readback
passed for the local candidate. The original `wifi-bhi` reference image still awaits its own
device test. See the [reproduction profiles](REPRODUCE.md) for full reference hashes.

The repository sync passed the PCIe, Wi-Fi and MMIO host tests. All three assembly profiles were
unpacked and compared with their original images using the maintainer's local parts. The updated
display archive compiled under WSL. The display build now supports `--standard-permissions` to
omit the experimental backlight grant. With that option for both display and kernel, the prepared
local recipe linked and prelinked the BHI diagnostic sources with the standard sandbox checks.
The resulting kernel payload SHA-256 is
`dfc424596b637aa72262ae8d5dc75b6eb586c2aae90019c92110134a489ed541`.
The standard-permission image, SHA-256
`91282a90c85469d5eef65152989beab9ef66822c85d968d5dfdc4e4fdb93b4a8`,
passed structural checks against the local BHI candidate. Only the kernel payload changed.
On 2026-12-05 OPD2413 Fastboot reported `OKAY` for sending and temporarily booting that
standard-permission image. The maintainer's photo shows a stall before the first presented frame.

```text
ROOT early touch HID start
PRESENT state=0 frames=0 direct=0
PID 1: loader entered
PID 1: first SVC ESR=0000000056000080 PC=0000000100ccf78c
PID 1 syscall 0x00000000000000c5
PID 1: first page fault ESR=0000000092000007 PC=0000000100cc5a30
PID 1 FAR 0x0000000100bf2000
```

The static loader banner still reads `expanding verified kernel`, while the live XNU trace shows
PID 1 setup and userspace traps. The trap logger records only the first event in each category,
so the first page fault does not identify the stall. No `MHI MMIO` row was observed. The
frame-gated BHI readback requires 16 retired frames, so this boot produced no BHI evidence.
A clean source build that reaches the desktop remains open.

The Windows `desktop` reassembly was temporarily booted on OPD2413 on 2026-12-05
(`90789c3bb8e5934a1708a45e76af983b3499113c0b6ff7ef9673743094a80f67`).
Fastboot reported `OKAY` for sending and booting. The maintainer confirmed the desktop,
swipe gestures and brightness adjustment. GPU handoff counters and colour were not recorded on this run.
The compressed kernel matched the desktop reference (`25605f7d…`).

The new-user desktop assembly was verified from a clean checkout snapshot using a parts directory
without ADT, DTB or loader configuration. The command generated those three inputs and verified the
pinned kernel, addon, firmware prefix, loader configuration and splash DTB. The fixture used a synthetic
device ID and root UUID for the offline test. A separate-device boot has yet to be tested.

The earlier backlight baseline is `Mu-erhai-local-ufs-smp8-a830-ngp-wifi-spmi-blguard.img`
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
| A830 archive | ✅ | `tools/build a830` — 53 members: 49 compiled, 1 generated, 3 from `baseline/prebuilt/` |
| Kernel + packaging | ✅ | `tools/build image` — driver objects, relink, prelink, kernel swap, hashes |
| Display archive | ✅ | `tools/build display --darwinboot <dir>` — 4 members, three compiled here, bindings assembled from the tree's audit output |
| Container assembly | ✅ | `tools/build container --skeleton … --fd … --dtb …`, or `--donor base.img --kernel work/build/kernel.compressed` |
| Offline verdict | ✅ | `tools/verify-build IMG --against <baseline.img>` |
| DTB | ✅ | `tools/build dtb --setup-boot <img>` — plain `9201ea6c…` for the firmware, `3e9a29d8…` with the splash reservation for the image |
| Guest ADT | ✅ | `tools/build adt --root-uuid … --unique-chip-id …` — same structure as the shipped ADT (8 MPIDRs, 3 GiB window, sRGB, `GpuAddon` region); only the per-unit chip id and the random seed differ |
| Loader config | ✅ | `tools/build toml` — `unixnu.toml` from `board.toml`; the 42 arguments compare equal to the shipped image's, one by one |
| UEFI prefix | ✅ | `tools/build uefi` — 2,785,280-byte volume with `_FVH` at 40, built on Linux |
| Container structure | ✅ | `baseline/container/fat16-140m.bin.gz` — the 140 MiB FAT16 volume with every name kept and every file empty; `--skeleton` assembles without a donor image |
| GPU addon + trust cache | ⚠️ input | the addon builds on macOS (`scripts/build-erhai-s9-userspace.py`, or the `macos-15` workflow artifact); the trust cache needs the owner's key |
| `GpuAddonReader.o` | ✅ | `scripts/dev/build-addon-reader.py --tree <prepared tree>` — compiled from `drivers/Adreno830/GpuAddonReader.cpp`; `tools/build image` does it when `--reader` is absent |
| Prepared UniXNU tree | ⚠️ input | `tools/build tree` — `./unixnu --prepare`, needs network the first time |

### The sources as they stand build a kernel that does not start

Booted on 2026-12-05, three images, same device, same fastboot:

| image | kernel | ABL | result |
| --- | --- | --- | --- |
| `erhai-repro-gpu.img` (`46f277ac`) | `25605f7d`, 12-01 | accepted | **desktop, colour/brightness/swipe correct** |
| `erhai-hdr.img` (today, 42 args) | `fbd3afbd` | accepted | stops at `RAM RECOVERY 2 - expanding verified kernel`, `PRESENT frames=0` |
| `erhai-nowifi.img` (today, 39 args) | `fbd3afbd` | accepted | same stop |

Dropping the three `erhai-wifi-*` arguments made no difference to the stop, so the arguments are not the
cause. Comparing the two kernels' symbols: today's has 52,233 defined against 52,136, and 97 of the extra
ones belong to five Wi-Fi/PCIe members — `ErhaiWifi`, `ErhaiWifiMmio`, `ErhaiPcie`, `ErhaiPcieGcc`,
`ErhaiQmpV7` — plus `Sm8750RpmhReadBcm` and `adreno830_wifi_readback_ready`. Three symbols went the other
way, all of them the old backlight-trace drawing.

Those members cannot be left out of the archive: `Adreno830Start.cpp` calls `ErhaiWifiMmio::bind`,
`bindMappedBus` and `ErhaiWifi::start` from `readErhaiWifiVrm`, so removing them is an undefined-symbol
link failure, which is exactly what happened when this was tried. The Wi-Fi work is therefore on the boot
path whether or not its boot arguments are passed, and a kernel built from these sources stops there.

What would fix it is a compile-time switch that leaves the whole `readErhaiWifiVrm` block, its static
tables and its calls out of the kernel until that work is finished. That is a change to the driver, not to
the packaging, and it needs the device to validate.

### How far a clean environment gets, and where it stops

On 2026-12-03 a fresh `$HOME` was given nothing but this repository, a prepared tree and the three parts a
base image supplies. It reached:

| step | result |
| --- | --- |
| `tools/build inputs` | baseline, reference and the pinned `ArmSmmu4K@e923329` |
| `tools/build a830` | 53 members, 4,574,792 B — from `baseline/a830` rather than a maintainer directory |
| `tools/build display` | 4 members, 1,044,024 B |
| `tools/build adt` / `toml` | 13,528 B / 1,289 B, 42 arguments |
| driver objects | 56 compiled into `work/a830/home/driver/obj` |

and then stopped in `link-erhai-local-gpu.py`:

```
FileNotFoundError: …/link-command.json
```

That file and the 1,006-entry `link.filelist` beside it are a record of **one** original kernel link: the
exact argument list and object list the accepted kernel was built with. Copying them in would not be enough
either — the same directory supplies `bsd_init.o` (patched, and different from the tree's copy), `NativeUfs.o`,
and the USB/touch objects this profile links. Those are artefacts of the earlier USB-boot lane; rebuilding them
from source is a project of its own, and the result would need a device to validate.

The local-root BSD init transformation now starts from the prepared XNU source and compile record.
The original `bsd_init.c` and `bsd_init.o` files are no longer read. The updated linker passed link
and prelink with standard permissions. Before prelink the previous and updated kernels have identical
code, data and 52,254 symbols, with only linker metadata differing. After prelink the prelink information
also differs.

The prepared-tree linker was tested with a companion input directory that omitted both saved
`link-command.json` and `link.filelist`. It completed link and prelink using the XNU build records.
Before prelink, the rebuilt kernel matched the legacy recipe's code, data and 52,254 symbols.
The companion storage/USB build and prelink inputs still came from the maintainer's build.

The next clean-input trial omitted both the reference SHA-256 object and the ext4 archive. The linker
built both from source, and the 19-member lwext4 archive matched the original export and external
reference sets. The SHA-256 object exported the same function, with an additional reference to the
kernel's `memset`. Link, prelink, packing and readback passed with standard permissions. The image
SHA-256 is `fca09c77840eee65452c90b1f96050c65f9d0bd37ca061c025af165c8e30183f`
and the kernel payload SHA-256 is `66b7766aba7b35d1b183676b75375ae3daedc54bb4667fe11a34e8cd017f6456`.
The next build also omitted the A830 reference kernel. Symbol isolation used the USB companion
archive and the standalone SHA-256 export. The source kernels match across code, data and all
52,254 defined symbols. The packaged image passed structural verification, SHA-256
`7385f23d43376e8410d5d942b8ed23217c90d8e1231106c136152f5c8b32dc28`.
The BHI candidates await device testing. The USB/touch companion build and Apple prelink inputs
remain dependencies of the source path.

The same linked input was prelinked using just the prepared tree, board settings and the SHA-256
verified original kernelcache. The private prelink command JSON was absent. The prelinked Mach-O
and the compressed payload (`ce9a0933e358845ebb060f6c173488d32e407d1290ab2b29c6de297959871ef6`)
were byte-identical to the outputs produced with the saved command.

The standalone USB companion assembles all 15 members without reading the old archive.
Six members come from the local-UFS object build and two from the prepared XNU tree.
The other seven objects and the matching HID source still need to be supplied individually.
All 15 members retained their global symbol interfaces against the legacy archive.
The normal `tools/build image --standard-permissions --usb-companion … --prelink-kernelcache …`
path linked and prelinked with the maintainer's legacy reference and recovery directories absent.

The resulting source desktop candidate retained the working image's loader configuration, firmware,
DTB, ADT, trust cache, Data seed and GPU addon. The image passed offline inspection.
Image SHA-256 `4a38a9b96cc9d53c575e4f71c809882ae812defe1eb42423f57707ace5b9753c`.
Kernel SHA-256 `74070e9cb126cce22dfda4dfad7bec7b39dc206215c2459df16a215f4828b1a9`.
Build sources digest `fc5bb79a659453cac62f592c9830200f2358b9c6994cdfc81ee3c7f873e67bf3`.
The desktop candidate is pending device testing.

The full companion now builds all seven previously supplied platform objects. The pinned prepared
XNU tree and local 21H461 kernelcache qualify the controller ABI and provide the other prepared inputs.
The rebuilt 15-member archive matches the legacy archive's global symbol interfaces.
`tools/build all --usb-source-inputs … --prelink-kernelcache …` completed in an independent build
directory with freshly fetched dependencies, a prepared XNU tree and local system payloads. It built
the A830 and display archives, then packaged a desktop candidate without a donor image or the old
`storage-build/` tree. Firmware, DTB, ADT, loader configuration, trust cache, Data seed and GPU addon
matched the hardware-accepted desktop reference. This run reused a prepared XNU ABI tree.

Source desktop image SHA-256 `f4d7905eb00422ddf911fb1aa6bcf7b4efecc572950586e061a41a1a494ce0ae`.
Kernel SHA-256 `3ad6cf3fe6c5a22e6e2083d1a308ab66e78669c6317085e89be710428cec1328`.
Build sources digest `4ddb89b3618ae34834cfc6564b6f3663d0f9ddf8c6837f7fd012ab8350ef1a47`.
Offline inspection passed. Device testing is pending.

So the honest statement of the boundary: the desktop profile relinks a kernel around objects kept next to a
base image. Everything else — both archives, the ADT, the loader config, the DTB, the firmware, the container —
builds from this repository. A clean environment reaches the link and stops there with a message that names the
missing recipe.

Everything before that point used to need `~/erhai-a830-s0`. It now needs only the repository, the pinned
inputs and a prepared tree.

### A container without a donor image

The last thing a first-time builder did not have was the container itself: `tools/build container`
wanted a donor image, and the only way to get one was to already have built one. That is closed by
`baseline/container/fat16-140m.bin.gz` — the same 140 MiB FAT16 volume with its label, directories
and long-filename records intact and every file at zero bytes — plus `bootshim-480.bin`, the 480-byte
stub that carries the firmware volume size it was linked for.

Checked by assembling the current image's own parts (kernel, ADT, trust cache, Data seed, addon,
`unixnu.toml`, firmware volume, DTB) into the skeleton and comparing with the image they came from:

```
parts 6/6 same   DTB same (44 reserved-memory entries)   boot arguments same
verdict: structural checks passed
```

Two runs from the same parts give the same bytes (`13b1e198…`), so the assembly is deterministic.
The image has **not** been booted; what is proven is that the structure it produces is the structure
the donor path produces, part for part.

### The generated ADT now matches the shipped one

`tools/build adt` writes the guest ADT from `board.toml`, and comparing it with the ADT inside the current
image showed three places where the generator had drifted from what actually boots:

| was | is | what it changed |
| --- | --- | --- |
| `artwork-display-gamut = P3` | `sRGB` | with P3 the same image renders the App Store and Dock blue as violet |
| no `GpuAddon` region in `chosen/memory-map` | present, first | the addon installer looks the region up by name; without it the display comes up and backboardd has no Metal device |
| `ephemeral-storage` always emitted | omitted for local UFS | the shipped ADT does not carry it; the USB lane still passes the flag |

`board.toml` had drifted the same way, and further: `cpus=1`, `cpu_regs="0"` and a 256 MiB window were the
bring-up values, while every image that reached the Home Screen was built with `cpus=8`, eight MPIDRs and
`0xc0000000`. A kernel built from the old file would have run one core, asked for a 256 MiB window and passed
none of the GPU hand-off arguments. Both are now what the hardware-tested image carries, with the old values
kept in the comments as the fallback.

Checked: `tools/build adt` produces 13,528 bytes, the same size and the same node/property tree as the image,
with `unique-chip-id` the only value that differs. `tools/verify-build` compares ADTs by structure and reports
`same structure (per-unit fields differ: random-seed, unique-chip-id)` instead of failing on a hash.

### Built from parts, on Linux, with no image to start from

Run on 2026-12-03 in the build VM (Ubuntu, clang-24, no device attached), in this order and with
nothing but the repository, the pinned trees and the parts a base image would have supplied:

| stage | time | output |
| --- | --- | --- |
| `tools/build inputs` | 3.8 s | baseline + reference at `baseline/PIN` |
| `tools/build a830` | 16.7 s | 53 members, 4,574,792 B |
| `tools/build display` | 1.9 s | 4 members, 1,043,952 B |
| `tools/build image` (no `--base`) | 25.9 s | kernel payload 7,233,413 B `fbd3afbd…` |
| `tools/build adt` / `toml` | 0.4 s | 13,528 B / 1,289 B, 42 arguments |
| `tools/build container --skeleton` | 4 s | image 20,803,584 B `f6fb3e3c…` |

`tools/verify-build` against the working image: DTB same, ADT same structure (per-unit fields only),
trust cache, Data seed and addon same, boot arguments identical one by one, symbols
`backlight 40 / buttons 1 / wifi 55 / addon 3` with `0 removed, 0 added`, verdict
`structural checks passed`. The kernel differs because it was compiled just now — that is the point
of the exercise.

Three details worth knowing when reading those numbers:

- `tools/build all --skip inputs,tree` runs the same chain in 43 s and produces an image that differs
  from the hand-run one **only** in the kernel (compiled again) and the ADT's random seed. That is
  the comparison that says the orchestration does what the separate stages did, rather than
  something that merely looks similar.
- The archive the link uses is not the archive the a830 stage wrote. `build-erhai-smp8-s9.sh` copies
  it into the build directory, adds a 528-byte `UfsCheckpointUnavailable.o` stub, and replaces five
  `ErhaiWifi*`/`ErhaiPcie*`/`ErhaiQmpV7` members with copies recompiled by the triangle path. So the
  link consumes this repository's members plus five the kernel build rebuilds anyway.
- The payload is 7,208 bytes larger than the one in the working image. Nothing checks that by
  hash; it is a different build of the same sources.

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

### The three members that are not compiled here

`baseline/prebuilt/` holds `ErhaiGpuInputsProbe.o`, `ErhaiGpuFirmware.o` and `NativeAdrenoAccelerator.late.o`, each
with a SHA-256 and a note on what would make it removable. The first two are generated by the probe from
configuration rather than written as source; the third needs `llvm-objcopy --globalize-symbol`, which LLVM 18 on Linux
refuses for Mach-O.

**A fourth used to be here and should never have been.** `NativeAdrenoMemory.o` was kept because
`NativeAdrenoMemory::importSurface(...)` appeared to have no source anywhere. It does: the method lives in
`scripts/dev/erhai-a830-import.inc`, and the driver build appends that fragment to `NativeAdrenoMemory.cpp` before
compiling. Searching the tree for the symbol was never going to find it, because the search was over files and the
definition is assembled. The archive build now performs the same composition for `NativeAdrenoMemory.cpp` and for
`Adreno830Start.cpp` (which receives `erhai-a830-frame.inc`, `-scanout.inc` and `-present.inc`), so both members are
compiled from source.

That correction is what `tools/compare-archive` is for: comparing the rebuilt archive with the vendor one showed the
archive's `Adreno830Start.o` was missing ten global symbols the vendor member had — `erhai_gpu_present`,
`erhai_gpu_frame_probe`, `erhai_gpu_s9_readback` and friends. Composing the fragments recovered six of them; the
remaining four are gated behind the S9/trial defines that the kernel build passes and the archive build does not.

Symbols that would otherwise collide with a unit linked beside the archive are renamed inside it (`_ErhaiA830` plus the
original name minus its leading underscore); the section below lists them. The vendor archive uses the same prefix, so
this matches its convention rather than inventing one.

### How close the rebuilt archive is

`tools/compare-archive work/a830/libErhaiS9Metal639.a <vendor>/libErhaiS9Metal639.a` compares interfaces, not bytes:

```
shared 51   only in ours 0   only in reference 1 (UfsCheckpointUnavailable.o)
  identical                49
  locals only (harmless)    2   ArmSmmu4KLive.kit.o, Sm8750Rpmh.platform.o
  global interface differs  2
```

| member | difference | cause |
| --- | --- | --- |
| `Adreno830Start.o` | 3 globals only here (`erhai_wifi_cold_status`, `erhai_wifi_rail_vote`, `erhai_wifi_sn4_tcs`), 4 only there (`present_arm_trial`, `present_trial_status`, `s9_client_banner`, `s9_readback`), and it needs four symbols the vendor member does not (`ErhaiWifi*`, one plain RPMh call) | this source is newer on the Wi-Fi side and older on the S9 side; the four S9 names sit behind defines the archive build does not pass |
| `NativeAdrenoPublish.o` | 2 globals only there (`erhai_s9_backboard_gpu`, `_first_error`) | the vendor member was built from newer source |

Everything else — 49 of 51 shared members — is symbol-for-symbol identical, so "rebuilt from source" now means the same
interface everywhere except two members whose sources genuinely differ from the vendor snapshot.

Three symbol groups are renamed inside the archive with the vendor's own convention (`_ErhaiA830` plus the original
name minus its leading underscore):

| group | why |
| --- | --- |
| `ArmSmmu4KBuild*` | `libErhaiUsbArmCpu.a` supplies them too |
| `NativeAdrenoSha256::hash` | the standalone `NativeAdrenoSha256.o` supplies it too |
| 26 `Sm8750*` RPMh symbols | the tree's RPMh unit is linked next to the archive; without the prefix both copies define the same names |

The kernel built this way carries **both** copies — 22 prefixed and 28 plain RPMh symbols — which is exactly what the
vendor image that booted to the desktop carries. `UfsCheckpointUnavailable.o` is a 528-byte stub for
`erhai_ufs_checkpoint`; this repository does not need it because `build-erhai-smp8-s9.sh` emits the stub itself at link
time.

### The display archive is built here too

`libErhaiPresentDisplay.late.a` has four members. Three are compiled from this repository
(`NativeLegacyDisplay.cpp`, `NativeGOPPresenter.cpp`, and `baseline/kits/erhai/LegacyDisplayProbe.cpp`), each staged
into its `.late` form by dropping `__DATA,__mod_init_func` and exporting the file's own initializer; the fourth,
`original-bindings.o`, is assembled from the `.set` aliases the prepared tree carries.

```
archive 1,043,856 B  4 members      (vendor: 1,039,408 B)
tools/compare-archive: 3 of 4 identical, 1 differs
```

The one that differs is `NativeLegacyDisplay.late.o`, and only in what it *references*: four symbols the vendor
member did not need (`erhai_wifi_cold_status`, `erhai_wifi_rail_vote`, `erhai_wifi_sn4_tcs`, `_strlen`). No defined
symbol differs, so the interface it offers is unchanged.

Two things this does **not** remove:

- **The bindings are not re-derived.** `original-bindings.o` holds 195 absolute addresses and the 358-entry owned
  vtable, produced by auditing the original 21H461 kernelcache (`scripts/audit-mobile-graphics-legacy.py`). The
  prepared tree stores that output; rebuilding *the audit* still needs the original kernel. It is not in the
  backup's SystemOS volume — that is a cryptex volume this host's `libfsapfs` (2020) cannot mount, and the kernelcache
  inside the OS volume is compressed, so it does not appear as a prelinked Mach-O in a raw scan.
- **`DiagFont.h` comes from DarwinBoot** (`--darwinboot <DarwinBootPkg/Driver>`), a BSD-licensed diagnostic font
  table. `ErhaiFullGop.h`, which the same compile record force-includes from a path in the maintainer's home
  directory, is now vendored at `drivers/NativeMobileDisplay/ErhaiFullGop.h` so a clone does not inherit that path.

A kernel built against the from-source display archive links, packages and passes `tools/verify-build` with
`backlight 40 / buttons 1 / wifi 55 / addon 3`. It has not been booted.

## Open problems

- **Source-build boot regression.** The December 5 source builds reached the verified-kernel expansion screen
  with zero presented frames. The updated BHI sources and the newly reassembled profiles still need hardware tests.
- **The display archive's bindings are not re-derived.** The archive builds here, but `original-bindings.o` comes from
  the ABI audit stored in the prepared tree; the audit itself needs the original 21H461 kernelcache. Mixing a new
  kernel with an older `libErhaiPresentDisplay.late.a` produces images that boot but show nothing new, or boot dark.
- **Byte reproducibility is explained but not achieved.** Two builds from identical inputs differ in 12 bytes, all in
  `__LINKEDIT`: relocation entries whose symbol index moved by 28 while code, data and all 52,232 symbols stayed
  identical. Compare with `tools/compare-kernel`, not with `sha256sum`.
- **One successful boot was never photographed.** `CPY n=1` / `NGP x/x/0` for kernel `25605f7d…` are not on record;
  that boot was confirmed by using the device.
- **Wi-Fi connectivity is pending.** The latest hardware trace has PCIe enumeration and BAR0 readback.
  BHI/BHIE and execution environment readings are pending on-device.
- **The UEFI prefix is rebuilt, not reproduced.** It builds here (`tools/build uefi`, ~90 s once the toolchain is
  ready), but 17% of its bytes differ from the volume in the shipped image: PE timestamps, module ordering, and the
  DTB this repository generates. A container assembled with `--fd` is a different firmware, unproven on hardware.
- **Two behaviours are only testable on hardware.** The 20 s boot-protection window in the backlight guard, and the
  frame-held-by-presenter case above, cannot be exercised by any check in this repository.

## What a reviewer should check first

1. Does the display path still produce `NGP x/x/0` with `CPY n=1`? If `CPY` climbs, the CPU is copying frames.
2. Does `DPU END` report `reject=0` and `retired` equal to the target count?
3. Are the three blue icons still blue? A colour regression shows up first on the App Store icon.

Then, for anything built from this repository, run `tools/verify-build <image> --against <the
wifi-spmi-blguard image>` before copying it to the device: a dropped boot argument, a changed part or missing
symbols are cheap to catch there and expensive to diagnose from a black screen.
