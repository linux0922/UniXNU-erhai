#!/usr/bin/env python3
"""Assemble a boot image from named parts.

Two ways in, and the difference is what you have on disk:

  --donor base.img      keep that image's volume structure and every part you do not replace
  --skeleton file.gz    same volume structure from `baseline/container/fat16-140m.bin.gz`: the
                        directory names and geometry, with every file empty. This is what lets a
                        first-time builder assemble an image without already owning one that boots.

The container has six payloads (kernel, ADT, trust cache, Data seed, GPU addon, unixnu.toml) plus a
UEFI prefix and a DTB outside the FAT. Rebuilding the FAT32 volume from nothing would mean writing
long-filename entries by hand, so both paths carry the same directory structure byte for byte and
only rewrite payload contents, which is what actually changes between builds.

    scripts/dev/assemble-container.py --skeleton baseline/container/fat16-140m.bin.gz \\
        --fd Build/erhaiPkg/DEBUG_CLANGPDB/FV/SILICIUM_UEFI.fd --dtb erhai-splash.dtb \\
        --kernel kernel.compressed --adt kernel.macho.adt --trust kernel.macho.trustcache \\
        --data data.dbrdisk --addon kernel.macho.gpuaddon --toml unixnu.toml --out out.img

Anything not passed is carried over from the donor. A skeleton has nothing to carry, so it needs
the firmware, the DTB and every payload named explicitly. The result is structurally verified
before it is written, because a boot image that is wrong is not obvious until it is on hardware.
"""
import argparse
import gzip
import hashlib
import struct
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "tools"))
from fatimg import Fat, unpack, pack  # noqa: E402

PAYLOADS = "/EFI/UniXNU/Payloads"
FAT_BYTES = 140 * 1024 ** 2
FV_SIGNATURE = b"_FVH"
DEFAULT_SHIM = REPO / "baseline/container/bootshim-480.bin"
# BootShim records the volume size it was linked for in its own header; a shim built for a
# different volume still loads, then reads past the firmware and the result is a black screen
# with nothing on it to explain why.
SHIM_SIZE_FIELD = 0x1C0


def android_header() -> bytes:
    """The 4096-byte header the loader reads: magic, kernel size, and 1584 at offset 20.

    Nothing else in this board's header is set - no name, no cmdline, no id. The reference images
    carry zeroes there, so writing anything else would be a difference this build has no reason
    to introduce. `pack` fills in the kernel size.
    """
    header = bytearray(4096)
    header[0:8] = b"ANDROID!"
    struct.pack_into("<I", header, 20, 1584)
    # Two fields the loader reads and a zero-filled header does not carry. Both were found by diffing
    # this header against the one inside the image that reaches the desktop; without them ABL answers
    # "Failed to load/authenticate boot image: Bad Buffer Size" and never gets as far as the kernel,
    # whatever the payload or its compressed size.
    struct.pack_into("<I", header, 40, 4)        # header revision
    struct.pack_into("<I", header, 1580, 4096)   # page size
    return bytes(header)


def split_prefix(prefix: bytes):
    marker = prefix.find(FV_SIGNATURE)
    if marker < 40:
        raise SystemExit("the prefix has no firmware volume header")
    return prefix[:marker - 40], prefix[marker - 40:]


def join_shim(shim: bytes, volume: bytes) -> bytes:
    if volume[40:44] != FV_SIGNATURE:
        raise SystemExit("--fd is not a firmware volume: no _FVH at offset 40")
    declared, = struct.unpack_from("<I", shim, SHIM_SIZE_FIELD)
    if declared != len(volume):
        raise SystemExit(f"the {len(shim)}-byte boot stub was linked for a {declared}-byte volume, "
                         f"but this one is {len(volume)} bytes")
    return shim + volume


def load_parts(volume):
    parts = {}
    for name in ("kernel.macho", "kernel.macho.adt", "kernel.macho.trustcache",
                 "data.dbrdisk", "kernel.macho.gpuaddon"):
        parts[name] = volume.read(f"{PAYLOADS}/{name}")
    parts["unixnu.toml"] = volume.read("/EFI/UniXNU/unixnu.toml")
    return parts


def main():
    parser = argparse.ArgumentParser()
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--donor", type=Path, help="image whose structure and unused parts are kept")
    source.add_argument("--skeleton", type=Path,
                        help="gzipped empty volume (baseline/container/fat16-140m.bin.gz)")
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--kernel", type=Path)
    parser.add_argument("--adt", type=Path)
    parser.add_argument("--trust", type=Path)
    parser.add_argument("--data", type=Path)
    parser.add_argument("--addon", type=Path)
    parser.add_argument("--toml", type=Path)
    parser.add_argument("--prefix", type=Path,
                        help="whole UEFI payload, boot shim included (default: the donor's)")
    parser.add_argument("--fd", type=Path,
                        help="raw firmware volume; wrapped with a boot stub")
    parser.add_argument("--shim", type=Path, default=DEFAULT_SHIM,
                        help=f"boot stub for --fd without a donor (default: {DEFAULT_SHIM.name})")
    parser.add_argument("--header", type=Path, help="4096-byte loader header (default: generated)")
    parser.add_argument("--dtb", type=Path, help="DTB outside the FAT (default: the donor's)")
    args = parser.parse_args()

    if args.prefix and args.fd:
        raise SystemExit("give --prefix or --fd, not both")

    if args.donor:
        raw = args.donor.read_bytes()
        prefix, fat, dtb = unpack(raw)
        header = raw[:4096]
        donor_parts = True
    else:
        fat = gzip.decompress(args.skeleton.read_bytes())
        if len(fat) != FAT_BYTES:
            raise SystemExit(f"{args.skeleton} holds a {len(fat)}-byte volume; the loader expects "
                             f"{FAT_BYTES}")
        prefix, dtb, header, donor_parts = None, None, android_header(), False
        if args.header:
            header = args.header.read_bytes()
            if len(header) != 4096:
                raise SystemExit(f"--header is {len(header)} bytes; the loader reads 4096")

    volume = Fat(fat)
    before = load_parts(volume)  # the skeleton lists the same names with nothing in them

    replacements = {
        "kernel.macho": args.kernel, "kernel.macho.adt": args.adt,
        "kernel.macho.trustcache": args.trust, "data.dbrdisk": args.data,
        "kernel.macho.gpuaddon": args.addon, "unixnu.toml": args.toml,
    }
    flags = {"kernel.macho": "kernel", "kernel.macho.adt": "adt",
             "kernel.macho.trustcache": "trust", "data.dbrdisk": "data",
             "kernel.macho.gpuaddon": "addon", "unixnu.toml": "toml"}
    changed = []
    for name, path in replacements.items():
        if path is None:
            if not donor_parts:
                raise SystemExit(f"--{flags[name]} is required with --skeleton: "
                                 f"there is no donor to carry {name}")
            continue
        content = Path(path).read_bytes()
        target = "/EFI/UniXNU/unixnu.toml" if name == "unixnu.toml" else f"{PAYLOADS}/{name}"
        volume.put(target, content)
        changed.append(name)
        print(f"  {name:<28} {len(content):>10}  <- {Path(path).name}")

    # The image's prefix is a 480-byte arm64 boot stub followed by the firmware volume, and the EDK2
    # build emits the volume alone. Concatenating them here is what makes an --fd build bootable;
    # dropping a bare volume in as --prefix produces an image the loader cannot read.
    if args.fd:
        if prefix is not None:
            shim, _ = split_prefix(prefix)
        else:
            shim = Path(args.shim).read_bytes()
        new_prefix = join_shim(shim, Path(args.fd).read_bytes())
        changed.append("prefix")
        print(f"  {'prefix (fd)':<28} {len(new_prefix):>10}  <- {Path(args.fd).name} + {len(shim)}-byte stub")
    elif args.prefix:
        new_prefix = Path(args.prefix).read_bytes()
        if prefix is not None and len(new_prefix) != len(prefix):
            raise SystemExit(f"--prefix is {len(new_prefix)} bytes; the donor's is {len(prefix)}")
        if prefix is None:
            shim, _ = split_prefix(new_prefix)
            join_shim(shim, new_prefix[len(shim):])  # checks the stub matches its volume
        changed.append("prefix")
        print(f"  {'prefix':<28} {len(new_prefix):>10}  <- {Path(args.prefix).name}")
    elif prefix is not None:
        new_prefix = prefix
    else:
        raise SystemExit("--fd or --prefix is required with --skeleton: the skeleton has no firmware")

    if args.dtb:
        new_dtb = Path(args.dtb).read_bytes()
        changed.append("DTB")
        print(f"  {'DTB':<28} {len(new_dtb):>10}  <- {Path(args.dtb).name}")
    elif dtb is not None:
        new_dtb = dtb
    else:
        raise SystemExit("--dtb is required with --skeleton: the skeleton carries no device tree")

    # Verify before writing: the volume must still list the same files with the expected content.
    check = Fat(volume.data)
    after = load_parts(check)
    for name, path in replacements.items():
        if path is None:
            continue
        if hashlib.sha256(after[name]).hexdigest() != hashlib.sha256(Path(path).read_bytes()).hexdigest():
            raise SystemExit(f"round trip mismatch for {name}")
    for name in before:
        if name not in after:
            raise SystemExit(f"{name} disappeared from the volume")

    image = pack(new_prefix, volume.data, new_dtb, header)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(image)
    print(f"\nimage {args.out}  {len(image)} bytes  sha256 {hashlib.sha256(image).hexdigest()}")
    print(f"replaced: {', '.join(changed) if changed else 'nothing'}")
    print("Not booted. Run tools/inspect-image on the result before trusting it.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
