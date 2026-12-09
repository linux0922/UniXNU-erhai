#!/usr/bin/env python3
"""Prepare matching GPU addon and trust payloads from the public macOS S9 build."""

import argparse
import hashlib
import json
import os
import runpy
import struct
import subprocess
import sys
import tempfile
from pathlib import Path


REPO = Path(__file__).resolve().parents[1]
TRUST_SHA = "7416ca4f8377146626bb284e2133c76bee6cb4e3ee0af5d648b186235a7323a7"
PAGE = 4096


def sha(data):
    return hashlib.sha256(data).hexdigest()


def code_directory(binary, image_type):
    kind, count, command_size = struct.unpack_from("<3I", binary, 12)
    if kind != image_type or 32 + command_size > len(binary):
        raise ValueError("Unexpected Mach-O file type or command span")
    offset = 32
    signatures = []
    for _ in range(count):
        command, size = struct.unpack_from("<2I", binary, offset)
        if size < 8 or offset + size > 32 + command_size:
            raise ValueError("Invalid Mach-O load command")
        if command == 0x1d and size == 16:
            signatures.append(struct.unpack_from("<2I", binary, offset + 8))
        offset += size
    if offset != 32 + command_size or len(signatures) != 1:
        raise ValueError("Expected a single embedded signature")
    start, size = signatures[0]
    if start < offset or start + size > len(binary):
        raise ValueError("Embedded signature lies outside the executable")
    blob = binary[start:start + size]
    magic, total, index_count = struct.unpack_from(">3I", blob)
    if magic != 0xfade0cc0 or not 12 + index_count * 8 <= total <= len(blob):
        raise ValueError("Invalid embedded signature")
    indexes = [struct.unpack_from(">2I", blob, 12 + i * 8) for i in range(index_count)]
    primary, = [at for slot, at in indexes if slot == 0]
    fields = struct.unpack_from(">9I4B", blob, primary)
    magic, length, _, _, table, _, _, slots, limit, stride, kind, _, shift = fields
    if ((magic, stride, kind, shift) != (0xfade0c02, 32, 2, 12) or limit != start
            or slots != (limit + PAGE - 1) // PAGE
            or primary + length > total or table + 32 * slots > length):
        raise ValueError("Expected the SHA-256 CodeDirectory with 4 KiB pages")
    directory = blob[primary:primary + length]
    for index in range(slots):
        part = binary[index * PAGE:min((index + 1) * PAGE, limit)]
        if hashlib.sha256(part).digest() != directory[table + 32 * index:table + 32 * (index + 1)]:
            raise ValueError(f"CodeDirectory hash mismatch on page {index}")
    return sha(directory)[:40]


def verify_outputs(folder, helpers, files, original, identities):
    addon = (folder / "kernel.macho.gpuaddon").read_bytes()
    trust = (folder / "kernel.macho.trustcache").read_bytes()
    helpers["verify_addon"](addon, files)
    before = helpers["trust_modules"](original)
    after = helpers["trust_modules"](trust)
    expected = b"".join(bytes.fromhex(value) + b"\x02\0\0\0" for value in sorted(identities))
    if len(after) != len(before) + 1 or after[:-1] != before:
        raise ValueError("Original trust modules changed or the GPU module is missing")
    owner = after[-1]
    if struct.unpack_from("<I16xI", owner) != (2, 2) or owner[24:] != expected:
        raise ValueError("Owner trust module differs from the verified GPU signatures")
    return {"addon_sha256": sha(addon), "trust_sha256": sha(trust), "runtime_tested": False}


def prepare(args):
    helpers = runpy.run_path(str(REPO / "scripts/dev/package-erhai-metal-accelerator.py"))
    original = args.original_trust.read_bytes()
    if sha(original) != TRUST_SHA:
        raise ValueError("Expected the original 21H461 trust bundle from prepare-desktop-ipsw.py")
    bundle = args.artifact / "NativeAdrenoMetal.bundle"
    files = {p.relative_to(args.artifact).as_posix(): sha(p.read_bytes())
             for p in bundle.rglob("*") if p.is_file()}
    manifest = dict(line.split("  ", 1)[::-1]
                    for line in (args.artifact / "SHA256SUMS").read_text(encoding="utf-8").splitlines())
    if not files or files != manifest:
        raise ValueError("Artifact manifest differs from the plugin bundle")
    profile = json.loads((bundle / "gpu-build.json").read_text(encoding="utf-8"))
    if (profile["chip"], profile["target"]) != ("a830", "ios"):
        raise ValueError("Expected the public A830 iPhoneOS artifact")
    identities = []
    for name, file_type in (("NativeAdrenoMetal", 8), ("libvulkan_freedreno.dylib", 6)):
        data = (bundle / name).read_bytes()
        helpers["verify_ios_target"](data)
        if file_type == 6 and (b"NativeAdrenoGpuPublished\0" not in data or b"IOAcceleratorES\0" in data):
            raise ValueError("Expected the public Erhai direct IOKit Turnip")
        identities.append(code_directory(data, file_type))
    if len(set(identities)) != 2:
        raise ValueError("Plugin and Turnip CodeDirectories must differ")

    report_name = "gpu-inputs.json"
    if args.output.exists():
        report = verify_outputs(args.output, helpers, files, original, identities)
        if json.loads((args.output / report_name).read_text(encoding="utf-8")) != report:
            raise ValueError("Existing GPU report differs from the addon and trust bundle")
        print(f"Verified existing GPU addon and trust bundle in {args.output}")
        return
    args.output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".erhai-gpu-", dir=args.output.parent) as temporary:
        stage = Path(temporary) / "result"
        stage.mkdir()
        addon = stage / "kernel.macho.gpuaddon"
        trust = stage / "kernel.macho.trustcache"
        scripts = args.unixnu / "scripts"
        subprocess.run([sys.executable, scripts / "make-gpu-addon.py", "--publish", "--no-daemon", addon],
                       env={**os.environ, "ADRENO_PLUGIN_DIR": str(args.artifact)}, check=True)
        subprocess.run([sys.executable, scripts / "trust-append-module.py", args.original_trust, trust,
                        *identities], check=True)
        report = verify_outputs(stage, helpers, files, original, identities)
        (stage / report_name).write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        stage.rename(args.output)
    print(f"GPU addon and matching trust bundle verified in {args.output}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("unixnu", "artifact", "original-trust", "output"):
        parser.add_argument(f"--{name}", type=lambda value: Path(value).resolve(), required=True)
    args = parser.parse_args()
    try:
        prepare(args)
    except (OSError, ValueError, KeyError, struct.error, subprocess.CalledProcessError) as error:
        parser.exit(1, f"prepare-desktop-gpu: {error}\n")


if __name__ == "__main__":
    main()
