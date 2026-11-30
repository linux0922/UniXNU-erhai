# tools

Standalone helpers used while building and checking images. Pure Python 3, no third-party packages, no network.

| Tool | Purpose |
| --- | --- |
| `fatimg.py` | read/write the FAT volume inside an Erhai boot image (imported by the others) |
| `macho.py` | Mach-O parsing and minimal ARM64 disassembly |
| `verify_image.py` | compare a candidate image with its base: prefix, DTB, per-entry hashes, kernel byte diff |
| `list_img.py` | list the FAT entries and their sizes |
| `add_args.py` | append boot arguments to `/EFI/UniXNU/unixnu.toml` (may change file length) |
| `flip_args.py` | flip an existing `key=0/1` argument in place |
| `addon_info.py` | report the GPU addon inside an image: size, magic, plugin markers |
| `archive_info.py` | compare the section lists of two `.o`/`.a` archives (catches a missing `__mod_init_func` strip) |
| `patch_overlay8.py` | the three-instruction overlay patch with self-check |
| `patch_gamut.py` | set the ADT `artwork-display-gamut` value (P3 vs sRGB changes the surface format) |
| `dtb_dump.py` | print nodes of the DTB embedded in an image |
| `bpb.py`, `sym.py`, `strip_sw.py`, `check-wifi-inputs.py` | boot-parameter block, symbol lookup, diagnostic-line stripping, Wi-Fi input/DTS cross-check |

Typical use:

```bash
python3 tools/list_img.py image.img
python3 tools/add_args.py base.img out.img sheng-fb-page=1
python3 tools/verify_image.py --base base.img --candidate out.img
```
