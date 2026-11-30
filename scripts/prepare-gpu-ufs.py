#!/usr/bin/env python3
"""Build the OPD2413 21H461 local-UFS root image from a local IPSW."""

import argparse
import json
import struct
import sys
import tempfile
import tomllib
from pathlib import Path
from types import SimpleNamespace


MIB = 1024 * 1024
EXPECTED_SIZES = (6077580800, 3303014400)
COMPONENTS = (("OS", "OS"), ("SystemOS", "Cryptex1,SystemOS"))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--unixnu", type=Path, required=True, help="UniXNU checkout providing the userdata builder")
    parser.add_argument("--board", type=Path, required=True, help="Erhai board.toml with the pinned 21H461 IPSW")
    parser.add_argument("--ipsw", type=Path, required=True, help="local 21H461 iPad7,1 restore archive")
    parser.add_argument("--first-lba", type=lambda value: int(value, 0), required=True, help="userdata first LBA read from the target's GPT")
    parser.add_argument("--last-lba", type=lambda value: int(value, 0), required=True, help="userdata last LBA read from the target's GPT")
    parser.add_argument("--output", type=Path, required=True, help="new output directory")
    parser.add_argument("--dry-run", action="store_true", help="validate inputs and list IPSW members without extracting")
    args = parser.parse_args()

    if not 0 < args.first_lba <= args.last_lba < 1 << 64:
        parser.error("invalid inclusive userdata LBA range")
    capacity = (args.last_lba - args.first_lba + 1) * 4096
    required = MIB + sum((size + MIB - 1) // MIB * MIB for size in EXPECTED_SIZES)
    if capacity < required:
        parser.error(f"userdata capacity {capacity} bytes is smaller than the required {required} bytes")
    if not args.ipsw.is_file():
        parser.error("the local IPSW file is missing")
    if not args.dry_run and args.output.exists():
        parser.error("the output directory already exists")

    board = tomllib.loads(args.board.read_text(encoding="utf-8"))
    ipsw = board.get("ipsw", {})
    if (ipsw.get("product"), ipsw.get("version"), ipsw.get("build")) != ("iPad7,1", "17.7.11", "21H461"):
        parser.error("the board must select the iPad7,1 iPadOS 17.7.11 (21H461) restore image")
    board["userdata"] = {
        "first_lba": args.first_lba,
        "last_lba": args.last_lba,
        "lba_bytes": 4096,
        "windows": [{"name": name, "component": component} for name, component in COMPONENTS],
    }
    sys.path.insert(0, str(args.unixnu.resolve() / "scripts"))
    from unixnu import userdata

    context = SimpleNamespace(
        board=board, args=SimpleNamespace(object=[]),
        out_root=args.output.resolve().parent / "cache",
        option_text=lambda name, _env: str(args.ipsw.resolve()) if name == "ipsw" else None,
    )
    if args.dry_run:
        userdata.build(context, dry_run=True)
        print(f"Raw layout requires {required} bytes. Target userdata capacity: {capacity} bytes.")
        return

    output = args.output.resolve()
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="erhai-ufs-", dir=output.parent) as temporary:
        context.work = Path(temporary)
        original_log = userdata.log

        def local_build_log(message):
            if not message.startswith("flash it yourself with:"):
                original_log(message)

        userdata.log = local_build_log
        try:
            image = userdata.build(context)
        finally:
            userdata.log = original_log
        with image.open("rb") as stream:
            header = stream.read(4096)
        magic, version, count, length = struct.unpack_from("<8sIIQ", header)
        sizes = tuple(struct.unpack_from("<Q", header, 64 + index * 128)[0] for index in range(2))
        if (magic, version, count, length, image.stat().st_size, sizes) != (
            b"SHNGROOT", 1, 2, required, required, EXPECTED_SIZES
        ):
            raise ValueError("generated root layout differs from the 21H461 Erhai layout")
        report = image.parent / "userdata-root.json"
        metadata = json.loads(report.read_text())
        metadata.pop("flash_command", None)
        report.write_text(json.dumps(metadata, indent=2) + "\n")
        image.parent.rename(output)
    print(f"Local files: {output}")


if __name__ == "__main__":
    main()
