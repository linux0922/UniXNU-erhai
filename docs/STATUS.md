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

- **Byte reproducibility: explained.** Two builds from the same inputs differ in 12 bytes, all inside `__LINKEDIT`:
  relocation entries whose symbol index is larger by 28, i.e. the linker numbered a few symbols differently while
  emitting identical code. `tools/compare-kernel` hashes every section and compares symbol sets, and reports the two
  kernels as *equivalent*: 34 sections identical, 52,232 symbols with nothing added or removed. Raw `sha256` will never
  match, so compare with:

  ```bash
  tools/compare-kernel work/build/source-kernel.macho other/source-kernel.macho
  ```

  A byte-identical build would need the linker's symbol numbering pinned; that is not worth chasing while the
  section-level and symbol-level comparison is exact.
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

### A830 archive: buildable, link not yet proven

`scripts/dev/build-a830-archive.py` now rebuilds `libErhaiS9Metal639.a` from this repository:

- 49 of 51 members compile from `drivers/Adreno830` plus the two `kits/` trees (`AdrenoPM4` and the SMMU kit that
  lives in the UniXNU checkout, not in the board tree — the board tree has a different kit with the same name);
- the probe-built `ErhaiGpuInputsProbe.o` cannot be copied over the archive's own member: it references
  `erhai_metal_ram_result`, which neither the probe nor the archive defines, so the link fails. That substitution was
  tried and reverted;
- `original-bindings.o` is generated from the audited ABI plan (three `.set` aliases) and assembles on Linux once the
  `xcrun`/SDK step is optional;
- `NativeAdrenoAccelerator.late.o` is the one member still reused from the reference: staging it needs
  `llvm-objcopy --globalize-symbol`, which the Linux LLVM 18 build does not support for Mach-O.

Linking a kernel against it exposed the real blocker, and it is not in the link line: the archive's
`NativeAdrenoMemory.o` defines `NativeAdrenoMemory::importSurface(IOMemoryDescriptor*, unsigned long, unsigned int)`,
and **no source on this machine does**. `Adreno830Start.cpp` calls it, `NativeAdrenoMemory.cpp` (2026-11-05) does not
define it, and grepping the board tree, the UniXNU checkout and the old driver snapshot finds nothing. The prebuilt
member was compiled from a newer source that no longer exists anywhere in these trees, which is why every build so far
silently relied on that object.

Until that source is recovered, a from-source archive is impossible by definition, not by effort.
Until that is explained, `tools/check-a830` remains the only trustworthy statement about an archive: use the reference
`libErhaiS9Metal639.a` for builds, and the rebuilt one only for experiments.

### Rebuild of the 12-01 sources now links

Getting a build out of the 12-01 sources took three separate fixes, each one only visible after the previous worked:

1. **`--erhai-buttons` was missing.** The button/SPMI code lives in `ErhaiButtons.inc`, compiled into the combined HID
   object, and that object is only built when the flag is passed. Without it the link failed on `erhai_button_stats`
   and `erhai_spmi_wifi_rails`.
2. **The five PCIe/Wi-Fi units were not compiled.** `ErhaiWifi`, `ErhaiWifiMmio`, `ErhaiPcie`, `ErhaiPcieGcc` and
   `ErhaiQmpV7` sit in the platform layer outside the GEN8 list; the build script now compiles them with the same
   record and appends them to the archive.
3. **They were compiled but never archived.** `build-erhai-smp8-s9.sh` copies a fixed object list out of the probe
   build into `libErhaiS9Metal639.a`; that list did not include the `.wifi.o` members.

With all three, a build against the current sources links and packages:

```
image    20803584 B   8c1de932ad353e0c3ba9cc2676668e2900ceca63c64179fe1eb5651e7b75ef73
kernel                41a6abf19df4143fccef3d092e0037269c3b95e4dfa4bbe148a5885ab30a6d07
inputs                b9a1a78e2d59990ba0b429525148e21cd5570cc0aebe1ad0a959829d52197ff3
```

The kernel carries `erhai_button_stats`, `erhai_spmi_wifi_rails`, `native_gpu_addon_install`, and the Wi-Fi/PCIe
units (`ErhaiWifi` 38 symbols, `ErhaiPcie` 20, `ErhaiQmpV7` 8). **Not booted** — this closes the build gap, not the
verification gap. Two inputs still come from outside the repository: the A830 archive (`libErhaiS9Metal639.a`, must be
the one matching the sources) and the display archive.

### A830 archive: assembled, and it links

`scripts/dev/build-a830-archive.py` (also `tools/build a830`) produces a complete archive: 49 members compiled from
`drivers/Adreno830` plus the board tree's `AdrenoPM4` kit and the UniXNU `ArmSmmu4K` kit, `original-bindings.o`
generated from the audited ABI plan, and four members taken from `baseline/prebuilt/` because no source for them exists
on any tree (see that directory's README). Two symbol groups (`ArmSmmu4KBuild*`, `NativeAdrenoSha256::hash`) are
renamed inside the archive, because `libErhaiUsbArmCpu.a` and the standalone `NativeAdrenoSha256.o` provide them too.

Verified end to end from a clean copy:

```
archive  4,529,520 B  53 members
kernel                b4fdfa44639a2402ea374037abc1a14cb1f5929259d09d4fe9f9f89a18770e2c
inputs                e0388ec3dcf5ae73b560f040deb495ee019e44b156bbf89b6dda7d553ddc10e5
```

The image built from it has **not been booted**. What is proven: the archive no longer has to come from the
maintainer's workspace, and the four exceptions are named, hashed and replaceable.

### One command, from a fresh download (2026-12-02)

```bash
curl -L https://codeload.github.com/linux0922/UniXNU-erhai/tar.gz/refs/heads/main | tar xz --strip-components=1
python3 tools/build inputs
python3 tools/build a830 --tree <prepared tree> --inputs <A830 inputs> --unixnu <UniXNU checkout>
python3 tools/build image --base <image> --a830-home <dir with the new archive> \
    --work inputs --display-archive <a> --reader <GpuAddonReader.o>
```

Measured on a clean download of `21cbca28`:

```
archive  4,531,040 B  53 members   (49 compiled here, 4 from baseline/prebuilt)
kernel               4364c416a4131f80487db6955d08936815519e432ddf2c5514a53c4c548b42a3
image    20,799,488 B  eb5f696d30255d81e8798c4d76b758c40876e9435cc88ad8ef9aca7da3a9c30d
inputs               e0388ec3dcf5ae73b560f040deb495ee019e44b156bbf89b6dda7d553ddc10e5
```

Still input rather than source: the base container, the display archive, the A830 inputs directory, the prepared tree
and `GpuAddonReader.o`. Still unproven: that this image boots.

### What the base container is made of

`tools/inspect-image` prints the six payloads of a boot image with their hashes:

| part | size | provenance |
| --- | --- | --- |
| UEFI prefix | 2,785,760 | built from the EDK2 tree (`baseline/scripts/build-erhai-uefi.py`) |
| `DTB` (outside the FAT) | 268,150 | generated by `prepare-erhai-dtb.py` from the tree |
| `Payloads/kernel.macho` | 7,218,392 | this repository's kernel, lzma-packed |
| `Payloads/kernel.macho.adt` | 13,528 | `make-erhai-adt.py` |
| `Payloads/kernel.macho.trustcache` | 61,432 | owner trust bundle (`1b98de7e…`, matches the CI lane) |
| `Payloads/data.dbrdisk` | 1,032,304 | `prepare-ram-data.py` |
| `Payloads/kernel.macho.gpuaddon` | 12,060,592 | GPU addon from the userspace CI lane (`57c3b3a6…`) |
| `unixnu.toml` | 1,321 | generated from the boot arguments |

The backup's `metal-publish.ngpu` and `metal-owner-trust.bundle` are the same *kind* of part but not byte-identical
to the ones inside the current baseline (12,056,888 vs 12,060,592; same size but different trust bundle content), so
they cannot be dropped in as-is.

`scripts/dev/assemble-container.py` now assembles a container from parts: it keeps the donor's volume structure and
long-name entries, rewrites whichever payloads are supplied, and verifies each round trip before writing. Reassembling
the baseline from its own six payloads reproduces every payload hash exactly (`565074c9…`, `9004cf38…`, `1b98de7e…`,
`07bb53e6…`, `57c3b3a6…`, `d9f66a9b…`) and the same prefix and DTB; the image is 12 KB smaller because the FAT
allocation differs. That image has **not been booted**.

What assembly still cannot do is produce the parts themselves: the UEFI prefix needs an EDK2 build, the GPU addon is
signed on macOS, and the trust cache needs the owner key.

## End-to-end result (2026-12-02)

From a **fresh download of `main` (`a2678647`)**, on Linux with `clang-24`, an image builds end to end:

```bash
curl -L https://codeload.github.com/linux0922/UniXNU-erhai/tar.gz/refs/heads/main | tar xz --strip-components=1
python3 scripts/fetch-inputs.py --work inputs
python3 scripts/build-image.py --base <wifi-spmi-blguard.img> --out erhai.img \
    --tree <prepared tree> --a830-home <A830 archives> --baseline inputs/baseline \
    --reference inputs/reference --display-archive <display archive> --reader <GpuAddonReader.o>
```

```
image    20,803,584 B   96f51d25657b2a54377c4e9dc14c63f3882351b013fc03c1cd518cff876099f7
kernel                 5bc1cd95733c95934fbbd947c4f17c68cc73423e15fa5a221fbc2286fc35cbf9
inputs                 1c31035c62d6e0730c55928b382f0e96da113278df85c57f5b704fb398adf185
```

Kernel and packaging come from this repository; the base container, the A830 archive, the display archive and the
prepared tree are inputs. The image is **not booted** — the sections above describe what the hardware did on earlier
images, not on this one.

## What a reviewer should check first

1. Does the display path still produce `NGP x/x/0` with `CPY n=1`? If `CPY` climbs, the CPU is copying frames.
2. Does `DPU END` report `reject=0` and `retired` equal to the target count?
3. Are the three blue icons still blue? A colour regression shows up first on the App Store icon.
