"""Replace the GPU addon and its matching trust module in the verified Erhai image."""

import argparse
import gzip
import hashlib
import json
import lzma
import os
from pathlib import Path
import runpy
import struct
import subprocess
import sys
import tempfile
import zlib


WORK = Path(__file__).resolve().parent
UPSTREAM = WORK / "metal-a830-upstream/scripts"
BASE_SHA = "4c1f45f436d60efe10507e41113668b4b9aa45b34f69d1cc23fcaf206b3f7d55"
PANEL_SHA = "4273b44fabba46513305ccae5012a2c126d388b6f3f923a90400f298fe419588"
OPEN_RESULT_SHA = "da7d77505a887e77652c7de7a53cf73a49514302dd77ec352b586e96aaa8b04b"
TRUST_SHA = "7416ca4f8377146626bb284e2133c76bee6cb4e3ee0af5d648b186235a7323a7"


def sha(data):
    return hashlib.sha256(data).hexdigest()


def trust_modules(data):
    count, = struct.unpack_from("<I", data)
    offsets = (*struct.unpack_from(f"<{count}I", data, 4), len(data))
    if offsets[0] != 4 * (count + 1) or offsets != tuple(sorted(set(offsets))):
        raise ValueError("invalid trust bundle offsets")
    return [data[start:end] for start, end in zip(offsets, offsets[1:])]


def inventory(payload):
    entries = subprocess.check_output(["mdir", "-i", payload, "-b", "-s", "::/"], text=True)
    return {name: sha(subprocess.check_output(["mtype", "-i", payload, name]))
            for name in entries.splitlines() if name.startswith("::/") and not name.endswith("/")}


def verify_ios_target(binary):
    if len(binary) < 32:
        raise ValueError("truncated Mach-O header")
    magic, cpu, subtype, _, command_count, command_bytes = struct.unpack_from("<6I", binary)
    if (magic, cpu, subtype & 0xffffff) != (0xfeedfacf, 0x0100000c, 0):
        raise ValueError("expected a thin ARM64 Mach-O device binary")
    offset = 32
    end = offset + command_bytes
    if end > len(binary):
        raise ValueError("truncated Mach-O load commands")
    versions = []
    for _ in range(command_count):
        if offset + 8 > end:
            raise ValueError("missing Mach-O load command")
        command, size = struct.unpack_from("<2I", binary, offset)
        if size < 8 or size % 8 or offset + size > end:
            raise ValueError("invalid Mach-O load command size")
        if command == 0x32:  # LC_BUILD_VERSION
            if size < 24:
                raise ValueError("truncated Mach-O build version")
            versions.append(struct.unpack_from("<2I", binary, offset + 8))
        offset += size
    if offset != end or versions != [(2, 0x110000)]:
        raise ValueError("expected an ARM64 device binary targeting iOS 17.0")


def verify_addon(data, artifact_hashes):
    magic, count, reserved, length = struct.unpack_from("<8sIIQ", data)
    if (magic, reserved, length) != (b"NGPUADD2", 0, len(data)):
        raise ValueError("invalid GPU addon header")
    expected = {f"addons/{name}": digest for name, digest in artifact_hashes.items()}
    expected["addons/NativeAdrenoMetal.publish"] = sha(b"1\n")
    offset = 24
    found = {}
    for _ in range(count):
        name_size, mode, size, packed = struct.unpack_from("<IIQQ", data, offset)
        offset += 24
        name = data[offset:offset + name_size]
        offset += (name_size + 7) & ~7
        content = zlib.decompress(data[offset:offset + packed])
        offset += (packed + 7) & ~7
        if not name.endswith(b"\0") or len(content) != size:
            raise ValueError("invalid GPU addon entry")
        path = name[:-1].decode()
        executable = path.rsplit("/", 1)[-1] in {"NativeAdrenoMetal", "libvulkan_freedreno.dylib"}
        if path in found or mode != (0o755 if executable else 0o644):
            raise ValueError(f"invalid GPU addon entry mode or duplicate: {path}")
        found[path] = sha(content)
    if offset != len(data) or found != expected:
        raise ValueError("GPU addon contents differ from the signed bundle")


def verify_turnip_transport(turnip, require_runtime_stage):
    if b"IOAcceleratorES\0" not in turnip:
        raise ValueError("Turnip lacks the accelerator service")
    fixed_report = (b"iokit_open_not_permitted\0", b"iokit_open_not_privileged\0",
                    b"iokit_open_unsupported\0", b"iokit_open_other\0")
    if any(marker in turnip for marker in fixed_report):
        if not all(marker in turnip for marker in fixed_report) or any(
            marker in turnip for marker in (b"TU_DARWIN_SERVICE\0", b"TU_DARWIN_OPEN_TYPE\0")
        ):
            raise ValueError("incomplete or inconsistent fixed-client Turnip artifact")
    elif b"TU_DARWIN_OPEN_TYPE\0" not in turnip or (
        require_runtime_stage and b"iokit_open\0" not in turnip
    ):
        raise ValueError("unrecognized Turnip accelerator transport")
    if require_runtime_stage and not all(marker in turnip for marker in (
        b"iokit_service\0", b"iokit_query\0", b"iokit_device_info\0",
    )):
        raise ValueError("Turnip lacks the direct IOKit initialization diagnostics")


def package(args, stage):
    base = args.base.read_bytes()
    original = args.original_trust.read_bytes()
    # Workspace copy: the base may be any image whose kernel/ADT/Data this workspace already validated
    # (the add-on and its owner trust are rebuilt below); only the original trust bundle is pinned.
    if sha(original) != TRUST_SHA:
        raise ValueError("unexpected original trust bundle")

    bundle = args.artifact / "NativeAdrenoMetal.bundle"
    artifact_hashes = {path.relative_to(args.artifact).as_posix(): sha(path.read_bytes())
                       for path in bundle.rglob("*") if path.is_file()}
    manifest = dict(line.split("  ", 1)[::-1]
                    for line in (args.artifact / "SHA256SUMS").read_text().splitlines())
    if manifest != artifact_hashes:
        raise ValueError("artifact manifest does not match the plugin bundle")

    probe = runpy.run_path(str(WORK / "repack-erhai-metal-control.py"))
    plugin = (bundle / "NativeAdrenoMetal").read_bytes()
    turnip = (bundle / "libvulkan_freedreno.dylib").read_bytes()
    profile = json.loads((bundle / "gpu-build.json").read_text())
    if profile["target"] != "ios" or profile["chip"] != "a830":
        raise ValueError("unexpected plugin target")
    if args.direct_service:
        if (b"NativeAdrenoGpuPublished\0" not in turnip or b"IOAcceleratorES\0" in turnip
                or b"TU_DARWIN_SERVICE\0" in turnip):
            raise ValueError("expected the public direct-service Turnip artifact")
    else:
        verify_turnip_transport(turnip, args.require_runtime_stage)
    if args.require_device_report and (
        b"_erhai_turnip_last_device_failure\0" not in turnip
        or b"_erhai_turnip_begin_device_report\0" not in turnip
        or b"erhai_turnip_last_device_failure\0" not in plugin
        or b"erhai_turnip_begin_device_report\0" not in plugin
        or b"BB create %.43s\0" not in plugin
    ):
        raise ValueError("Turnip failure reporter or plugin consumer is missing")
    if args.require_runtime_stage:
        if not all(marker in plugin for marker in (
            b"BB runtime %.42s\0", b"instance_extensions", b"enum_physical",
            b"device_extensions", b"vkCreateDevice", b"nmb_open ",
        )):
            raise ValueError("Metal plugin lacks the Vulkan runtime failure stages")
    if args.require_open_registry_report and (
        b"IORegistryEntryGetRegistryEntryID\0" not in turnip
        or b"_erhai_turnip_take_open_report\0" not in turnip
        or b"erhai_turnip_take_open_report\0" not in plugin
        or not any(marker in plugin for marker in (
            b"BB r=%08x D=%s T=%s\0", b"BB open D=%s T=%s rc=%08x\0",
        ))
    ):
        raise ValueError("Turnip or Metal plugin lacks the paired registry ID report")
    identities = sorted({probe["probe_identity"](plugin, 8), probe["probe_identity"](turnip, 6)})
    if len(identities) != 2:
        raise ValueError("plugin and Turnip must have distinct signatures")
    for binary in (plugin, turnip):
        verify_ios_target(binary)

    addon = stage / "gpuaddon"
    trust = stage / "trust.bundle"
    subprocess.run([sys.executable, UPSTREAM / "make-gpu-addon.py", "--publish", "--no-daemon", addon],
                   env={**os.environ, "ADRENO_PLUGIN_DIR": str(args.artifact)}, check=True)
    verify_addon(addon.read_bytes(), artifact_hashes)
    subprocess.run([sys.executable, UPSTREAM / "trust-append-module.py",
                    args.original_trust, trust, *identities], check=True)
    modules = trust_modules(trust.read_bytes())
    owner = modules[-1]
    expected_entries = b"".join(bytes.fromhex(identity) + b"\x02\0\0\0" for identity in identities)
    if modules[:-1] != trust_modules(original) or struct.unpack_from("<I16xI", owner) != (2, 2) or owner[24:] != expected_entries:
        raise ValueError("owner trust module differs from the verified pair")

    unpack = probe["unpack"]
    page = probe["PAGE"]
    prefix, fat, dtb = unpack(base)
    payload = stage / "payload.img"
    payload.write_bytes(fat)
    expected = inventory(payload)
    kernel_entry = "::/EFI/UniXNU/Payloads/kernel.macho"
    if args.direct_service and args.kernel is None:
        raise ValueError("the direct-service candidate requires an explicit standard kernel")
    kernel_file = args.kernel
    if kernel_file is None:
        kernel_file = stage / "base-kernel"
        subprocess.run(["mcopy", "-i", payload, kernel_entry, kernel_file], check=True)
    kernel_bytes = kernel_file.read_bytes()
    if kernel_bytes.startswith(b"ERHLZMA1"):
        kernel_bytes = lzma.decompress(kernel_bytes[8:], format=lzma.FORMAT_ALONE)
    if not kernel_bytes.startswith(b"\xcf\xfa\xed\xfe"):
        raise ValueError("unsupported GPU base kernel format")
    # Workspace copy: the replacement kernel deliberately carries the comma-list NativeSandboxGrantProcess grant
    # (the base image's own kernel must not, and is not used when --kernel is given).
    if args.direct_service:
        if (b"NativeSandboxGrant" in kernel_bytes
                or any(marker not in kernel_bytes for marker in (
                    b"starting read-only local iPadOS volumes",
                    b"NativeAdrenoGpuPublished",
                    b"sheng-dpu-pat",
                ))):
            raise ValueError("expected a standard-permissions local-root kernel with GPU display support")
        subprocess.run(["mcopy", "-o", "-i", payload, kernel_file, kernel_entry], check=True)
        expected[kernel_entry] = sha(kernel_file.read_bytes())
    elif args.kernel is not None:
        if not all(marker in kernel_bytes for marker in (
            b"GPU BB open type=%x attach=%u mac=%08x filter=%08x",
            b"starting read-only local iPadOS volumes",
        )):
            raise ValueError("replacement kernel lacks the validated GPU and local-root profile")
        subprocess.run(["mcopy", "-o", "-i", payload, kernel_file, kernel_entry], check=True)
        expected[kernel_entry] = sha(kernel_file.read_bytes())
    for name, source in (("gpuaddon", addon), ("trustcache", trust)):
        entry = "::/EFI/UniXNU/Payloads/kernel.macho." + name
        if entry not in expected:
            raise ValueError(f"baseline is missing {entry}")
        subprocess.run(["mcopy", "-o", "-i", payload, source, entry], check=True)
        expected[entry] = sha(source.read_bytes())
    if inventory(payload) != expected:
        raise ValueError("FAT readback differs")

    fat = payload.read_bytes()
    kernel = gzip.compress(prefix + fat, compresslevel=6, mtime=0) + dtb
    header = bytearray(base[:page])
    struct.pack_into("<I", header, 8, len(kernel))
    image = header + kernel + bytes((-len(kernel) % page) + page)
    if unpack(image) != (prefix, fat, dtb):
        raise ValueError("Android wrapper readback differs")
    with args.output.open("xb") as stream:
        stream.write(image)
    if sha(args.output.read_bytes()) != sha(image):
        raise ValueError("written image differs")
    print(f"Verified two signed ARM64 binaries, matching owner trust, and {len(expected)} FAT files")
    print(f"{args.output} SHA-256 {sha(image)}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("artifact", "base", "original-trust", "output"):
        parser.add_argument("--" + name, required=True, type=lambda value: Path(value).resolve())
    parser.add_argument("--require-device-report", action="store_true")
    parser.add_argument("--require-runtime-stage", action="store_true")
    parser.add_argument("--require-open-registry-report", action="store_true")
    parser.add_argument("--kernel", type=lambda value: Path(value).resolve())
    parser.add_argument("--direct-service", action="store_true",
                        help="use the public Direct IOKit artifact with an explicit standard-permissions kernel")
    with tempfile.TemporaryDirectory(prefix="erhai-metal-accelerator-") as directory:
        package(parser.parse_args(), Path(directory))
