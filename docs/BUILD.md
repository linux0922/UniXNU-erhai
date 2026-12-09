# Build this board

Target: OnePlus Pad 2 Pro **OPD2413** (`erhai`, SM8750 + Adreno 830), iPadOS **17.7.11 / 21H461**, booted with
`fastboot boot` from RAM. Nothing here writes a partition.

For a local baseline with pinned kernel, firmware, DTB, addon and loader configuration,
see [one-command image assembly](REPRODUCE.md). The source build below uses a prepared tree
and companion objects.

## Checking a build without hardware

```bash
tools/verify-build out/erhai.img --against <image accepted on hardware>
```

Prints the six payloads with hashes, compares them with the reference image, diffs the boot arguments
(`+` added, `-` dropped, `~` changed) and inspects the kernel's symbols: counts for backlight, buttons,
Wi-Fi/PCIe and the GPU addon, then how many `erhai_*/Adreno*` symbols appeared or disappeared.

The device tree is compared by structure as well as by hash: when the two DTBs differ it lists the
`/reserved-memory` entries that were added, removed or moved, because a changed reservation is the part of a DTB
change that actually bites. Without a reference it still reports how many entries there are and whether
`splash_region` is among them.

Read it like this:

| output | meaning |
| --- | --- |
| `FAIL critical argument dropped: …` | a switch the reference needed is gone — this is the black-screen class of bug |
| `FAIL <part> differs` | a payload changed that this build had no reason to touch |
| `FAIL no symbols for …` | the code behind a feature is missing, whatever the arguments say |
| `FAIL reservation lost: splash_region` | the device tree no longer reserves the GOP framebuffer (`0xfc800000 +0x2b00000`), so the OS may allocate over it |
| `NOTE critical argument changed on purpose? …` | deliberate change, your call |
| `NOTE n erhai/Adreno symbols disappeared` | something was renamed or dropped; confirm it was intended |
| `structural checks passed` | the four checks agree — it still says nothing about booting |

## Comparing two archives

```bash
tools/compare-archive work/a830/libErhaiS9Metal639.a <vendor>/libErhaiS9Metal639.a
```

Classifies every shared member as identical, `locals` (same globals, different static names — inlining moved) or
`globals` (a symbol defined or needed on one side only). Only the last kind fails: it is a real interface difference
the linker will act on. `--verbose` lists the symbols. Symbols carrying the `_ErhaiA830` isolation prefix are compared
as the names they isolate, because both this build and the vendor archive rename duplicate definitions that way.

This is the check that explains "the build works but the driver behaves differently": an archive member compiled
without the driver build's fragments links fine and is missing functions.

## Assembling a container from parts

Two ways in. With a donor, its structure and every part not replaced is kept:

```bash
tools/build container --donor <base.img> --kernel work/build/kernel.compressed \
    --out out/erhai.img
```

Without one, `baseline/container/fat16-140m.bin.gz` supplies the same structure as an empty volume,
so a first-time builder does not need an image that already boots:

```bash
tools/build container --skeleton baseline/container/fat16-140m.bin.gz \
    --fd work/uefi/recovery-high-ram.fd --dtb work/dtb/erhai-splash.dtb \
    --kernel work/payload/kernel.macho --adt <adt> --trust <trust> --data <data> \
    --addon <addon> --toml <unixnu.toml> --out out/erhai.img
```

`--kernel/--adt/--trust/--data/--addon/--toml/--dtb` replace individual parts in both modes, and
each replacement is read back from the new volume and hash-checked before the image is written. The
skeleton carries nothing to fall back on, so it requires every one of them, plus the firmware
(`--fd`, or `--prefix` for a whole payload) and the device tree. For the firmware, `--fd` takes the
raw volume the EDK2 build produces and prepends the 480-byte boot stub from
`baseline/container/bootshim-480.bin`; the stub's recorded volume size is checked against what it is
given, because a mismatch loads and then reads past the firmware.

`tools/build image` without `--base` stops after the kernel and writes it as a payload, which is the
input the second form above wants; `tools/build all` chains the two when `--addon`, `--trust`,
`--data`, `--adt` and `--toml` are supplied instead of `--base`.

## Building the UEFI prefix

The prefix is the 2,785,760-byte firmware volume at the start of the image. `scripts/build-erhai-uefi.py` stages the
Erhai platform package (from `patches/uefi-*.patch`, the UniXNU checkout and the DarwinBoot tree) into an EDK2 checkout
and runs `build_uefi.py -d erhai -m 0 -r DEBUG`, expecting a volume of `0x2a8000` bytes starting with `_FVH`.

What the inputs look like on this host, all verified:

| input | requirement | state |
| --- | --- | --- |
| EDK2 checkout | `66421cb7…` (Silicium tree) | present and at that revision |
| UniXNU checkout | `c1ecc5b7…` | present and at that revision |
| DarwinBoot | commit `85332b31…` | the repository has it, but the worktree sits on `3c75734`; clone and check out the pin |
| DTB | sha256 `9201ea6c…` | reproduced exactly by `prepare-erhai-dtb.py --setup-boot <setup-boot.img>` |
| iomem dump | `0x8c0000000–0x9c0000000` must be System RAM | `…/diagnostics-c35/desktop/iomem.txt` satisfies it (`8c0000000-affffffff : System RAM`) |
| `Binaries/erhai` | 46 stock DXE modules | `prepare-erhai-uefi-drivers.py --stock-uefi <uefi_a.img> --pagani-binaries <uefi>/Binaries/pagani` |

Two traps worth knowing:

- **Build from a clone, not the working tree.** `apply_patch` skips a patch that is already applied only when the
  reverse check passes; a tree where `BootShim.S` has moved on after the patch makes `git apply --check` fail with
  "already exists in working directory". A fresh `git clone` at the pinned revision applies cleanly. Submodules are
  not initialised by the clone; symlinking them back to a checkout that has them works once
  `git config --global --add safe.directory "*"` is set, because git otherwise refuses a repo owned by another user.
- **Linux needs more than a compiler.** `pip install -r pip-requirements.txt` into a venv (`coloredlogs`,
  `edk2-pytool-extensions`, `edk2-pytool-library`, `regex`, `pefile`), `apt install nasm`, and a compiled
  `BaseTools` (`make -C Mu_Basecore/BaseTools/Source/C`) with `EDK_TOOLS_PATH` pointing at it. Without
  `EDK_TOOLS_PATH` the build dies in `populate_conf_dir` with a `NoneType` path, which says nothing about the cause.

**It builds.** `stuart_update` fetches the two external dependencies (`Mu-Basetools` from a GitHub release,
`mu_nasm`) in about 16 minutes here, after which `build_uefi.py` completes in roughly 90 seconds and writes a
2,785,280-byte volume with `_FVH` at offset 40.

```bash
tools/build uefi --uefi <EDK2 checkout> --unixnu-dir <UniXNU> --darwinboot-u <DarwinBoot> \
    --dtb <erhai.dtb> --iomem <iomem dump> --uefi-python <venv python>
```

The volume is **not** byte-identical to the one in the current image (`e8d7e77a…` against the image's `5ce4cc2e…`,
17% of bytes differ — PE timestamps, module ordering and the DTB), so treat it as a rebuild, not a reproduction.

One structural detail worth knowing: the image's prefix is **480 bytes of arm64 boot stub followed by the firmware
volume**, while the EDK2 build emits the volume alone. `tools/build container --fd <volume>` prepends the stub from
`baseline/container/bootshim-480.bin` (or the donor's, when one is given) and refuses a volume whose size the stub
was not linked for; `--prefix` takes a whole payload when you already have one.

## Quick start

Set `ERHAI_BASE` to the directory with the local-UFS companion build if it lives outside the default
path listed below. Without a saved `link-command.json`, the linker derives the command and file list
from the prepared XNU tree. It also rebuilds `bsd_init.o` from the prepared source and compile record.
When the reference objects are absent, the linker builds `NativeAdrenoSha256.o` from
`drivers/Adreno830` and `libErhaiExt4.a` from the revision in `baseline/PIN-LWEXT4`.
`tools/build inputs` fetches lwext4. Set `ERHAI_LWEXT4_SOURCE` to use an existing checkout of that revision.
When the old `source-kernel.macho` is absent, A830 symbol isolation uses the USB companion archive
and the standalone SHA-256 symbol. A separately assembled archive can be passed as
`--usb-companion /path/to/libErhaiUsbArmCpu.a` to `tools/build image` or `tools/build all`.
The build reads the matching `NativeHidInput.cpp` alongside that archive for the buttons stage.
Without this option the older `storage-build/` layout is used.
Set `ERHAI_XNU_LD`
if the Mach-O linker is installed outside the default Linux toolchain path.
The separate `--base` argument supplies the boot image used for packaging.

Pass `--prelink-kernelcache` to `tools/build image` or `tools/build all`, or set
`ERHAI_PRELINK_KERNELCACHE` to the decompressed original 21H461 kernelcache obtained from your
own iPadOS input. The prelink stage checks its SHA-256 against `board.toml` and uses the prepared
tree's prelink tool and the board's root list. This replaces the private `amfi/prelink-command.json`
recipe. The previously recorded recipe remains available when the variable is unset.

### Assemble the desktop USB and touch companion

For a single source build invocation, pass `--usb-source-inputs DIR --prelink-kernelcache KERNELCACHE`
to `tools/build image` or `tools/build all`. This builds all thirteen companion objects plus the
matching HID source. The prepared XNU tree supplies the other two objects
(`hid-original-bindings.o` and `NativeRamBlock.o`). Use `--unixnu` for the pinned UniXNU checkout
described in the [USB source build guide](usb-source-build.md#编译和链接-usb-触控内核组件),
and `--usb-clang` when the ARM64 iOS clang is outside the normal path.

Put these files in `DIR`, using your own firmware and signed storage inputs:

| File | Source |
| --- | --- |
| `build-pagani-battery.py`, `NativeKeyStoreEvents.cpp` | Pinned sources linked in the USB source build guide |
| `nt36536-xn242.bin` | Matching OPD2413 touch firmware |
| `storage-audit.json` | 21H461 storage ABI audit, generated automatically when `all` uses `--prepare-abi` |
| `OS.manifest.bin`, `SystemOS.manifest.bin`, `owner-public.pem` | Signed manifests for the local volumes and the public verification key |

The compiler verifies the signatures, extracts the storage imports from the compiled objects, and
checks the USB class ABI against the hash-pinned original kernelcache before binding it.

For manual runs, build the USB objects with `--local-ufs --kernelcache KERNELCACHE`, then run:

```bash
python3 scripts/assemble-usb-companion.py --tree "$XNU_TREE" \
    --usb-objects "$BUILD/usb-objects" \
    --output "$BUILD/usb-companion"
```

Use `--usb-companion "$BUILD/usb-companion/libErhaiUsbArmCpu.a"` for the desktop source link.
The archive assembler checks the root profile and writes the members in the tested link order.
`--audited` remains available for a legacy separate directory of manually built platform objects.

To build with standard sandbox checks, use `tools/build all --standard-permissions ...`. When running
the stages manually, pass `--standard-permissions` to both `tools/build display` and
`tools/build image`. An existing display archive must also have been built in that mode.

```bash
tools/build doctor        # lists what is missing, does not guess
tools/build inputs        # pinned third-party trees (baseline + A830 reference)
tools/build tree          # ./unixnu --prepare   (once per tree, takes a while)
tools/build dtb --setup-boot <Linux setup image>   # plain DTB + the one with splash_region
tools/build adt --root-uuid <APFS volume UUID> --unique-chip-id <chip serial>   # guest ADT
tools/build toml                                   # loader configuration from board.toml
tools/build a830          # archive, from <a830-source>/tree and the UniXNU kits
tools/build display --darwinboot <DarwinBootPkg/Driver>   # display archive
tools/build uefi --uefi <EDK2> --unixnu-dir <UniXNU> --darwinboot-u <DarwinBoot> \
    --iomem <dump> --uefi-python <venv python>          # firmware volume
tools/build image --base <image with addon+trust> \
    --against <image accepted on hardware>              # kernel + packaging + verdict
fastboot boot out/erhai.img
```

Without a base image, the last two steps become a payload and an assembly:

```bash
tools/build image --out work/payload/kernel.macho                    # kernel only
tools/build container --skeleton baseline/container/fat16-140m.bin.gz \
    --fd work/uefi/recovery-high-ram.fd --dtb work/dtb/erhai-splash.dtb \
    --kernel work/payload/kernel.macho --adt <adt> --trust <trust> --data <data> \
    --addon <addon> --toml <unixnu.toml> --out out/erhai.img --against <accepted image>
```

`tools/build all` does either chain: give it `--base`, or give it the five parts a base would have
supplied and it compiles the payload and assembles around it.

### One run, start to finish, with no image to start from

Everything except the GPU addon, the trust cache and the Data seed. Put those three in `$HOME/parts`
first — either from an image you already boot, or built as described under "Inputs only you can
supply" — then:

```bash
export ERHAI_PARTS=$HOME/parts
tools/build all \
    --darwinboot $HOME/UniXNU/drivers/DarwinBoot/DarwinBootPkg/Driver \
    --setup-boot $HOME/ubuntu-pad2pro-v0.6.0-setup-boot.img \
    --uefi $HOME/uefi-clean --unixnu-dir $HOME/UniXNU --darwinboot-u $HOME/DarwinBoot \
    --iomem $HOME/diagnostics/iomem.txt --uefi-python $HOME/venv/bin/python \
    --addon $ERHAI_PARTS/kernel.macho.gpuaddon \
    --trust $ERHAI_PARTS/kernel.macho.trustcache \
    --data $ERHAI_PARTS/data.dbrdisk \
    --root-uuid <APFS volume UUID> --unique-chip-id <your chip serial> \
    --out out/erhai.img --against <image accepted on hardware>
```

Order matters only in that `--root-uuid` and `--unique-chip-id` let the adt stage run; without
`--uefi`/`--setup-boot` the firmware and DTB stages are skipped and `--fd`/`--dtb` must point at
volumes you already have. On the maintainer's VM the whole run takes about 45 seconds after the
inputs are fetched, and roughly 20 minutes the first time because the EDK2 dependencies download.

`tools/build all` runs those in order and skips, by name, any stage whose inputs are missing. Add
`--skip inputs,tree` when the tree is already prepared — that is the slowest step and the only one that clones
upstream. With every input supplied the chain takes about two minutes on this host.

Two path traps the stages handle for you, worth knowing when one is called directly:

- **`a830` builds a third tree rather than editing the prepared one.** The driver was written against
  `ArmSmmu4K@e923329`, needs the `Sm8750Platform` kit and calls the driver `drivers/AdrenoMetal` where the prepared
  tree says `NativeMetal`. `tools/build` links those into `work/a830/home/tree` — the prepared tree's entries, with
  the four names replaced — because the archive build and the driver build both insist on that layout. `--a830-tree`
  skips the construction and uses a tree you prepared yourself.
- **`display` and `image` share `--tree`,** which is the prepared XNU tree: the display build needs its compile
  records and ABI audit output, and the kernel build needs its `osfmk` headers.

Check the archive you are about to link before blaming the code:

```bash
tools/check-a830 --archive ~/erhai-a830-s0/libErhaiS9Metal639.a
```

It compares the archive with `baseline/a830-archive.json` — the manifest that snapshot was built from — and prints
which sources have drifted. This matters when linking a vendor archive, and `tools/build a830` replaces that need for
the A830 side: 49 members compile from `drivers/Adreno830` plus the board tree's `AdrenoPM4` kit and the UniXNU
`ArmSmmu4K` kit, and three members come from `baseline/prebuilt/` (see that directory's README).
`Adreno830Start.cpp` and `NativeAdrenoMemory.cpp` are composed with the driver build's fragments before compiling —
`--no-compose` compiles the plain files instead, which is only useful for showing the difference.

For the standard-permissions desktop candidate, `tools/build gpu` produces the GPU addon and matching
trust bundle from the signed iPhoneOS artifact and the IPSW's original trust modules. The OS and
SystemOS volume manifests still use the owner's local storage signing key.

The display archive needs two things the tree supplies: `OriginalLegacyFramebufferABI.h` and `original-bindings.S`,
which are the output of auditing the original kernelcache. Rebuilding the archive works from those; rebuilding *the
audit* needs the 21H461 kernelcache itself. `--darwinboot` supplies `DiagFont.h` from the DarwinBoot package.

There are two lanes. Pick by what you have, not by what is convenient.

| Lane | Needs | Produces | Status (2026-12-02) |
| --- | --- | --- | --- |
| **A. Hermetic** — upstream `UniXNU` at `upstream.rev` + this repo | macOS 15 runner (Xcode, iPhoneOS SDK), python 3.12 | kernel payload, Metal userspace bundle | works in CI for kernel payload + userspace bundle; **the A830 driver and display sources are still not wired into `board.toml`** |
| **B. Developer** — `tools/build` on Linux | Ubuntu/WSL2, LLVM with an Apple target, a base image (or the parts it would supply) | archive + `kernel.macho` + image, with an offline verdict | this is how every image in `docs/STATUS.md` was produced, and what `tools/build` automates |

## One-command desktop build

After preparing the RAM Data seed on macOS and collecting the tablet's local inputs, use one
command on Linux or WSL to generate the installation materials and boot candidate. Install the
host tools described in [Desktop candidate from local inputs](#desktop-candidate-from-local-inputs)
and use an initialized disposable UEFI checkout with compiled BaseTools.

Save the following as a local TOML file. Relative paths are resolved against that file.

```toml
output = "erhai-first-build"
owner_key = "keys/owner.pem"
ram_data = "ram-data"
touch_firmware = "nt36536-xn242.bin"
stock_uefi = "uefi_a.img"
setup_boot = "setup-boot.img"
iomem = "iomem.txt"
userdata_bytes = 17179869184 # Replace with your device's measured partition capacity.
uefi = "uefi-sheng"
uefi_python = "uefi-venv/bin/python"
clang_bin = "/usr/lib/llvm-18/bin"
# ipsw = "iPad_Pro_HFR_17.7.11_21H461_Restore.ipsw"
# gpu_run = 47486205701 # Optional run ID. Use a run with an available artifact.
# gpu_artifact = "unpacked-s9-userspace" # Optional local artifact directory.
# ipsw_cache = "ipsw-cache"
```

Set `UNIXNU_UNIQUE_CHIP_ID` locally before invoking the command. Keep the config and key outside
the checkout. The command fetches the pinned UniXNU, DarwinBoot, Pagani Drivers and NativeKeyStoreEvents
sources. You can also supply their pinned checkout paths via `unixnu`, `darwinboot`,
`pagani_drivers` and `keystore`. To download the GPU artifact automatically, sign in with
GitHub CLI first. The command selects the latest successful S9 userspace run on `main` by default.
If its artifact has expired, use a run with an available artifact or provide `gpu_artifact`.

```bash
python3 scripts/build-desktop-first-install.py --config "$INSTALL_CONFIG"
```

Add `--check` to verify the local prerequisites before running the build. The output directory
contains `install/userdata.ext4` and `erhai-desktop-candidate.img`. Use a new output directory
for each attempt and set `ipsw_cache` to reuse the extracted restore components. This command
ends at offline image verification. Hardware acceptance remains a separate step.

## First-install desktop inputs

Prepare the APFS RAM Data seed on macOS with Python 3.12+, the pinned UniXNU checkout at
`c1ecc5b74c9dc4ced13bcfbd81a2c3998025a5e5`, and DarwinBoot at
`85332b317ee80898fc78939ea64e6ca52d3837a3`. The command extracts the pinned
OS image, uses a temporary APFS disk and verifies the packed Data seed. Move the small
`data.dbrdisk` and `seed.json` together to the Linux build host.

```bash
sudo "$(command -v python3)" scripts/prepare-desktop-install.py seed \
    --unixnu "$UNIXNU" --darwinboot "$DARWINBOOT" --ipsw official \
    --cache "$CACHE" --output "$RAM_DATA"
```

On Linux or WSL, install OpenSSL, e2fsprogs, e2tools and the UniXNU Linux toolchain with LZFSE.
Use an empty output path and keep the IPSW cache and output on the same native Linux filesystem.
Allow about 30 GiB total for the source member cache, decoded OS and ext4 image. Check out
[Pagani Drivers](https://github.com/IssacL04/UniXNU-Pagani-Drivers/tree/c888efd3ce1b817d13f28783a77cf689cb2255c9)
and [NativeKeyStoreEvents](https://github.com/UniXNU/NativeKeyStoreEvents/tree/e59bac4ad1ac8825919ae94da8440a64d8ab90b3)
at the indicated revisions. Set `UNIXNU_UNIQUE_CHIP_ID` in the local environment. Set
`$USERDATA_BYTES` to the target userdata partition capacity in bytes, a multiple of 4096.
`$TOUCH_FIRMWARE` is the NT36536 XN242 blob checked by the desktop USB builder.
The pinned firmware source is linked in the [USB build guide](usb-source-build.md).
Use a local key path outside the repository. The command creates a key there if it is absent.

```bash
python3 scripts/prepare-desktop-install.py prepare \
    --unixnu "$UNIXNU" --darwinboot "$DARWINBOOT" --ipsw official --cache "$CACHE" \
    --pagani-drivers "$PAGANI_DRIVERS" --keystore "$KEYSTORE" --touch-firmware "$TOUCH_FIRMWARE" \
    --ram-data "$RAM_DATA" --userdata-bytes "$USERDATA_BYTES" --private-key "$OWNER_KEY" \
    --output "$INSTALL"
```

Both commands accept a local 21H461 IPSW path in place of `official`. The Linux step signs the
two pinned OS images locally, makes `userdata.ext4` with the four paths used by the desktop
kernel under `/ipados-test`, and reads all four back to verify their hashes. The files are
written with allocated blocks so the kernel's pinned lwext4 reader can read their zero-filled regions. It verifies the
APFS UUID in the Data seed and creates the device ADT using the hash-pinned OS volume UUID.
`$INSTALL` contains the image and the inputs used by the boot-image build below.

## Desktop candidate from local inputs

Run from the repository root in Linux or WSL with Python 3.12+. Use a native Linux filesystem for
the XNU and EDK2 build directories. Set up the UniXNU Linux toolchain using
`scripts/linux/setup-toolchain.py` in the UniXNU checkout at `c1ecc5b74c9dc4ced13bcfbd81a2c3998025a5e5`.
Set `UNIXNU_TOOLCHAIN` if installed outside `/opt/unixnu-linux`, and put its `llvm/bin` on `PATH`.
For UEFI use the pinned checkouts from the [UEFI input table](#build-the-uefi-prefix), initialise
their submodules, compile BaseTools and export `EDK_TOOLS_PATH`. Install the firmware project's
Python requirements and `uefi_firmware` in the UEFI interpreter. Set `CLANG_BIN` to the directory
containing the UEFI toolchain's `clang`, `llvm-lib` and `lld-link`, with a trailing slash. The
Linux build was tested with LLVM 18 for UEFI. Use a disposable UEFI checkout,
since the build applies the board patches and stages files under `Binaries/erhai`.

Download `erhai-s9-metal-userspace-arm64-ios17` from a successful
[S9 userspace workflow](https://github.com/linux0922/UniXNU-erhai/actions/workflows/erhai-s9-userspace.yml)
run and unpack the inner `erhai-s9-userspace.tgz` so `$GPU_ARTIFACT` contains
`SHA256SUMS` and `NativeAdrenoMetal.bundle`. The packing stage checks all artifact files and the
4 KiB CodeDirectory hashes. It appends the two plugin identities to the original trust bundle.

```bash
python3 tools/build all --standard-permissions \
    --ipsw official --ipsw-out "$BUILD/ipsw" \
    --build-xnu --xnu-out "$BUILD/xnu" --install-inputs "$INSTALL" \
    --unixnu "$UNIXNU" \
    --gpu-artifact "$GPU_ARTIFACT" --gpu-out "$BUILD/gpu" \
    --uefi "$UEFI" --darwinboot-u "$DARWINBOOT" --uefi-python "$UEFI_PYTHON" \
    --stock-uefi "$STOCK_UEFI" --iomem "$IOMEM" --setup-boot "$SETUP_BOOT" \
    --dtb-out "$BUILD/dtb" --uefi-work "$BUILD/uefi" \
    --work "$BUILD/inputs" --a830-out "$BUILD/a830/libErhaiS9Metal639.a" \
    --display-out "$BUILD/display/libErhaiPresentDisplay.late.a" \
    --toml-out "$BUILD/unixnu.toml" \
    --out "$BUILD/erhai-desktop-candidate.img"
```

The build checks the installation hashes before compiling and configures XNU with the Data
UUID from the same run. To supply each part manually, replace `--install-inputs "$INSTALL"` with
`--prepare-abi --data-volume-uuid "$DATA_VOLUME_UUID" --usb-source-inputs "$USB_INPUTS"`
and `--data "$DATA_SEED" --adt "$ADT"`.

`--ipsw` also accepts a local 21H461 restore file. `$STOCK_UEFI` is your exact OPD2413
`uefi_a.img`. The command uses the Pagani DXE template in the UEFI submodule and verifies all
46 extracted stock modules. `$IOMEM` and `$SETUP_BOOT` are the device memory map and the pinned
setup kernel image. Keep device IDs and private keys local.

This command selects standard sandbox permissions for the public GPU artifact. The
packaging and structural checks are offline. Verify the desktop, touch, brightness and GPU output
on the OPD2413 before promoting a candidate to a hardware-tested profile. Use the `ipsw`, `xnu`,
`abi`, `gpu` and `uefi` stages to run those steps individually. For a prepared source build tree,
use the manual inputs above with `--tree "$BUILD/xnu/erhai/tree" --skip tree`.
For a rebuilt firmware volume from an earlier run, use `--fd`, `--skip uefi` and omit `--stock-uefi`.

## Inputs only you can supply

Git in this repository cannot carry these. A build must stop and name the missing one instead of guessing.

1. **iPadOS 17.7.11 (21H461) IPSW** from Apple. The first-install commands turn it into signed local-UFS
   inputs and the APFS RAM Data seed.
2. **`unique-chip-id`** (a 16-hex-digit per-unit value). `board.toml` marks it `required`; the kernel hangs in
   `gethostuuid()` without it. Never commit it.
3. **The root volume UUID** for `chosen/root-matching`. The first-install command fills this from
   the pinned 21H461 OS volume when it generates the ADT.
4. **A macOS host** for `scripts/build-erhai-s9-userspace.py` (Metal plugin + Turnip, signed for iOS). Linux
   cannot produce this artifact. `.github/workflows/erhai-s9-userspace.yml` runs the same script on `macos-15`
   and uploads the bundle, so a fork of this repository can produce it without owning a Mac.
5. **An unlocked bootloader** on an OPD2413.

## Lane A — hermetic

```bash
python3 scripts/test-upstream.py
TREE=$(./unixnu --prepare)          # patched cache of UniXNU at upstream.rev
python3 "$TREE/scripts/test-kernel-source.py"
UNIXNU_UNIQUE_CHIP_ID=... python3 "$TREE/unixnu" build kernel
```

`.github/workflows/xnu.yml` runs exactly this on `macos-15` and uploads the kernel payload;
`.github/workflows/erhai-s9-userspace.yml` builds the Metal/Turnip bundle on `macos-15`. Use these two when you
only need an artifact.

**Known gap.** The drivers in `drivers/Adreno830/` and `drivers/NativeMobileDisplay/` are compiled today by the
developer lane, not by `board.toml`. Until they are listed as components, lane A produces a kernel without GPU,
backlight, NGP hand-off, UEFI-local-storage or Wi-Fi. Track this as the first integration task.

## Lane B — developer (current image pipeline)

```bash
python3 scripts/fetch-inputs.py --work work/inputs   # pinned baseline tree + A830 reference
python3 scripts/build-image.py --help                # one command: build, prelink, package, hash
```

Host layout the scripts in `scripts/dev/` assume. Copy them to these paths or set the environment variables.

| Path | What it is |
| --- | --- |
| `$HOME/unixnu-pinned/out/erhai/tree` | prepared UniXNU tree (`./unixnu --prepare` from this repo) |
| `$HOME/erhai-ram-recovery-v2/recovery-local-ufs-touch-nt36536-hid-early-auto` | base image container: UEFI + FAT skeleton + DTB + ADT + Data + trust + a kernel known to boot |
| `$HOME/erhai-a830-s0` | optional: a prebuilt A830 home. `tools/build` no longer needs it — it uses `baseline/a830` and `work/inputs/smmu4k` instead — but a full one is still accepted with `--a830-source` |
| `/opt/unixnu-linux/llvm/bin/clang-24` | LLVM that can target `arm64-apple-ios17.0` |

Shortest path — one command does the four steps below:

```bash
python3 scripts/build-image.py \
    --base <base.img> \
    --out out/repro.img \
    --tree "$HOME/unixnu-pinned/out/erhai/tree" \
    --a830-home "$HOME/erhai-a830-s0" \
    --reference <pagani-a830-reference> \
    --display-archive <libErhaiPresentDisplay.late.a>
```

Or step by step:

```bash
# 1) display archive (NativeMobileDisplay + backlight + NGP presenter)
python3 scripts/dev/build-presenter.py ...        # see --help; writes libErhaiPresentDisplay.late.a

# 2) kernel: A830 driver objects + display archive + XNU relink + prelink
ERHAI_A830_SOURCE=$PWD/drivers/Adreno830 \
ERHAI_TREE=$HOME/unixnu-pinned/out/erhai/tree \
ERHAI_A830_HOME=$HOME/erhai-a830-s0 \
ERHAI_DISPLAY_ARCHIVE=<archive built in step 1> \
  bash scripts/dev/build-erhai-smp8-s9.sh --auto-s9 --s9-readback \
    --gpu-addon-reader <GpuAddonReader.o> \
    --gpu-addon-install --early-touch --s9-register-before-launchd
# <GpuAddonReader.o> is built by: scripts/dev/build-addon-reader.py --tree $ERHAI_TREE --out <path>

# 3) swap the kernel into the base image (addon/trust/ADT/Data untouched)
python3 scripts/dev/pack-kernel.py --base <base.img> --kernel <build>/kernel.compressed --output out/xxx.img

# 4) verify before booting
python3 tools/verify_image.py <base.img> out/xxx.img
sha256sum out/xxx.img
```

The display archive must be built from **the same sources** as the kernel. Mixing a new kernel with an older
`libErhaiPresentDisplay.late.a` produces images that boot but show nothing new (or boot dark) — the archive carries
the display, presenter and backlight code. `tools/build display` builds it from these sources.

`--auto-s9 --s9-readback` alone is the **diagnostic** profile: it runs the S9 self-test but never installs the GPU
addon, so `backboardd` has no Metal device (`GPU submit=0 open=0`) while display, touch and backlight still work.
Add `--gpu-addon-reader` + `--gpu-addon-install` + `--early-touch` + `--s9-register-before-launchd` for the desktop
profile. `scripts/build-image.py` defaults to the desktop profile; `GpuAddonReader.o` is compiled from
`drivers/Adreno830/GpuAddonReader.cpp` unless `--reader` names one.

Boot arguments live in `/EFI/UniXNU/unixnu.toml` inside the image; change them with `tools/add_args.py` /
`tools/flip_args.py` instead of rebuilding. The current profile is `cpus=8 sheng-smp=1 sheng-gpu-handoff=1
sheng-gpu-desktop-metal=1 sheng-fb-gpu=1 sheng-backlight=1 sheng-tu-debug=sysmem,nocb
sheng-dpu-pat=50462721`.

## Boot and verify

```bash
fastboot getvar product          # prints `sun` on this board; unlocked must be yes
fastboot boot out/xxx.img        # temporary boot; never `flash`
```

Read the screen lines named in `docs/STATUS.md`. A frame counter that does not advance, or `retired<=5` with
`HID=0`, means the session failed — reboot to Android (hold power ~15 s) and retry once before reporting.

## Known failure modes

| Symptom | Meaning |
| --- | --- |
| Logo stuck, `retired=4~5`, `HID=0`, `timeout≈submit` | GPU fence timeout. Intermittent; the same image usually boots on a retry. |
| Stuck at `ROOT early touch HID start`, `ESR_EL1=0x96000005` | `erhai-usb-diag=1` hit a null pointer in `AppleUSBXDCI`. Do not enable it on 8-core images. |
| Stuck at `RAM RECOVERY 2 - expanding verified kernel` | `publishCalibration()` path; reverted, do not re-add. |
