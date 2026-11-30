#!/usr/bin/env python3
"""Assemble an Erhai temporary boot image from locally built inputs."""

import argparse
import hashlib
import json
import lzma
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import tomllib


TRUST_SHA256 = "7416ca4f8377146626bb284e2133c76bee6cb4e3ee0af5d648b186235a7323a7"
FAT_DIR = "::/EFI/UniXNU"


def sha256(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def validate_inputs(args, expected_trust_sha256):
    gpu_addon = getattr(args, "gpu_addon", None)
    gpu_trust_sha256 = getattr(args, "gpu_trust_sha256", None)
    if (gpu_addon is None) != (gpu_trust_sha256 is None):
        raise ValueError("--gpu-addon and --gpu-trust-sha256 must be supplied together")
    if gpu_addon:
        if not args.local_root:
            raise ValueError("the GPU profile requires --local-root")
        if len(gpu_trust_sha256) != 64 or any(ch not in "0123456789abcdef" for ch in gpu_trust_sha256):
            raise ValueError("--gpu-trust-sha256 must contain exactly 64 hexadecimal digits")
        with gpu_addon.open("rb") as stream:
            header = stream.read(24)
        if len(header) != 24:
            raise ValueError("truncated GPU addon header")
        magic, count, reserved, length = struct.unpack("<8sIIQ", header)
        if magic != b"NGPUADD2" or not count or reserved or length != gpu_addon.stat().st_size:
            raise ValueError("invalid GPU addon header")
        expected_trust_sha256 = gpu_trust_sha256

    config = tomllib.loads(args.config.read_text(encoding="utf-8"))
    default = config["boot"]["default"]
    entry, = (item for item in config["entry"] if item["id"] == default)
    boot_args = set(entry["args"].split())
    if args.local_root:
        required = {"native-ufs-smmu=2"}
        if gpu_addon:
            required.update(("sheng-tu-debug=sysmem,nocb", "sheng-dpu-pat=50462721", "sheng-fb-gpu=1"))
            for setting in required:
                key = setting.partition("=")[0] + "="
                if {value for value in boot_args if value.startswith(key)} != {setting}:
                    raise ValueError(f"GPU boot arguments require exactly {setting}")
        else:
            required.add("erhai-usb-diag=1")
        correct_backend = required <= boot_args and not {"erhai-usb=1", "erhai-block=1"} & boot_args
    else:
        correct_backend = {"erhai-usb=1", "erhai-block=1"} <= boot_args
    if (entry["type"] != "xnu" or entry["path"] != "Payloads/kernel.macho"
            or entry.get("initrd") != "Payloads/data.dbrdisk"
            or not correct_backend):
        raise ValueError("Default boot entry does not match the selected root backend and volatile Data")
    if config.get("kits", {}).get("autoload") is not False:
        raise ValueError("The boot payload must disable automatic kit loading")
    if sha256(args.trust) != expected_trust_sha256:
        raise ValueError("Trust bundle differs from the verified boot input")
    with args.data.open("rb") as stream:
        if stream.read(24) != struct.pack("<8sIIQ", b"DBRDISK1", 1, 4096, 1 << 30):
            raise ValueError("Expected the 1 GiB volatile Data image in DBRDISK1 format")
    with args.dtb.open("rb") as stream:
        if stream.read(4) != bytes.fromhex("d00dfeed"):
            raise ValueError("Expected a flattened device tree")

    kernel = args.kernel.read_bytes()
    if not kernel.startswith(bytes.fromhex("cffaedfe0c000001")):
        raise ValueError("Expected the locally linked ARM64 Mach-O kernel")
    return kernel


def package(args, stage, *, expected_trust_sha256=TRUST_SHA256):
    kernel = validate_inputs(args, expected_trust_sha256)
    compressed = lzma.compress(kernel, format=lzma.FORMAT_ALONE, preset=6)
    compressed = compressed[:5] + len(kernel).to_bytes(8, "little") + compressed[13:]
    if lzma.decompress(compressed) != kernel:
        raise ValueError("Kernel compression round trip failed")
    packed = stage / "kernel.compressed"
    packed.write_bytes(b"ERHLZMA1" + compressed)
    files = {
        "unixnu.toml": args.config,
        "Payloads/kernel.macho": packed,
        "Payloads/kernel.macho.adt": args.adt,
        "Payloads/kernel.macho.trustcache": args.trust,
        "Payloads/data.dbrdisk": args.data,
    }
    if getattr(args, "gpu_addon", None):
        files["Payloads/kernel.macho.gpuaddon"] = args.gpu_addon
    payload = stage / "payload.img"
    with payload.open("xb") as stream:
        stream.truncate(140 * 1024 * 1024)
    subprocess.run(["mkfs.vfat", "-n", "RAMREC2", str(payload)], check=True)
    subprocess.run(["mmd", "-i", str(payload), "::/EFI", FAT_DIR, f"{FAT_DIR}/Payloads"], check=True)
    for name, path in files.items():
        destination = f"{FAT_DIR}/{name}"
        subprocess.run(["mcopy", "-i", str(payload), str(path), destination], check=True)
        with subprocess.Popen(["mtype", "-i", str(payload), destination], stdout=subprocess.PIPE) as readback:
            digest = hashlib.file_digest(readback.stdout, "sha256").hexdigest()
            if readback.wait() or digest != sha256(path):
                raise ValueError(f"FAT readback differs for {name}")

    image = stage / "boot.img"
    subprocess.run([sys.executable, args.builder, "bootimg", "--uefi", args.uefi,
                    "--fd", args.fd, "--dtb", args.dtb, "--ramdisk", payload, "-o", image],
                   cwd=args.builder.parent, check=True)
    with image.open("rb") as stream:
        magic, kernel_size, ramdisk_size, version = struct.unpack("<8sII24xI", stream.read(44))
    report = json.loads((stage / "boot.json").read_text(encoding="utf-8"))
    if (magic != b"ANDROID!" or not kernel_size or ramdisk_size or version != 4
            or report["embedded_payload_bytes"] != payload.stat().st_size):
        raise ValueError("Expected the OPD2413 Android v4 temporary boot image")
    digest = sha256(image)
    # Publish only a fully validated output. Never replace an existing image.
    args.output.hardlink_to(image)
    print(f"{args.output} SHA-256 {digest}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name, help_text in (
        ("builder", "Erhai unixnu entry script"),
        ("uefi", "Mu-Silicium checkout used by the Erhai boot image builder"),
        ("fd", "locally built Erhai firmware volume with RAM payload support"),
        ("dtb", "OPD2413 device DTB"),
        ("kernel", "linked and prelinked ARM64 USB touch kernel"),
        ("adt", "final USB root ADT with the volatile Data entry"),
        ("trust", "original 21H461 trust-cache bundle"),
        ("data", "locally prepared DBRDISK1 Data image"),
        ("config", "final USB boot-menu TOML"),
        ("output", "new Android boot image path"),
    ):
        parser.add_argument(f"--{name}", type=lambda value: Path(value).resolve(),
                            required=True, help=help_text)
    parser.add_argument("--local-root", action="store_true", help="validate the local root and USB diagnostics profile")
    parser.add_argument("--gpu-addon", type=lambda value: Path(value).resolve(),
                        help="locally built and signed A830 GPU addon for the local-root profile")
    parser.add_argument("--gpu-trust-sha256", type=str.lower,
                        help="digest recorded by the build that produced the paired GPU trust bundle")
    parser.add_argument("--check-only", action="store_true", help="check payload inputs without creating an image")
    args = parser.parse_args()
    for name in ("builder", "fd", "dtb", "kernel", "adt", "trust", "data", "config"):
        if not getattr(args, name).is_file():
            parser.error(f"--{name} requires an existing file")
    if not args.uefi.is_dir():
        parser.error("--uefi requires an existing checkout")
    if args.output.exists():
        parser.error("output already exists")
    try:
        if args.check_only:
            validate_inputs(args, TRUST_SHA256)
            print("Payload checks passed.")
            return
        for name in ("mkfs.vfat", "mmd", "mcopy", "mtype"):
            if not shutil.which(name):
                parser.error(f"missing host tool: {name}")
        args.output.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(prefix=".erhai-package-", dir=args.output.parent) as folder:
            package(args, Path(folder))
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"package-usb-boot: {error}\n")


if __name__ == "__main__":
    main()
