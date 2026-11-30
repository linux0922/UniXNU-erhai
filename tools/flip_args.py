#!/usr/bin/env python3
"""Flip boot arguments in an Erhai image without touching anything else.

Every replacement keeps the byte length identical, so the FAT entry keeps its
cluster chain and only the bytes of unixnu.toml change.
"""
import hashlib
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
from fatimg import Fat, pack, unpack

TOML = "/EFI/UniXNU/unixnu.toml"


def main():
    if len(sys.argv) < 4:
        raise SystemExit(__doc__ + "\nusage: flip_args.py BASE OUT OLD:NEW [OLD:NEW ...]")
    base, out = Path(sys.argv[1]), Path(sys.argv[2])
    if out.exists():
        raise SystemExit(f"refuse to overwrite {out}")
    pairs = [pair.split(":", 1) for pair in sys.argv[3:]]
    raw = base.read_bytes()
    prefix, fat, dtb = unpack(raw)
    vol = Fat(fat)
    text = vol.read(TOML).decode()
    for old, new in pairs:
        if len(old) != len(new):
            raise SystemExit(f"{old}->{new}: lengths differ")
        if text.count(old) != 1:
            raise SystemExit(f"{old}: found {text.count(old)} times in the boot args")
        text = text.replace(old, new)
    encoded = text.encode()
    if len(encoded) != vol.lookup(TOML)["size"]:
        raise SystemExit("the boot configuration changed length")
    vol.replace(TOML, encoded)
    image = pack(prefix, vol.data, dtb, raw[:4096])
    out.write_bytes(image)
    verify = Fat(unpack(out.read_bytes())[1])
    assert verify.read(TOML) == encoded
    for old, new in pairs:
        assert new.encode() in verify.read(TOML)
    print(f"{out}\nSHA-256 {hashlib.sha256(image).hexdigest()}")
    args = verify.read(TOML).decode().split('args = "')[1].split('"')[0]
    print("args tail:", args[-160:])


if __name__ == "__main__":
    main()
