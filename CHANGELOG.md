# Changelog

Not every commit — the changes a user of this repository would notice.

## 2026-12-03

**A container can be assembled without owning a bootable image.**

- `tools/build container --skeleton baseline/container/fat16-140m.bin.gz` keeps every directory entry
  and long-filename record of the 140 MiB FAT16 volume, with all seven files at zero bytes. The donor
  is now optional; what a build still owes is the firmware, the DTB and the payloads.
- `baseline/container/bootshim-480.bin` is the 480-byte stub that precedes the firmware volume. It
  records the volume size it was linked for at `0x1c0`, and the assembler refuses an `--fd` whose size
  disagrees instead of producing an image that loads and then reads past the firmware.
- `tools/build image` without `--base` compiles the kernel and writes it as a payload; `tools/build all`
  chains that with the container stage when `--addon`, `--trust`, `--data`, `--adt` and `--toml` are
  given. With `--base` both behave as before.
- `scripts/dev/make-container-skeleton.py` regenerates the skeleton from any image this project
  produced and refuses to write one that still has a file with a size or a cluster.

Assembling the current image's own parts into the skeleton reproduces it part for part — six payloads
identical, DTB identical, boot arguments identical, `structural checks passed` — and two runs give
the same bytes. Not booted.

**The guest ADT builds here, and `board.toml` says what the hardware was told.**

- `tools/build adt --root-uuid <uuid> --unique-chip-id <serial>` writes the ADT from `board.toml`. Its output
  is 13,528 bytes, the same size and the same node tree as the shipped ADT; only the per-unit chip id and the
  random seed differ.
- Three generator drifts are fixed, each found by comparing with the image instead of trusting the source:
  `artwork-display-gamut` was `P3` where the image has `sRGB` (wrong blue), `chosen/memory-map` was missing the
  `GpuAddon` region (display up, no Metal), and `ephemeral-storage` was emitted for an image that does not carry it.
- `board.toml` had the bring-up values, not the ones that boot: `cpus=1`, `cpu_regs="0"` and a 256 MiB window.
  It now carries `cpus=8`, eight MPIDRs and `0xc0000000`, plus the GPU hand-off arguments — a kernel built from
  the old file would have run one core and passed no `sheng-gpu-*` switch at all.
- `tools/verify-build` compares ADTs by structure, ignoring `random-seed` and `unique-chip-id`, and names what
  actually moved instead of failing on a hash. Its boot-argument comparison now reads only the `args = "…"` line:
  a title with spaces used to be split into arguments that do not exist.

**The loader configuration is generated too.**

- `tools/build toml` writes `unixnu.toml` from `board.toml`'s boot arguments plus the restart/power-off entries.
  The 42 arguments compare equal to the shipped image's, one by one; the file is 1,289 bytes against the image's
  1,321 because the menu title is shorter, not because an argument is missing.
- An image assembled from the repository's own skeleton, its own ADT and its own `unixnu.toml` now differs from
  the working image only in the per-unit chip id, the random seed and the menu title.

**The from-parts chain ran end to end on Linux.**

Nothing but the repository and the pinned trees, no image to start from and no device: `inputs` 3.8 s, `a830`
16.7 s (53 members), `display` 1.9 s (4 members), `image` without `--base` 25.9 s (7,233,413-byte payload),
`adt` + `toml` 0.4 s, `container --skeleton` 4 s — a 20,803,584-byte image, `f6fb3e3c…`. `verify-build` against
the working image reports DTB same, ADT same structure, trust/Data/addon same, boot arguments identical, symbols
`backlight 40 / buttons 1 / wifi 55 / addon 3`, `0 removed, 0 added`, `structural checks passed`. Not booted.

Two things that run this way and were not obvious from the source: the link consumes the archive copied into the
build directory plus a 528-byte UFS stub and five Wi-Fi members the kernel build recompiles, and the payload comes
out 7,208 bytes larger than the working image's because it is a different build of the same sources.

**`GpuAddonReader.o` is compiled here now.**

The object that hands the addon's physical range to the driver was listed as a prebuilt input with no source. The
source exists — 20 lines in `drivers/Adreno830/GpuAddonReader.cpp` — and what made it look unbuildable is that it
includes the Kernel framework's **C++** headers instead of the kernel's own C headers, so it could not join the
archive build. `scripts/dev/build-addon-reader.py` compiles it with that include set (Kernel framework
`PrivateHeaders`, the storage ABI headers, corecrypto), and `tools/build image` runs it when `--reader` is absent.
At `-O2` its undefined symbols match the old object exactly — seven, and no `memmove`.

Checked on the build VM: a kernel built with no reader file at all assembles into an image that passes
`structural checks passed` with `gpu addon 3` and `0 removed, 0 added`.

## 2026-12-02

**One command builds the kernel and the image.**

- `tools/build` is the entry point: `doctor`, `inputs`, `tree`, `a830`, `container`, `image`, `verify`, `all`.
- `tools/build a830` compiles `libErhaiS9Metal639.a` from `drivers/Adreno830` plus the two `kits/` trees;
  four members whose source does not exist anywhere are taken from `baseline/prebuilt/` and named there.
- `tools/build image` compiles the kernel, swaps it into a base image, then runs `tools/verify-build` on the result.
- `tools/build container` assembles an image from individual parts, keeping a donor's volume structure and
  hash-checking every replacement before writing.
- `tools/verify-build` gives an offline verdict: six payloads, DTB, boot arguments, kernel symbols, plus a
  symbol diff against a reference image.

**A prebuilt member turned out to have source.** `NativeAdrenoMemory::importSurface` lives in
`scripts/dev/erhai-a830-import.inc` and is appended to the memory unit at build time; the archive build now composes
the same fragments (also for `Adreno830Start.cpp`) instead of shipping a compiled copy. `tools/compare-archive` is what
made the gap visible: 44 of 51 shared members were interface-identical, and the archive's start unit was missing ten
functions the vendor member had.

**verify-build reads the device tree instead of only hashing it.** A DTB that differs now prints the
`/reserved-memory` entries that were added, removed or moved, and a lost reservation fails the run — previously a
missing `splash_region` looked like "dtb differs" with no indication of what was lost. Without a reference image it
still reports the entry count and whether the splash reservation is present.

**The DTB the image carries is reproducible again.** `prepare-erhai-dtb.py --splash` adds
`/reserved-memory/splash_region` (`0xfc800000` + `0x2b00000`, the GOP framebuffer) as the first child of
`/reserved-memory`, and the result matches the DTB in the shipped image byte for byte (`3e9a29d8…`). Without it the OS
is free to allocate over the splash framebuffer; `tools/build dtb` now emits both that file and the plain one the
firmware build expects.

**The firmware prefix builds on Linux.** `tools/build uefi` compiles the EDK2 volume (2,785,280 bytes, `_FVH` at 40)
once the toolchain is in place: a venv with the pytool packages, `nasm`, a compiled `Mu_Basecore/BaseTools` and
`EDK_TOOLS_PATH`. `tools/build container --fd` then puts it into an image, prepending the donor's 480-byte arm64 boot
stub — the EDK2 build emits the volume alone, and a bare volume dropped in as `--prefix` produces an image the loader
cannot read. The result is a rebuild, not a reproduction: 17% of the volume's bytes differ from the shipped one.

**The display archive is built from source as well.** Four members: three compiled here
(`NativeLegacyDisplay`, `NativeGOPPresenter`, the display probe) and `original-bindings.o` assembled from the `.set`
aliases the prepared tree already carries. Against the vendor archive, three members are identical and the fourth
only references four symbols the vendor member did not need. `tools/build display` runs it; `tools/build image` picks
the result up on its own. `ErhaiFullGop.h`, previously force-included from a path in one home directory, is now in the
repository.

**The archive's duplicate RPMh copy is isolated, like the vendor's.** The tree's RPMh unit is linked next to the
archive, so the archive's own copy is renamed with the `_ErhaiA830` prefix — 26 symbols, definitions and references.
The kernel then carries both, 22 prefixed and 28 plain, which is what the vendor image that reached the desktop
carries. `tools/compare-archive` now compares prefixed names as the names they isolate, so the remaining differences
are real ones: 49 of 51 shared members identical, 2 with source drift.

**The kernel builds from a fresh clone again.** Three separate gaps had to be closed: `--erhai-buttons` was never
passed, the PCIe/Wi-Fi platform units were not compiled, and even when compiled they were not copied into the archive.

**Reproducibility, explained rather than chased.** Two builds from the same inputs differ in 12 bytes of `__LINKEDIT` —
relocation entries whose symbol index shifted. Code, data and all 52,232 symbols are identical; `tools/compare-kernel`
proves it.

**CI** now compiles every script, runs `doctor`, and checks the archive manifest on each push.

**Documents match the code again.** `STATUS.md` is reordered so the current state comes first and the superseded
"the archive cannot be built" section is gone; `AGENTS.md`, `BUILD.md` and `README.md` all point at `tools/build`
instead of the individual scripts.

## 2026-12-01

- Synced the Wi-Fi/PCIe/backlight work: `ErhaiPcie`, `ErhaiPcieGcc`, `ErhaiQmpV7`, `ErhaiWifi`, `ErhaiWifiMmio`,
  `ErhaiWifiRailVote`, and the display-side SN4/SPMI diagnostics.
- `baseline/` carries the device-tree delta that had never been committed anywhere, pinned to upstream revisions;
  `scripts/fetch-inputs.py` materialises it plus the A830 reference from codeload.
- `tools/check-a830` compares an archive with the manifest of the snapshot it came from.

## 2026-11-30

- `drivers/Adreno830` and `drivers/NativeMobileDisplay` enter the repository with the design notes in `docs/STATUS.md`.
- An image whose kernel is built here boots to the desktop with the GPU engaged and the brightness slider working.
  The first attempt failed because the diagnostic profile never installs the GPU addon; the desktop profile does.
- `docs/INSTALL.md` describes booting by `fastboot boot` and the three ways it fails.
