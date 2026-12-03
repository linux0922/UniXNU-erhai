# Container parts that are structure, not content

Two files here let `tools/build container` assemble an image without a donor image. Between them
they carry no kernel, no addon, no trust cache and nothing from Apple: a volume that is empty and a
stub that only knows how to load a firmware volume.

## `fat16-140m.bin.gz` — the empty volume (143 KB compressed, 140 MiB raw)

The 140 MiB FAT16 volume every Erhai image carries at its end, with the geometry, the volume label,
the root and subdirectories and every long-filename record kept, and every file truncated to zero
bytes with no cluster chain. Mounting it lists:

```
RAMREC2              (volume label)
EFI/UniXNU/unixnu.toml
EFI/UniXNU/Payloads/kernel.macho
EFI/UniXNU/Payloads/kernel.macho.adt
EFI/UniXNU/Payloads/kernel.macho.trustcache
EFI/UniXNU/Payloads/data.dbrdisk
EFI/UniXNU/Payloads/kernel.macho.gpuaddon
```

Regenerate it from any image this project produced:

```bash
scripts/dev/make-container-skeleton.py --donor out/erhai.img \
    --out baseline/container/fat16-140m.bin.gz
```

The script refuses if a file still has a size or a cluster after the rewrite, so a broken skeleton
cannot be committed quietly. Assembling twice from the same parts gives the same bytes
(`sha256 13b1e198…`), because allocation is first-fit and the payload order is fixed.

## `bootshim-480.bin` — the 480-byte boot stub

The arm64 stub in front of the firmware volume: `_FVH` sits at offset 40 of the volume, which starts
at offset 480 of the image. It is built from `BootShim/BootShim.S`, patched into the EDK2 checkout by
`patches/uefi-erhai.patch`, and it records two things that matter here:

| offset | value | meaning |
| --- | --- | --- |
| `0x1c0` | `0x2a8000` | the firmware volume size this stub was linked for |
| `0x1d8` | `ARUNXINU` | the source tree's own marker, not an Apple one |

`assemble-container.py` checks the first against the `--fd` it is given and stops if they disagree: a
stub built for another volume still loads, then reads past the firmware and leaves a black screen
with nothing on it to explain why. Rebuild the stub only together with a firmware volume whose size
matches, and update this file in the same commit.
