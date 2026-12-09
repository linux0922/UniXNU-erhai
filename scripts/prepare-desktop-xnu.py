#!/usr/bin/env python3
"""Build the pinned Erhai XNU tree and its compiler records from source."""

import argparse
import os
from pathlib import Path
import platform
import runpy
import shutil
import subprocess
import sys
import uuid


REPO = Path(__file__).resolve().parents[1]
LINUX_REVISION = "c1ecc5b74c9dc4ced13bcfbd81a2c3998025a5e5"


def configure_linux(tree, upstream):
    toolchain = Path(os.environ.get("UNIXNU_TOOLCHAIN", "/opt/unixnu-linux")).resolve()
    clt = toolchain / "CommandLineTools/usr"
    xcode = toolchain / "XcodeDefault.xctoolchain/usr"
    clang = toolchain / "llvm/bin/clang"
    for path in (clang, clt / "bin/ld", clt / "bin/xnu-host-cc", clt / "libexec/migcom",
                 xcode / "bin/iig", Path("/usr/bin/xcrun"), toolchain / "bin/lzfse"):
        if not path.is_file():
            raise ValueError(f"{path} missing. Run the pinned UniXNU scripts/linux/setup-toolchain.py")
    linux = tree / "scripts/linux"
    linux.mkdir(exist_ok=True)
    for name in ("linux/prepare-xnu.py", "linux/TargetConditionals.h", "linux/xcrun", "pbxproj.py"):
        data = subprocess.check_output(["git", "-C", upstream, "show",
                                       f"{LINUX_REVISION}:scripts/{name}"])
        path = tree / "scripts" / name
        if not path.is_file():
            path.write_bytes(data)
        elif path.read_bytes() != data:
            raise ValueError(f"Linux tool helper differs from the pin: {path}")
    (linux / "xcrun").chmod(0o755)
    sdk = tree / ".cache/fakeroot"
    os.environ.update(
        PATH=os.pathsep.join([str(linux), str(clt / "bin"), str(toolchain / "bin"), os.environ.get("PATH", "")]),
        LC_ALL="C", CLT_PREFIX=str(clt), XCTOOLCHAIN_PREFIX=str(xcode),
        XNU_TOOLCHAIN_BIN=f'{clt / "bin"} {xcode / "bin"}',
        UNIXNU_SDKROOT=str(sdk), UNIXNU_SDK_VERSION="17.0",
        UNIXNU_PLATFORM_PATH=str(sdk / "Platforms/iPhoneOS.platform"), CROSS_CLANG=str(clang),
        DARWIN_TRIPLE="arm64-apple-ios17.0",
        CROSS_EXTRA_FLAGS="-mllvm -disable-atexit-based-global-dtor-lowering",
        CCC_OVERRIDE_OPTIONS="# +-Wno-missing-designated-field-initializers +-Wno-unused-but-set-global",
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=lambda value: Path(value).resolve(), required=True)
    parser.add_argument("--source", type=lambda value: Path(value).resolve(),
                        help="local upstream Git repository to seed the pinned checkout")
    parser.add_argument("--unixnu", type=lambda value: Path(value).resolve(),
                        default=Path.home() / "UniXNU", help="UniXNU checkout carrying Linux host tools")
    parser.add_argument("--jobs", type=int)
    parser.add_argument("--data-volume-uuid", type=uuid.UUID,
                        default=os.environ.get("ERHAI_DATA_VOLUME_UUID"), required="ERHAI_DATA_VOLUME_UUID" not in os.environ)
    args = parser.parse_args()
    if args.jobs is not None and args.jobs < 1:
        parser.error("--jobs must be positive")
    wrapper = runpy.run_path(str(REPO / "unixnu"))
    try:
        core = wrapper["prepare"](REPO, args.source)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"prepare-desktop-xnu: {error}\n")
    sys.path.insert(0, str(core / "scripts"))
    from unixnu import cli, kernel
    from unixnu.util import Error

    options = ["--device", str(REPO), "--out", str(args.output)]
    if args.jobs:
        options += ["--jobs", str(args.jobs)]
    cli_parser = cli.parser()
    try:
        config = cli.Context(cli_parser.parse_args(["defconfig", "erhai_defconfig", *options]))
        cli.cmd_defconfig(config)
        with config.config_path.open("a", encoding="utf-8") as stream:
            stream.write((REPO / "configs/erhai_desktop_defconfig").read_text(encoding="utf-8"))
            stream.write(f'\nCONFIG_XNU_OWNER_DATA_VOLUME_UUID="{str(args.data_volume_uuid).upper()}"\n')
        context = cli.Context(cli_parser.parse_args(["build", "kernel", *options]))
        context.need_config()
        overlay = args.output / ".erhai-desktop-source"
        driver = overlay / "drivers/BootProgress"
        if not driver.exists():
            shutil.copytree(REPO / "drivers/BootProgress", driver)
        progress = REPO / "patches/desktop-boot-progress.patch"
        patch = ["git", "-C", overlay, "apply"]
        current = subprocess.run([*patch, "--reverse", "--check", progress], capture_output=True)
        if current.returncode:
            subprocess.run([*patch, progress], check=True)
        context.args.local_module = [f"driver:BootProgress={driver}"]
        modules = cli.prepare(context, ["kernel"])
        if platform.system() == "Linux":
            configure_linux(context.tree, args.unixnu)
        shutil.copyfile(REPO / "patches/desktop-xnu-source.patch",
                        context.tree / "scripts/desktop-xnu-source.patch")
        os.environ["XNU_ERHAI_DESKTOP_RECORDS"] = "1"
        objects = context.tree / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837"
        marker = objects / ".erhai-link-records"
        marker.unlink(missing_ok=True)
        kernel.build(context, modules)
        required = ("link.filelist", "bsd/DEVELOPMENT/bsd_init.o.json",
                    "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json",
                    "mach.development.bcm2837.link/mach.development.bcm2837.linkarguments",
                    "mach.development.bcm2837.link/mach.development.bcm2837.linkarchives")
        if not marker.is_file() or any(not (objects / name).is_file() for name in required):
            raise ValueError("The desktop XNU compiler and linker records are incomplete")
    except (Error, OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"prepare-desktop-xnu: {error}\n")
    print(f"Prepared source XNU tree in {context.tree}")


if __name__ == "__main__":
    main()
