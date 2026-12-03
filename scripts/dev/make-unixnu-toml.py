#!/usr/bin/env python3
"""Write the loader configuration the image carries at ::/EFI/UniXNU/unixnu.toml.

It is board.toml's boot arguments in the form the loader reads, plus the two action entries that let
the menu restart or power off. Generating it here means a build does not need a donor image for the
one part that is plain text, and means the arguments a builder boots with are the ones in
board.toml - not a copy that drifted.

    scripts/dev/make-unixnu-toml.py --out work/unixnu.toml [--title "..."] [--initrd none]

`timeout = 0` is what the image that reached the Home Screen carries: the menu does not wait. The
`timeout` in board.toml is the ABL's, not the loader's, and copying it here would put a ten-second
menu in front of every boot.
"""
import argparse
import sys
import tomllib
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]


def escape(value: str) -> str:
    return value.replace("\\", "\\\\").replace('"', '\\"')


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--board", type=Path, default=REPO / "board.toml")
    parser.add_argument("--title", help="menu title (default: [payload] title)")
    parser.add_argument("--initrd", default="Payloads/data.dbrdisk",
                        help="initrd path, or 'none' to leave the field out")
    args = parser.parse_args()

    board = tomllib.loads(args.board.read_text())
    payload = board["payload"]
    title = args.title or payload.get("title") or board["board"]["description"]
    arguments = payload["kernel_args"]

    lines = [
        "version = 1",
        "[boot]",
        "timeout = 0",
        'default = "xnu"',
        "[kits]",
        "autoload = false",
        "[[entry]]",
        'id = "xnu"',
        f'title = "{escape(title)}"',
        'type = "xnu"',
        'path = "Payloads/kernel.macho"',
    ]
    if args.initrd.lower() != "none":
        lines.append(f'initrd = "{args.initrd}"')
    lines += [
        f'args = "{escape(" ".join(arguments))}"',
        "[[entry]]",
        'id = "reset"',
        'title = "Restart"',
        'type = "action"',
        'action = "reset"',
        "[[entry]]",
        'id = "shutdown"',
        'title = "Power off"',
        'type = "action"',
        'action = "shutdown"',
    ]
    text = "\n".join(lines) + "\n"
    args.out.parent.mkdir(parents=True, exist_ok=True)
    # Explicit LF: the loader does not care, but a CRLF copy would differ from every image
    # this project produced and break a byte comparison for no reason.
    args.out.write_text(text, newline="\n")
    print(f"{args.out}  {len(text)} bytes  {len(arguments)} arguments")
    return 0


if __name__ == "__main__":
    sys.exit(main())
