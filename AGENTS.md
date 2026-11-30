# AGENTS.md

You are building a bootable RAM image for **OnePlus Pad 2 Pro OPD2413** (`erhai`, SM8750 / Adreno 830) that runs
iPadOS **17.7.11 (21H461)**. Read `docs/BUILD.md` before the first command. The USB profile in `README.md` is an
older, narrower configuration; the local-UFS + GPU lane is described in `docs/BUILD.md` and `docs/STATUS.md`.

## Hard rules

1. **Only `fastboot boot`.** Never `fastboot flash`, `erase`, `format`, `set_active`, or write a partition. Never
   touch `tz`, `hyp`, `xbl`, `abl`, `boot`, `init_boot`, `vendor_boot`.
2. **Ask the user before every reboot** into fastboot and before every device session. One session at a time.
3. **Keep proprietary payloads out of git**: IPSW contents, `OS`/`SystemOS` volumes, RAM Data seeds, signing
   keys, `unique-chip-id`, device identifiers. They are inputs, not sources.
4. **Stop on the first missing input and name it.** Do not substitute a similar volume, a stale base image, or a
   guessed chip id. Do not "fix" a build failure by disabling a check.
5. Record for every image: SHA-256, which host artifacts produced it, and the screen lines actually observed.

## Order of work

1. `python3 scripts/doctor.py --ipsw <path>` — reports which toolchain, host trees and inputs are present. If
   anything is missing, report the list to the user and stop.
2. Build or locate, in this order: UEFI → DTB → ADT (`scripts/make-erhai-adt.py`, `--gpu-addon` when the GPU
   addon must be handed over) → Data seed (`scripts/prepare-ram-data.py` or `scripts/prepare-gpu-ufs.py`) →
   kernel (lane A or B in `docs/BUILD.md`) → Metal addon + owner trust (macOS only) → image.
3. Verify: `python3 tools/verify_image.py <base> <image>` (positional), then `sha256sum`. Kernel, addon and
   trust entries must be the only differences from the base unless the change says otherwise.
4. Boot: `fastboot getvar product` reports `sun` on this board (the SM8750 platform name, not `erhai`), and
   `fastboot getvar unlocked` must be `yes`; then `fastboot boot <image>`.
5. Acceptance: check the lines in `docs/STATUS.md`. A counter that does not advance is a failure, not a pass.
6. Report: image hash, what was tested, what the screen showed, and which of the known failure modes in
   `docs/BUILD.md` matched.

## Where things live

| Path | Contents |
| --- | --- |
| `drivers/Adreno830/` | A830 kernel driver, S0–S10 bring-up, SM8750 platform glue (RPMh, PCIe/Wi-Fi power), host tests |
| `drivers/NativeMobileDisplay/` | display driver, NGP hand-off presenter, backlight service, Wi-Fi probe |
| `drivers/ErhaiUsbTouch/`, `drivers/BootProgress/` | USB block transport, NT36536 touch, boot diagnostics |
| `tools/` | image/FAT/Mach-O tools, verification, boot-argument editing |
| `scripts/` | board checks, upstream preparation, ADT, Data seed, userspace bundle |
| `scripts/dev/` | developer-lane relink/prelink scripts (host paths, see `docs/BUILD.md`) |

Push changes to `main` or open a pull request against it. Publish source, scripts, hashes and redacted test
evidence; keep payloads and identifiers in the local workspace.
