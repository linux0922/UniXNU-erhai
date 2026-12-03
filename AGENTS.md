# AGENTS.md

You are building a bootable RAM image for **OnePlus Pad 2 Pro OPD2413** (`erhai`, SM8750 / Adreno 830) that runs
iPadOS **17.7.11 (21H461)**. Read `docs/BUILD.md` before the first command, and `docs/STATUS.md` for what is actually
verified on hardware. The USB profile in `README.md` is an older, narrower configuration; the local-UFS + GPU lane is
the one in `docs/BUILD.md`.

## Hard rules

1. **Only `fastboot boot`.** Never `fastboot flash`, `erase`, `format`, `set_active`, or write a partition. Never
   touch `tz`, `hyp`, `xbl`, `abl`, `boot`, `init_boot`, `vendor_boot`.
2. **Ask the user before every reboot** into fastboot and before every device session. One session at a time.
3. **Keep proprietary payloads out of git**: IPSW contents, `OS`/`SystemOS` volumes, RAM Data seeds, signing
   keys, `unique-chip-id`, device identifiers. They are inputs, not sources.
4. **Stop on the first missing input and name it.** Do not substitute a similar volume, a stale base image, or a
   guessed chip id. Do not "fix" a build failure by disabling a check.
5. Record for every image: image hash, kernel hash, the `inputs` digest printed by the build, and the screen lines
   actually observed.
6. **Never claim a boot you did not see.** A successful build, a passing `verify-build` and a full symbol table are all
   compatible with a black screen.

## Order of work

1. `tools/build doctor` — reports what this host has and what is missing, and names the missing items. If something is
   missing, report the list and stop.
2. `tools/build inputs` — materialises the pinned baseline tree and the A830 reference from `baseline/PIN`.
3. `tools/build tree` — prepares the UniXNU checkout (once; slow). The `a830` stage does **not** use this tree: it
   compiles from the board tree (`<a830-source>/tree`), which has `drivers/AdrenoMetal` and the matching `ArmSmmu4K`
   kit. Passing the prepared tree there makes every `ArmSmmu4K*` symbol read as undeclared.
4. `tools/build a830` — compiles `libErhaiS9Metal639.a`: 49 members from source, one generated, three from
   `baseline/prebuilt/`. The build prints which members it substituted, and `baseline/prebuilt/README.md` says why each
   is there and what removes it.
5. `tools/build display --darwinboot <DarwinBootPkg/Driver>` — compiles the display archive. The ABI bindings are the
   prepared tree's audit output; the audit itself needs the original kernelcache.
6. `tools/build dtb --setup-boot <image>` — produces both DTB artefacts. The firmware build takes the plain one
   (`9201ea6c…`); the image takes the one with `/reserved-memory/splash_region` (`3e9a29d8…`), or the OS may allocate
   over the GOP framebuffer.
7. `tools/build adt --root-uuid <uuid> --unique-chip-id <serial>` — writes the guest ADT from `board.toml`
   (8 MPIDRs, 3 GiB window, sRGB, `GpuAddon` region). Both arguments are per-unit: the chip serial comes from
   `adb shell getprop ro.boot.chipecid`, the UUID from `prepare-gpu-ufs.py`. `verify-build` compares ADTs by
   structure, so a builder's own ADT is not a diff.
   `tools/build toml` writes `unixnu.toml` from `board.toml`; its 42 arguments compare equal to the shipped one.
7. `tools/build uefi --uefi <EDK2> --unixnu-dir <UniXNU> --darwinboot-u <DarwinBoot> --dtb <dtb> --iomem <dump>` —
   builds the firmware volume. It needs `EDK_TOOLS_PATH`, nasm and the pytool packages; `tools/build doctor` lists them.
8. `tools/build image --base <image> --against <baseline.img>` —
   compiles the driver objects, relinks, prelinks, swaps the kernel, and runs `tools/verify-build` on the result.
   Both archives are picked up automatically if the earlier stages built them, and `GpuAddonReader.o` is
   compiled from `drivers/Adreno830/GpuAddonReader.cpp` unless `--reader` names one. `tools/build all` chains
   2–7 and reports the stages it skipped. `--skip inputs,tree` resumes from a prepared tree.
   A rebuilt firmware volume goes in with `tools/build container --fd <volume>`: the EDK2 build emits the volume
   alone, and the image prefix is a 480-byte boot stub followed by that volume. The stub comes from the donor or
   from `baseline/container/bootshim-480.bin`, and its recorded volume size must match.
   With no image to start from, run `tools/build image` without `--base` (it writes the kernel payload) and
   `tools/build container --skeleton baseline/container/fat16-140m.bin.gz --fd <volume> --dtb <splash dtb>
   --kernel <payload> --adt <adt> --trust <trust> --data <data> --addon <addon> --toml <unixnu.toml>`;
   `tools/build all` chains the two when those parts are given instead of `--base` (the ADT and the loader
   configuration are generated when `--root-uuid` and `--unique-chip-id` are set).
6. Read the verdict. `FAIL` means do not copy the image to a device: a dropped boot argument, a changed payload or
   missing symbols. `NOTE ... changed on purpose?` is a decision for the user, not for you.
9. Optional, before any device session: `tools/verify_image.py <base> <image>` confirms only the kernel entry differs.
10. Boot: `fastboot getvar product` reports `sun` on this board (the SM8750 platform name, not `erhai`), and
   `fastboot getvar unlocked` must be `yes`; then `fastboot boot <image>`.
11. Acceptance: the lines in `docs/STATUS.md`. A counter that does not advance is a failure, not a pass.
12. Report: image hash, what was tested, what the screen showed, and which known failure mode in `docs/BUILD.md`
    matched.

## Comparing builds

Do not compare images by `sha256` and conclude anything. The link is not byte-reproducible: two builds from identical
inputs differ in 12 bytes inside `__LINKEDIT` (symbol numbering), with identical sections and symbols. Use:

| Question | Tool |
| --- | --- |
| Are these two kernels the same code? | `tools/compare-kernel a.macho b.macho` |
| Did this build consume different inputs? | the `inputs` digest both builds print |
| Is this archive from the sources I have? | `tools/check-a830 --archive <a>` |
| Does the rebuilt archive mean the same as the vendor one? | `tools/compare-archive ours.a vendor.a` |
| Did my image change something it should not? | `tools/verify-build IMG --against baseline.img` |
| What is inside this image? | `tools/inspect-image IMG` |

## Where things live

| Path | Contents |
| --- | --- |
| `drivers/Adreno830/` | A830 kernel driver, S0–S10 bring-up, SM8750 platform glue (RPMh, PCIe/Wi-Fi power), host tests |
| `drivers/NativeMobileDisplay/` | display driver, NGP hand-off presenter, backlight service, Wi-Fi probe |
| `drivers/ErhaiUsbTouch/`, `drivers/BootProgress/` | USB block transport, NT36536 touch, boot diagnostics |
| `baseline/` | the device-tree delta the build compiles, pinned by `PIN`; `prebuilt/` holds the four members that cannot be compiled here |
| `tools/` | `build` entry point, image/FAT/Mach-O tools, verification, boot-argument editing |
| `scripts/` | board checks, upstream preparation, ADT, Data seed, userspace bundle |
| `scripts/dev/` | developer-lane relink/prelink, archive build, container assembly |

Push changes to `main` or open a pull request against it. Publish source, scripts, hashes and redacted test evidence;
keep payloads and identifiers in the local workspace.
