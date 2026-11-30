#!/usr/bin/env python3
"""Append boot arguments to an Erhai image's unixnu.toml.

Unlike flip_args.py this may change the file's length; the FAT writer allocates a
new chain and clears the old one, and the rest of the payload stays byte for byte.
"""
import hashlib
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
from fatimg import Fat, pack, unpack

TOML = "/EFI/UniXNU/unixnu.toml"


def main():
    if len(sys.argv) < 4:
        raise SystemExit(__doc__ + "\nusage: add_args.py BASE OUT ARG [ARG ...]")
    base, out = Path(sys.argv[1]), Path(sys.argv[2])
    if out.exists():
        raise SystemExit(f"refuse to overwrite {out}")
    raw = base.read_bytes()
    prefix, fat, dtb = unpack(raw)
    vol = Fat(fat)
    text = vol.read(TOML).decode()
    for argument in sys.argv[3:]:
        if argument in text:
            raise SystemExit(f"{argument} already present")
    head, rest = text.split('args = "', 1)
    args, tail = rest.split('"', 1)
    args = args + " " + " ".join(sys.argv[3:])
    vol.put(TOML, (head + 'args = "' + args + '"' + tail).encode())
    image = pack(prefix, vol.data, dtb, raw[:4096])
    out.write_bytes(image)
    verify = Fat(unpack(out.read_bytes())[1])
    boot = verify.read(TOML).decode().split('args = "')[1].split('"')[0]
    assert all(argument in boot for argument in sys.argv[3:])
    print(f"{out}\nSHA-256 {hashlib.sha256(image).hexdigest()}")
    print("args tail:", boot[-140:])


if __name__ == "__main__":
    main()
