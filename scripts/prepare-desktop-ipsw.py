#!/usr/bin/env python3
"""Extract the kernelcache and original trust modules for the Erhai desktop."""

import argparse
import hashlib
import shutil
import struct
import sys
import tempfile
import tomllib
import zipfile
from pathlib import Path
from types import SimpleNamespace


REPO = Path(__file__).resolve().parents[1]
TRUST_SHA = "7416ca4f8377146626bb284e2133c76bee6cb4e3ee0af5d648b186235a7323a7"


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def extract(args):
    from unixnu.ipsw import Ipsw, im4p_payload, kernelcache

    board = tomllib.loads((REPO / "board.toml").read_text(encoding="utf-8"))
    config = board["ipsw"]
    spec = config["url"] if args.ipsw == "official" else str(Path(args.ipsw).resolve())
    expected = {
        "kernelcache.decompressed": board["kernel"]["prelink"]["kernelcache_sha256"],
        "original-static-system.bundle": TRUST_SHA,
    }
    paths = {name: args.output / name for name in expected}
    for name, path in paths.items():
        if path.exists() and (not path.is_file() or digest(path) != expected[name]):
            raise ValueError(f"Existing output differs from the 21H461 pin: {path}")
    if all(path.is_file() for path in paths.values()):
        print(f"Verified existing 21H461 inputs in {args.output}")
        return
    args.output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".erhai-ipsw-", dir=args.output) as temp:
        stage = Path(temp)
        ctx = SimpleNamespace(board=board, out_root=stage)
        source = Ipsw(ctx, spec=spec)
        try:
            if not paths["kernelcache.decompressed"].exists():
                shutil.move(kernelcache(ctx, source), stage / "kernelcache.decompressed")
            if not paths["original-static-system.bundle"].exists():
                static = im4p_payload(source.read("StaticTrustCache"))
                system = im4p_payload(source.read("Cryptex1,SystemTrustCache"))
                trust = struct.pack("<3I", 2, 12, 12 + len(static)) + static + system
                (stage / "original-static-system.bundle").write_bytes(trust)
        finally:
            source.zip.close()
            source.stream.close()
        for name, path in paths.items():
            candidate = stage / name
            if candidate.exists() and digest(candidate) != expected[name]:
                raise ValueError(f"21H461 input SHA-256 mismatch: {name}")
        for name, path in paths.items():
            candidate = stage / name
            if candidate.exists():
                candidate.rename(path)
    print(f"Extracted verified 21H461 kernelcache and original trust bundle to {args.output}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--unixnu", type=lambda path: Path(path).resolve(), required=True)
    parser.add_argument("--ipsw", required=True, help="local restore IPSW, or official for Apple's pinned URL")
    parser.add_argument("--output", type=lambda path: Path(path).resolve(), required=True)
    args = parser.parse_args()
    sys.path.insert(0, str(args.unixnu / "scripts"))
    from unixnu.util import Error

    try:
        extract(args)
    except (OSError, ValueError, Error, zipfile.BadZipFile) as error:
        parser.exit(1, f"prepare-desktop-ipsw: {error}\n")


if __name__ == "__main__":
    main()
