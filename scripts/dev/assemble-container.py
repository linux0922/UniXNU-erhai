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
    parser.add_argument("--prefix", type=Path, help="UEFI payload (default: the donor's)")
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

    new_prefix = Path(args.prefix).read_bytes() if args.prefix else prefix
    new_dtb = Path(args.dtb).read_bytes() if args.dtb else dtb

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
