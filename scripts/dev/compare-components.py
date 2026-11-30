#!/usr/bin/env python3
"""Compare the prelink component lists of two Erhai build directories."""
import json
import sys
from pathlib import Path

KEYS = ("components", "codeless_components", "original_sha256",
        "original_executable_sha256", "early_security_initializers")


def main():
    a = json.loads((Path(sys.argv[1]) / "kernel.json").read_text())
    b = json.loads((Path(sys.argv[2]) / "kernel.json").read_text())
    for key in KEYS:
        same = a.get(key) == b.get(key)
        print(f"{key}: {'same' if same else 'DIFF'}")
        if not same and key in ("components", "codeless_components"):
            sa = set(a.get(key, ()))
            sb = set(b.get(key, ()))
            for item in sorted(sa - sb):
                print("  only in first :", item)
            for item in sorted(sb - sa):
                print("  only in second:", item)


if __name__ == "__main__":
    main()
