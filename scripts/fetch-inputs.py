#!/usr/bin/env python3
"""Materialise the non-repo build inputs from their pinned revisions.

The developer lane fetches several upstream trees:

  baseline/   the device tree this repo's linker compiles against
              (xuqian-git/UniXNU-erhai at baseline/PIN, plus the local overlay in baseline/)
  reference   the A830 compile reference (Shad0w23333/UniXNU-Pagani_SM8750 at baseline/PIN-PAGANI)
  smmu4k      the A830 build's pinned ArmSmmu4K kit
  lwext4      the local-UFS ext4 source at baseline/PIN-LWEXT4

The trees are fetched from codeload by commit.

    python3 scripts/fetch-inputs.py --work work/inputs
"""
import argparse
import shutil
import subprocess
import sys
import tarfile
import tempfile
import urllib.request
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
BASELINE_REPO = "xuqian-git/UniXNU-erhai"
REFERENCE_REPO = "Shad0w23333/UniXNU-Pagani_SM8750"
# The A830 driver was written against this commit of the SMMU kit. Later commits change
# ArmSmmu4KLiveArena, and NativeAdrenoSmmuMemory.cpp then fails to aggregate-initialise it - which is
# why the A830 archive build pins the kit instead of taking whatever ../UniXNU has checked out.
SMMU_REPO = "UniXNU/ArmSmmu4K"
LWEXT4_REPO = "gkostka/lwext4"


def pinned(name):
    return (REPO / "baseline" / name).read_text().strip()


def fetch(repo, revision, destination):
    url = f"https://codeload.github.com/{repo}/tar.gz/{revision}"
    print(f"  fetch {repo}@{revision[:8]} -> {destination}")
    with tempfile.TemporaryDirectory() as tmp:
        archive = Path(tmp) / "tree.tgz"
        with urllib.request.urlopen(url, timeout=180) as response, open(archive, "wb") as handle:
            shutil.copyfileobj(response, handle)
        with tarfile.open(archive) as tar:
            members = tar.getmembers()
            root = members[0].name.split("/")[0]
            for member in members:
                member.name = member.name[len(root) + 1:] or "."
            tar.extractall(destination)


def overlay(destination):
    source = REPO / "baseline"
    copied = 0
    for path in source.rglob("*"):
        if not path.is_file() or path.name in {"PIN", "PIN-PAGANI", "PIN-SMMU", "PIN-LWEXT4", "README.md"}:
            continue
        if path.relative_to(source).parts[0] == "a830":
            continue
        rel = path.relative_to(source)
        target = destination / rel
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(path, target)
        copied += 1
    return copied


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--work", type=Path, default=REPO / "work/inputs")
    parser.add_argument("--skip-reference", action="store_true")
    args = parser.parse_args()

    args.work.mkdir(parents=True, exist_ok=True)
    baseline = args.work / "baseline"
    if baseline.exists():
        shutil.rmtree(baseline)
    baseline.mkdir()

    print("inputs")
    fetch(BASELINE_REPO, pinned("PIN"), baseline)
    count = overlay(baseline)
    print(f"  overlay {count} files from baseline/")
    if not (baseline / "scripts/link-usb-source-kernel.py").exists():
        raise SystemExit("baseline tree is incomplete: no scripts/link-usb-source-kernel.py")

    if not args.skip_reference:
        reference = args.work / "reference"
        if reference.exists():
            shutil.rmtree(reference)
        reference.mkdir()
        fetch(REFERENCE_REPO, pinned("PIN-PAGANI"), reference)

    # <kits>/ArmSmmu4K, because the archive build puts -I on each child of a kits directory.
    smmu = args.work / "smmu4k" / "ArmSmmu4K"
    if smmu.exists():
        shutil.rmtree(smmu)
    smmu.mkdir(parents=True)
    fetch(SMMU_REPO, pinned("PIN-SMMU"), smmu)
    lwext4 = args.work / "lwext4"
    if lwext4.exists():
        shutil.rmtree(lwext4)
    lwext4.mkdir()
    fetch(LWEXT4_REPO, pinned("PIN-LWEXT4"), lwext4)

    print("\nuse with:")
    print(f"  --baseline {baseline}")
    if not args.skip_reference:
        print(f"  --reference {args.work / 'reference'}")
    print(f"  --kits {args.work / 'smmu4k'}   (with baseline/a830/kits)")
    print("\nStill required, and not downloadable here: the iPadOS IPSW, the prepared UniXNU tree")
    print("(./unixnu --prepare), a base image, and the macOS-built GPU addon + trust bundle.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
