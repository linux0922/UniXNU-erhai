#!/usr/bin/env python3
"""Build an A830 userspace addon from a prepared UniXNU tree."""

import argparse
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

UNIXNU_REVISION = "a6ff7768bba6b9f285ac4c3e5b2c5d4904a016a3"
ERHAI_PATCH = "patches/mesa/turnip-erhai-s9-selectors.patch"
ERHAI_PATCH_SHA256 = "fa75991a06fc6ac8b7212effd48181498cd0eb86ff8a292bf5c1cd6ba1d6f018"


def revision(directory):
    return subprocess.check_output(
        ["git", "-C", str(directory), "rev-parse", "HEAD"], text=True
    ).strip()


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def check_source(tree, abi):
    if revision(tree) != UNIXNU_REVISION:
        raise ValueError(f"expected the Erhai A830 recipe at UniXNU {UNIXNU_REVISION}")
    if not (abi / "NativeAdrenoABI.h").is_file():
        raise ValueError("the A830 ABI header is missing")
    pins = json.loads((tree / "scripts/data/adreno-compiler-inputs.json").read_text())
    if ERHAI_PATCH not in pins["patches"] or not (tree / ERHAI_PATCH).is_file():
        raise ValueError("the prepared tree is missing the Erhai Turnip selector patch")
    patch = (tree / ERHAI_PATCH).read_bytes().replace(b"\r\n", b"\n")
    if hashlib.sha256(patch).hexdigest() != ERHAI_PATCH_SHA256:
        raise ValueError("use the Erhai direct-IOKit selector patch that matches the driver connection type")
    return pins["mesa"]["commit"]


def build(tree, abi, output, mesa):
    if sys.platform != "darwin":
        raise ValueError("the iOS addon build requires macOS and the iPhoneOS SDK")
    if output.exists():
        raise ValueError("output directory already exists")
    for tool in ("xcrun", "codesign", "glslangValidator", "glslc", "rustup", "cargo", "ninja"):
        if not shutil.which(tool):
            raise ValueError(f"missing host tool: {tool}")
    subprocess.run(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], check=True)
    if not (tree / "drivers/AdrenoMetal/NativeAdrenoMetalPlugin.mm").is_file():
        raise ValueError("initialize the pinned AdrenoMetal submodule")
    worktree = tree / ".cache/mesa-work"
    if not (worktree / ".git").exists() or revision(worktree) != mesa:
        raise ValueError("prepare the pinned Mesa worktree before building")
    if not (tree / ".cache/mesa-venv/bin/meson").is_file():
        raise ValueError("prepare the UniXNU Mesa build environment first")

    env = {**os.environ, "UNIXNU_GPU_ABI_DIR": str(abi)}
    def run(script, *args):
        subprocess.run([sys.executable, str(tree / "scripts" / script), *map(str, args)],
                       cwd=tree, env=env, check=True)

    run("build-turnip-darwin.py", "--target", "ios")
    run("build-adreno-metal-plugin.py", "--target", "ios", "--chip", "a830")
    plugin = tree / "build/adreno-metal-plugin"
    profile = json.loads((plugin / "NativeAdrenoMetal.bundle/gpu-build.json").read_text())
    if (profile["chip"], profile["target"], profile["turnip"]["profile"]["mesa_revision"]) != ("a830", "ios", mesa):
        raise ValueError("unexpected A830 plugin build profile")
    env["ADRENO_PLUGIN_DIR"] = str(plugin)

    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="erhai-gpu-", dir=output.parent) as temporary:
        stage = Path(temporary) / "result"
        stage.mkdir()
        addon = stage / "gpuaddon"
        run("make-gpu-addon.py", "--publish", "--no-daemon", addon)
        with addon.open("rb") as stream:
            magic, count, reserved, size = struct.unpack("<8sIIQ", stream.read(24))
        if magic != b"NGPUADD2" or not count or reserved or size != addon.stat().st_size:
            raise ValueError("invalid upstream GPU addon")
        report = {
            "unixnu_revision": UNIXNU_REVISION,
            "erhai_patch_sha256": ERHAI_PATCH_SHA256,
            "abi_sha256": digest(abi / "NativeAdrenoABI.h"),
            "gpu_addon_sha256": digest(addon),
            "plugin_build": profile,
        }
        (stage / "gpu-addon.json").write_text(json.dumps(report, indent=2) + "\n")
        stage.rename(output)
    print(f"GPU addon and provenance: {output}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tree", type=Path, required=True)
    parser.add_argument("--abi-dir", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--check-only", action="store_true", help="check source inputs without compiling")
    args = parser.parse_args()
    try:
        tree, abi = args.tree.resolve(), args.abi_dir.resolve()
        mesa = check_source(tree, abi)
        if args.check_only:
            print(f"Source checks passed: UniXNU {UNIXNU_REVISION}, Mesa {mesa}.")
            return
        build(tree, abi, args.output.resolve(), mesa)
    except (OSError, ValueError, KeyError, struct.error, subprocess.CalledProcessError) as error:
        parser.exit(1, f"build-gpu-userspace: {error}\n")


if __name__ == "__main__":
    main()
