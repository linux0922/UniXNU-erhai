#!/usr/bin/env python3
"""Assemble a boot image from named parts, keeping the donor's volume structure.

The container has six payloads (kernel, ADT, trust cache, Data seed, GPU addon, unixnu.toml) plus
a UEFI prefix and a DTB outside the FAT. Rebuilding the FAT32 volume from nothing would mean
writing long-filename entries by hand; instead this keeps the donor's directory structure and
long-name entries byte for byte and only rewrites the payload contents, which is what actually
changes between builds.

    scripts/dev/assemble-container.py --donor base.img --kernel kernel.compressed \\
        --adt kernel.macho.adt --trust kernel.macho.trustcache --data data.dbrdisk \\
        --addon kernel.macho.gpuaddon --toml unixnu.toml --out out.img

Anything not passed is carried over from the donor. The result is structurally verified against
the donor's file list before it is written, because a boot image that is wrong is not obvious
until it is on hardware.
"""
import argparse
import hashlib
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "tools"))
from fatimg import Fat, unpack, pack  # noqa: E402

PAYLOADS = "/EFI/UniXNU/Payloads"


def load_parts(volume, root):
    parts = {}
    for name in ("kernel.macho", "kernel.macho.adt", "kernel.macho.trustcache",
                 "data.dbrdisk", "kernel.macho.gpuaddon"):
        parts[name] = volume.read(f"{PAYLOADS}/{name}")
    parts["unixnu.toml"] = volume.read("/EFI/UniXNU/unixnu.toml")
    return parts


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--donor", type=Path, required=True, help="image whose structure and unused parts are kept")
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
                        help="raw firmware volume; wrapped with the donor's boot shim")
    parser.add_argument("--dtb", type=Path, help="DTB outside the FAT (default: the donor's)")
    args = parser.parse_args()

    raw = args.donor.read_bytes()
    prefix, fat, dtb = unpack(raw)
    header = raw[:4096]
    volume = Fat(fat)
    before = load_parts(volume, REPO)

    replacements = {
        "kernel.macho": args.kernel, "kernel.macho.adt": args.adt,
        "kernel.macho.trustcache": args.trust, "data.dbrdisk": args.data,
        "kernel.macho.gpuaddon": args.addon, "unixnu.toml": args.toml,
    }
    changed = []
    for name, path in replacements.items():
        if path is None:
            continue
        content = Path(path).read_bytes()
        target = f"/EFI/UniXNU/unixnu.toml" if name == "unixnu.toml" else f"{PAYLOADS}/{name}"
        volume.put(target, content)
        changed.append(name)
        print(f"  {name:<28} {len(content):>10}  <- {Path(path).name}")

    # The image's prefix is a 480-byte arm64 boot stub followed by the firmware volume, and the EDK2
    # build emits the volume alone. Concatenating them here is what makes an --fd build bootable;
    # dropping a bare volume in as --prefix produces an image the loader cannot read.
    if args.prefix and args.fd:
        raise SystemExit("give --prefix or --fd, not both")
    if args.fd:
        blob = Path(args.fd).read_bytes()
        marker = prefix.find(b"_FVH")
        if marker < 40:
            raise SystemExit("the donor prefix has no firmware volume header")
        shim = prefix[:marker - 40]
        if blob[40:44] != b"_FVH":
            raise SystemExit(f"{args.fd} is not a firmware volume: no _FVH at offset 40")
        if len(blob) + len(shim) != len(prefix):
            raise SystemExit(f"{args.fd} is {len(blob)} bytes; with the donor's {len(shim)}-byte shim "
                             f"the prefix must be {len(prefix)}, but the result is "
                             f"{len(blob) + len(shim)}")
        new_prefix = shim + blob
        changed.append("prefix")
        print(f"  {'prefix (fd)':<28} {len(new_prefix):>10}  <- {Path(args.fd).name} + {len(shim)}-byte shim")
    elif args.prefix:
        new_prefix = Path(args.prefix).read_bytes()
        if len(new_prefix) != len(prefix):
            raise SystemExit(f"--prefix is {len(new_prefix)} bytes; the donor's is {len(prefix)}")
        changed.append("prefix")
        print(f"  {'prefix':<28} {len(new_prefix):>10}  <- {Path(args.prefix).name}")
    else:
        new_prefix = prefix
    new_dtb = Path(args.dtb).read_bytes() if args.dtb else dtb
    if args.dtb:
        changed.append("DTB")
        print(f"  {'DTB':<28} {len(new_dtb):>10}  <- {Path(args.dtb).name}")

    # Verify before writing: the volume must still list the same files with the expected content.
    check = Fat(volume.data)
    after = load_parts(check, REPO)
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
