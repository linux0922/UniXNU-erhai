#!/usr/bin/env python3
"""Compare two A830 userspace artifacts by manifest, binaries and source pins."""

import argparse
import hashlib
import json
import tarfile
from pathlib import Path, PurePosixPath


BUNDLE = "NativeAdrenoMetal.bundle/"
BINARIES = ("NativeAdrenoMetal", "libvulkan_freedreno.dylib")


def read_artifact(path):
    with tarfile.open(path, "r:gz") as archive:
        files = {}
        for member in archive:
            if member.isdir():
                continue
            name = PurePosixPath(member.name)
            if name.is_absolute() or ".." in name.parts or not member.isfile():
                raise ValueError(f"unexpected archive entry: {member.name}")
            key = name.as_posix()
            if key in files:
                raise ValueError(f"duplicate archive entry: {key}")
            files[key] = member
        with archive.extractfile(files["SHA256SUMS"]) as stream:
            expected = {}
            for line in stream.read().decode().splitlines():
                digest, name = line.split("  ", 1)
                if len(digest) != 64 or name in expected:
                    raise ValueError("invalid artifact checksum manifest")
                expected[name] = digest
        if set(expected) != set(files) - {"SHA256SUMS"}:
            raise ValueError("artifact files differ from its checksum manifest")
        for name, checksum in expected.items():
            with archive.extractfile(files[name]) as stream:
                if hashlib.file_digest(stream, "sha256").hexdigest() != checksum:
                    raise ValueError(f"checksum mismatch: {name}")
        with archive.extractfile(files[BUNDLE + "gpu-build.json"]) as stream:
            metadata = json.load(stream)
    if (metadata["chip"], metadata["target"]) != ("a830", "ios"):
        raise ValueError("expected an iOS A830 artifact")
    return metadata, {name: expected[BUNDLE + name] for name in BINARIES}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("baseline", type=Path)
    parser.add_argument("candidate", type=Path)
    args = parser.parse_args()
    try:
        baseline, old_hashes = read_artifact(args.baseline)
        candidate, new_hashes = read_artifact(args.candidate)
        print(json.dumps({
            "binary_comparison": {
                name: {"match": old_hashes[name] == new_hashes[name],
                       "baseline": old_hashes[name], "candidate": new_hashes[name]}
                for name in BINARIES
            },
            "metal_source_match": baseline["metal_source_sha256"] == candidate["metal_source_sha256"],
            "turnip_source_profile_match": baseline["turnip"]["source_id"] == candidate["turnip"]["source_id"],
            "turnip_profile_fields": {
                key: baseline["turnip"]["profile"].get(key) == candidate["turnip"]["profile"].get(key)
                for key in ("mesa_revision", "source_diff_sha256", "extra_sources",
                            "patch_guard_sha256", "compiler", "build_script_sha256")
            },
        }, indent=2))
    except (KeyError, OSError, ValueError, tarfile.TarError) as error:
        parser.exit(1, f"compare-gpu-userspace: {error}\n")


if __name__ == "__main__":
    main()
