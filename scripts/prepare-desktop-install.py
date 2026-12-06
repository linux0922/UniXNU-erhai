#!/usr/bin/env python3
"""Prepare Erhai's first-install desktop inputs without accessing the device."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import sys
import tempfile
import tomllib
from types import SimpleNamespace
import uuid
import zipfile


REPO = Path(__file__).resolve().parents[1]
USB = runpy.run_path(str(REPO / "scripts/prepare-usb-inputs.py"))
USB_BUILD = runpy.run_path(str(REPO / "scripts/build-usb-kernel-objects.py"))
PACKER = "Test/packed_ramdisk.py"
MIB = 1 << 20
KEYSTORE_REV = "e59bac4ad1ac8825919ae94da8440a64d8ab90b3"
FILES = {
    "OS.raw": "OS.img",
    "SystemOS.dmg": "SystemOS.img",
    "OS.manifest.bin": "OS.manifest",
    "SystemOS.manifest.bin": "SystemOS.manifest",
}
DISK_SIZES = (6077580800, 3303014400, 47481664, 25805344)
DISK_BYTES = ((sum(DISK_SIZES) + 256 * MIB + 64 * MIB - 1) // (64 * MIB)) * (64 * MIB)
BUILD_FILES = ("data.dbrdisk", "seed.json", "kernel.macho.adt", "usb/OS.manifest.bin",
               "usb/SystemOS.manifest.bin", "usb/owner-public.pem", "usb/build-pagani-battery.py",
               "usb/NativeKeyStoreEvents.cpp", "usb/nt36536-xn242.bin")


def read_install(folder):
    record = json.loads((folder / "install-inputs.json").read_text(encoding="utf-8"))
    if record["profile"] != "erhai-desktop-21H461" or set(record["files"]) != set(BUILD_FILES):
        raise ValueError("Expected a complete Erhai 21H461 installation manifest")
    for name in BUILD_FILES:
        if USB["sha256"](folder / name) != record["files"][name]:
            raise ValueError(f"Installation file differs from the manifest: {name}")
    image = folder / "userdata.ext4"
    if image.stat().st_size != DISK_BYTES or USB["sha256"](image) != record["userdata_ext4_sha256"]:
        raise ValueError("Installation userdata image differs from the manifest")
    seed = json.loads((folder / "seed.json").read_text(encoding="utf-8"))
    identity = uuid.UUID(record["data_volume_uuid"])
    if (identity != uuid.UUID(seed["volume_uuid"])
            or seed["packed"]["encoded_sha256"] != record["files"]["data.dbrdisk"]):
        raise ValueError("Installation Data UUID or packed seed differs from seed.json")
    return str(identity).upper()


def command(*args, **kwargs):
    return subprocess.run([str(value) for value in args], check=True, **kwargs)


def check_seed(folder, packer):
    report = json.loads((folder / "seed.json").read_text(encoding="utf-8"))
    data = (folder / "data.dbrdisk").read_bytes()
    identity = uuid.UUID(report["volume_uuid"])
    if hashlib.sha256(data).hexdigest() != report["packed"]["encoded_sha256"]:
        raise ValueError("Data seed and its report have different hashes")
    size, extents = packer["regions"](data)
    if size != 1 << 30 or not extents or extents[0][0] or extents[0][1][32:36] != b"NXSB":
        raise ValueError("Expected a 1 GiB packed APFS disk")
    for _, extent in extents:
        for offset in range(0, len(extent), 4096):
            if (extent[offset + 32:offset + 36] == b"APSB"
                    and extent[offset + 240:offset + 256] == identity.bytes):
                return str(identity).upper()
    raise ValueError("Data volume UUID from seed.json does not occur in the packed APFS volume")


def seed(args, stage, ipsw):
    if sys.platform != "darwin" or os.geteuid() != 0:
        raise ValueError("Generating RAM Data requires macOS and root")
    from unixnu.ipsw import Ipsw

    board = tomllib.loads((REPO / "board.toml").read_text(encoding="utf-8"))
    board["ipsw"]["sha256"] = USB["SOURCE_HASHES"]
    source = Ipsw(SimpleNamespace(board=board, out_root=args.cache), spec=ipsw)
    try:
        os_image = source.extract("OS")
    finally:
        source.zip.close()
        source.stream.close()
    result = stage / "result"
    runpy.run_path(str(REPO / "scripts/prepare-ram-data.py"))["prepare"](
        os_image, None, result, 1 << 30, args.darwinboot / PACKER)
    check_seed(result, runpy.run_path(str(args.darwinboot / PACKER)))
    (result / "data.cdr").unlink()
    return result


def local_key(path):
    if path.exists():
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".erhai-key-", dir=path.parent) as temporary:
        key = Path(temporary) / "owner.pem"
        command("openssl", "genpkey", "-algorithm", "RSA", "-pkeyopt", "rsa_keygen_bits:3072",
                "-out", key, stderr=subprocess.DEVNULL)
        key.chmod(0o600)
        path.hardlink_to(key)


def make_ext4(usb, stage, capacity):
    if DISK_BYTES > capacity:
        raise ValueError(f"Ext4 image needs {DISK_BYTES} bytes. Device userdata has {capacity} bytes")
    payload = stage / "ext4-source/ipados-test"
    payload.mkdir(parents=True)
    expected = {}
    for (source, target), size in zip(FILES.items(), DISK_SIZES, strict=True):
        path = usb / source
        if path.stat().st_size != size:
            raise ValueError(f"Kernel expects {source} to be {size} bytes")
        expected[target] = USB["sha256"](path)
    image = stage / "result/userdata.ext4"
    with image.open("xb") as stream:
        stream.truncate(DISK_BYTES)
    command("mke2fs", "-q", "-F", "-t", "ext4", "-b", "4096", "-m", "0", "-L", "ERHAI_DATA",
            "-O", "none,extent,filetype,sparse_super,large_file", "-d", payload.parent, image)
    # mke2fs -d leaves zero-filled blocks as holes. The pinned lwext4 reader
    # expects allocated blocks when it reads the signed volumes.
    for source, target in FILES.items():
        command("e2cp", usb / source, f"{image}:/ipados-test/{target}")
    command("e2fsck", "-fn", image)
    for name, digest in expected.items():
        with subprocess.Popen(["debugfs", "-R", f"cat /ipados-test/{name}", str(image)],
                              stdout=subprocess.PIPE, stderr=subprocess.DEVNULL) as process:
            actual = hashlib.file_digest(process.stdout, "sha256").hexdigest()
            if process.wait() or actual != digest:
                raise ValueError(f"Ext4 readback hash differs: {name}")
    return expected


def prepare(args, stage, ipsw):
    chip = os.environ.get("UNIXNU_UNIQUE_CHIP_ID", "")
    if not re.fullmatch(r"(?:0x)?[a-fA-F0-9]{16}", chip):
        raise ValueError("Set UNIXNU_UNIQUE_CHIP_ID to the device's 16-digit hexadecimal chip ID")
    if args.userdata_bytes <= 0 or args.userdata_bytes % 4096:
        raise ValueError("--userdata-bytes must be a positive multiple of 4096")
    if args.userdata_bytes < DISK_BYTES:
        raise ValueError(f"Ext4 image needs {DISK_BYTES} bytes. Device userdata has {args.userdata_bytes} bytes")
    for tool in ("mke2fs", "e2cp", "e2fsck", "debugfs", "openssl"):
        if not shutil.which(tool):
            raise ValueError(f"Required tool is missing: {tool}")
    data_uuid = check_seed(args.ram_data, runpy.run_path(str(args.darwinboot / PACKER)))
    result = stage / "result"
    result.mkdir()
    usb = result / "usb"
    usb.mkdir()
    revision = subprocess.check_output(
        ["git", "-C", args.keystore, "rev-parse", "HEAD"], text=True).strip()
    if revision != KEYSTORE_REV:
        raise ValueError(f"Expected NativeKeyStoreEvents at {KEYSTORE_REV}")
    read_pinned = USB_BUILD["read_pinned"]
    touch = read_pinned(args.touch_firmware, USB_BUILD["FIRMWARE_SHA"])
    helper = read_pinned(args.pagani_drivers / "drivers/PaganiBattery/scripts/build-pagani-battery.py",
                         USB_BUILD["COMPILE_HELPER_SHA"])
    keystore = read_pinned(args.keystore / "NativeKeyStoreEvents.cpp", USB_BUILD["KEYSTORE_SHA"])
    local_key(args.private_key)
    USB["prepare"](SimpleNamespace(pagani_drivers=args.pagani_drivers, cache=args.cache,
                                   unixnu=args.unixnu, ipsw=ipsw, os_raw=args.os_raw,
                                   private_key=args.private_key), usb)
    (usb / "build-pagani-battery.py").write_bytes(helper)
    (usb / "NativeKeyStoreEvents.cpp").write_bytes(keystore)
    (usb / "nt36536-xn242.bin").write_bytes(touch)
    expected = make_ext4(usb, stage, args.userdata_bytes)
    shutil.copyfile(args.ram_data / "data.dbrdisk", result / "data.dbrdisk")
    shutil.copyfile(args.ram_data / "seed.json", result / "seed.json")
    root_uuid = USB["VOLUMES"][0][4]
    command(sys.executable, REPO / "tools/build", "adt", "--root-uuid", root_uuid,
            "--adt-out", result / "kernel.macho.adt")
    record = {
        "profile": "erhai-desktop-21H461",
        "data_volume_uuid": data_uuid,
        "ext4_files": expected,
        "userdata_ext4_bytes": DISK_BYTES,
        "userdata_ext4_sha256": USB["sha256"](result / "userdata.ext4"),
        "files": {name: USB["sha256"](result / name) for name in BUILD_FILES},
    }
    (result / "install-inputs.json").write_text(json.dumps(record, indent=2) + "\n", encoding="utf-8")
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("stage", choices=("seed", "prepare"))
    for name in ("unixnu", "darwinboot", "cache", "output"):
        parser.add_argument(f"--{name}", type=Path, required=True)
    for name in ("ram-data", "pagani-drivers", "keystore", "touch-firmware", "private-key", "os-raw"):
        parser.add_argument(f"--{name}", type=Path)
    parser.add_argument("--ipsw", default="official", help="local 21H461 restore IPSW or official")
    parser.add_argument("--userdata-bytes", type=lambda value: int(value, 0))
    args = parser.parse_args()
    if args.stage == "prepare":
        for name in ("ram_data", "pagani_drivers", "keystore", "touch_firmware", "private_key", "userdata_bytes"):
            if getattr(args, name) is None:
                parser.error(f"prepare needs --{name.replace('_', '-')}")
    for name, value in vars(args).items():
        if isinstance(value, Path):
            setattr(args, name, value.resolve())
    if args.output.exists():
        parser.error("output directory already exists")
    sys.path.insert(0, str(args.unixnu / "scripts"))
    from unixnu.util import Error

    ipsw = None if args.ipsw == "official" else str(Path(args.ipsw).resolve())
    if ipsw is None:
        ipsw = tomllib.loads((REPO / "board.toml").read_text(encoding="utf-8"))["ipsw"]["url"]
    try:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(prefix=".erhai-install-", dir=args.output.parent) as temporary:
            result = (seed if args.stage == "seed" else prepare)(args, Path(temporary), ipsw)
            result.rename(args.output)
    except (Error, OSError, ValueError, KeyError, subprocess.CalledProcessError, zipfile.BadZipFile) as error:
        parser.exit(1, f"prepare-desktop-install: {error}\n")
    print(f"Prepared local files in {args.output}")


if __name__ == "__main__":
    main()
