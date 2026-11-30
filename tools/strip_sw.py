#!/usr/bin/env python3
"""Produce a copy of erhai-a830-frame.inc without the SW diagnostic row.

Keeps the original file untouched: the stripped text goes to the path given on
the command line, so a variant build can swap it in and out around a build.
"""
import sys
from pathlib import Path

SOURCE = Path("F:/erhai-gpu/work/erhai-a830-frame.inc")
EXTERN_MARK = "/* Display-side swap verdict"
BRANCH_MARK = "/* No failure and no backboardd open record to report"
ORIGINAL_CALL = """        snprintf(buffer, capacity, "GPU BB o=%u g=%u/%u m=%u rc=%x", bb_opens,
                 __atomic_load_n(&native_sandbox_grant_grants, __ATOMIC_RELAXED),
                 __atomic_load_n(&native_sandbox_grant_services, __ATOMIC_RELAXED),
                 uint32_t(failure >> 32), uint32_t(failure));
        return;
"""


def main():
    out = Path(sys.argv[1])
    text = SOURCE.read_text()

    # 1. the extern block
    start = text.index(EXTERN_MARK)
    end = text.index("extern \"C\" volatile uint64_t native_legacy_rej_surface[7];", start)
    end = text.index("\n", end) + 1
    text = text[:start] + text[end:]

    # 2. the failure guard + the SW branch
    guard = """        if (failure) {
            snprintf(buffer, capacity, "GPU BB o=%u g=%u/%u m=%u rc=%x", bb_opens,
                     __atomic_load_n(&native_sandbox_grant_grants, __ATOMIC_RELAXED),
                     __atomic_load_n(&native_sandbox_grant_services, __ATOMIC_RELAXED),
                     uint32_t(failure >> 32), uint32_t(failure));
            return;
        }
"""
    start = text.index(guard)
    tail = text.index("        return;\n    }\n", text.index(BRANCH_MARK))
    text = text[:start] + ORIGINAL_CALL + text[tail + len("        return;\n"):]

    assert "SW a=%u" not in text and BRANCH_MARK not in text, "strip failed"
    depth = 0
    for line in text.splitlines():
        depth += line.split("//")[0].count("{") - line.split("//")[0].count("}")
    assert depth == 0, f"brace depth {depth}"
    out.write_text(text)
    print(f"{out} written, {len(text)} bytes, brace depth 0")


if __name__ == "__main__":
    main()
