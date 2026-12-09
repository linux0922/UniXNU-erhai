#!/usr/bin/env python3
"""Prepare local Erhai installation materials and build a desktop boot candidate."""

import argparse
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import sys
import tarfile
import tempfile
import tomllib


REPO = Path(__file__).resolve().parents[1]
GITHUB_REPO = "linux0922/UniXNU-erhai"
GPU_WORKFLOW = "erhai-s9-userspace.yml"
GPU_ARTIFACT = "erhai-s9-metal-userspace-arm64-ios17"
UEFI = runpy.run_path(str(REPO / "scripts/build-erhai-uefi.py"))
INSTALL = runpy.run_path(str(REPO / "scripts/prepare-desktop-install.py"))
SOURCES = {
    "unixnu": ("UniXNU/UniXNU", UEFI["UNIXNU_REV"]),
    "darwinboot": ("UniXNU/DarwinBoot", UEFI["DARWINBOOT_REV"]),
    "pagani_drivers": ("IssacL04/UniXNU-Pagani-Drivers", INSTALL["USB"]["PAGANI_REV"]),
    "keystore": ("UniXNU/NativeKeyStoreEvents", INSTALL["KEYSTORE_REV"]),
}


def run(*args, **kwargs):
    return subprocess.run([str(value) for value in args], cwd=REPO, check=True, **kwargs)


def read_config(path):
    config = tomllib.loads(path.read_text(encoding="utf-8"))
    required = ("output", "owner_key", "ram_data", "touch_firmware", "stock_uefi",
                "setup_boot", "iomem", "uefi", "uefi_python", "userdata_bytes")
    for name in required:
        if name not in config:
            raise ValueError(f"Missing configuration field: {name}")
    path_keys = (*SOURCES, "output", "owner_key", "ram_data", "touch_firmware",
                 "stock_uefi", "setup_boot", "iomem", "uefi", "uefi_python",
                 "gpu_artifact", "toolchain", "clang_bin", "edk_tools", "ipsw_cache")
    for name in path_keys:
        if name in config:
            config[name] = (path.parent / Path(config[name]).expanduser()).resolve()
    ipsw = config.get("ipsw", "official")
    config["ipsw"] = ipsw if ipsw == "official" else (path.parent / ipsw).resolve()
    return config


def preflight(config, env):
    if sys.platform != "linux" or sys.version_info < (3, 12):
        raise ValueError("Use Linux or WSL with Python 3.12+. Generate RAM Data on macOS first")
    chip = env.get("UNIXNU_UNIQUE_CHIP_ID", "")
    if not re.fullmatch(r"(?:0x)?[a-fA-F0-9]{16}", chip):
        raise ValueError("Set UNIXNU_UNIQUE_CHIP_ID to the local device's 16-digit chip ID")
    capacity = config["userdata_bytes"]
    if type(capacity) is not int or capacity % 4096 or capacity < INSTALL["DISK_BYTES"]:
        raise ValueError(f"userdata_bytes must be a multiple of 4096 and at least {INSTALL['DISK_BYTES']}")
    if config["output"].exists():
        raise ValueError(f"Choose a new output directory: {config['output']}")
    if config["owner_key"].is_relative_to(REPO):
        raise ValueError("Choose an owner_key path outside the source checkout")
    for key in ("touch_firmware", "stock_uefi", "setup_boot", "iomem", "uefi_python"):
        if not config[key].is_file():
            raise ValueError(f"{key} is missing: {config[key]}")
    for name in ("seed.json", "data.dbrdisk"):
        if not (config["ram_data"] / name).is_file():
            raise ValueError(f"ram_data is missing {name}. Run the macOS seed step")
    if config["ipsw"] != "official" and not config["ipsw"].is_file():
        raise ValueError(f"IPSW file is missing: {config['ipsw']}")
    toolchain = config.get("toolchain", Path(env.get("UNIXNU_TOOLCHAIN", "/opt/unixnu-linux")))
    env["UNIXNU_TOOLCHAIN"] = str(toolchain)
    env.setdefault("ERHAI_XNU_LD", str(toolchain / "CommandLineTools/usr/bin/ld"))
    env["PATH"] = os.pathsep.join((str(toolchain / "llvm/bin"), str(toolchain / "bin"), env["PATH"]))
    for name in ("llvm/bin/clang", "CommandLineTools/usr/bin/ld", "bin/lzfse"):
        if not (toolchain / name).is_file():
            raise ValueError(f"UniXNU toolchain is missing {toolchain / name}")
    for name in ("git", "make", "cmake", "ninja", "unifdef", "nasm", "openssl",
                 "llvm-ar", "llvm-nm", "llvm-objcopy", "mke2fs", "e2cp", "e2fsck", "debugfs"):
        if not shutil.which(name, path=env["PATH"]):
            raise ValueError(f"Missing build tool: {name}")
    uefi = config["uefi"]
    UEFI["check_revision"](uefi, UEFI["UEFI_REV"])
    if not (uefi / "Binaries/pagani").is_dir():
        raise ValueError("UEFI checkout is missing Binaries/pagani. Initialise its submodules")
    edk = config.get("edk_tools", Path(env.get("EDK_TOOLS_PATH", str(uefi / "Mu_Basecore/BaseTools"))))
    if not (edk / "Source/C/bin/GenFv").is_file():
        raise ValueError(f"Compiled EDK2 BaseTools missing at {edk}")
    env["EDK_TOOLS_PATH"] = str(edk)
    env["PATH"] = os.pathsep.join((str(edk / "Source/C/bin"), env["PATH"]))
    clang_bin = config.get("clang_bin")
    if clang_bin:
        env["CLANG_BIN"] = str(clang_bin) + "/"
    if not env.get("CLANG_BIN") or any(
            not (Path(env["CLANG_BIN"]) / name).is_file() for name in ("clang", "llvm-lib", "lld-link")):
        raise ValueError("Set clang_bin to the UEFI LLVM bin directory")
    env["CLANG_BIN"] = env["CLANG_BIN"].rstrip("/") + "/"
    run(config["uefi_python"], "-c", "import edk2toolext, uefi_firmware", env=env)
    if "gpu_artifact" in config:
        if not (config["gpu_artifact"] / "SHA256SUMS").is_file():
            raise ValueError("gpu_artifact must contain the extracted SHA256SUMS and plugin bundle")
    elif not shutil.which("gh", path=env["PATH"]):
        raise ValueError("Install and authenticate gh, or supply an extracted gpu_artifact")
    if "gpu_run" in config and (type(config["gpu_run"]) is not int or config["gpu_run"] <= 0):
        raise ValueError("gpu_run must be a positive GitHub Actions run ID")
    for name, (_, revision) in SOURCES.items():
        if name in config:
            UEFI["check_revision"](config[name], revision)


def checkout(repo, revision, folder):
    folder.parent.mkdir(parents=True, exist_ok=True)
    run("git", "init", "--quiet", folder)
    run("git", "-C", folder, "fetch", "--quiet", "--depth", "1", f"https://github.com/{repo}.git", revision)
    run("git", "-C", folder, "checkout", "--quiet", "--detach", "FETCH_HEAD")


def gpu_artifact(config, output):
    if "gpu_artifact" in config:
        return config["gpu_artifact"]
    run_id = config.get("gpu_run")
    if not run_id:
        result = run("gh", "run", "list", "--repo", GITHUB_REPO, "--workflow", GPU_WORKFLOW,
                     "--branch", "main", "--status", "success", "--limit", "1", "--json", "databaseId",
                     capture_output=True, text=True)
        runs = json.loads(result.stdout)
        if not runs:
            raise ValueError("No successful S9 userspace run. Set gpu_run or pass gpu_artifact")
        run_id = runs[0]["databaseId"]
    print(f"Using S9 userspace Actions run {run_id}", flush=True)
    with tempfile.TemporaryDirectory(prefix="erhai-gpu-download-") as temporary:
        run("gh", "run", "download", run_id, "--repo", GITHUB_REPO,
            "--name", GPU_ARTIFACT, "--dir", temporary)
        with tarfile.open(Path(temporary) / "erhai-s9-userspace.tgz", "r:gz") as archive:
            archive.extractall(output, filter="data")
    return output


def build(config, env):
    out = config["output"]
    out.mkdir(parents=True, exist_ok=False)
    gpu = gpu_artifact(config, out / "gpu-artifact")
    sources = {}
    for name, (repo, revision) in SOURCES.items():
        sources[name] = config.get(name, out / "sources" / name)
        if name not in config:
            checkout(repo, revision, sources[name])
    install = out / "install"
    run(sys.executable, REPO / "scripts/prepare-desktop-install.py", "prepare",
        "--unixnu", sources["unixnu"], "--darwinboot", sources["darwinboot"],
        "--pagani-drivers", sources["pagani_drivers"], "--keystore", sources["keystore"],
        "--ipsw", config["ipsw"], "--cache", config.get("ipsw_cache", out / "restore"),
        "--touch-firmware", config["touch_firmware"], "--private-key", config["owner_key"],
        "--ram-data", config["ram_data"], "--userdata-bytes", config["userdata_bytes"],
        "--output", install, env=env)
    run(sys.executable, REPO / "tools/build", "all", "--standard-permissions", "--build-xnu",
        "--ipsw", config["ipsw"], "--ipsw-out", out / "ipsw",
        "--xnu-out", out / "xnu", "--install-inputs", install, "--unixnu", sources["unixnu"],
        "--gpu-artifact", gpu, "--gpu-out", out / "gpu",
        "--uefi", config["uefi"], "--darwinboot-u", sources["darwinboot"],
        "--uefi-python", config["uefi_python"], "--stock-uefi", config["stock_uefi"],
        "--iomem", config["iomem"], "--setup-boot", config["setup_boot"],
        "--dtb-out", out / "dtb",
        "--uefi-work", out / "uefi", "--work", out / "inputs",
        "--a830-out", out / "a830/libErhaiS9Metal639.a",
        "--display-out", out / "display/libErhaiPresentDisplay.late.a",
        "--toml-out", out / "unixnu.toml", "--out", out / "erhai-desktop-candidate.img", env=env)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--config", type=Path, required=True, help="local build TOML")
    parser.add_argument("--check", action="store_true", help="check local prerequisites before building")
    args = parser.parse_args()
    try:
        config = read_config(args.config.resolve())
        env = os.environ.copy()
        preflight(config, env)
        if args.check:
            print("Local prerequisites passed")
        else:
            build(config, env)
    except (OSError, ValueError, TypeError, KeyError, subprocess.CalledProcessError, tarfile.TarError) as error:
        parser.exit(1, f"build-desktop-first-install: {error}\n")


if __name__ == "__main__":
    main()
