#!/usr/bin/env python3
"""Automated C-header-vs-spec/kbase_uapi.py ABI parity test (M5.5.5 / V3-11)."""

from __future__ import annotations

import subprocess
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT))

from spec.kbase_uapi import KBASE_IOCTLS


def main() -> int:
    if len(sys.argv) < 2:
        print("Usage: test_spec_header_parity.py <test_m55_pre_silicon_bin>", file=sys.stderr)
        return 2
    proc = subprocess.run(
        [sys.argv[1], "--print-kbase-sizes"],
        capture_output=True,
        text=True,
        check=True,
    )
    c_sizes = {}
    for line in proc.stdout.strip().splitlines():
        name, sz = line.split()
        c_sizes[name] = int(sz)

    mismatches = []
    checked = 0
    for name, spec_def in KBASE_IOCTLS.items():
        if name in c_sizes:
            checked += 1
            if c_sizes[name] != spec_def.size_bytes:
                mismatches.append(
                    f"{name}: C header sizeof={c_sizes[name]} vs spec/kbase_uapi.py={spec_def.size_bytes}"
                )

    if checked < 25:
        print(f"FAIL: too few IOCTLs checked ({checked})", file=sys.stderr)
        return 1
    if mismatches:
        print("FAIL: Kbase UAPI spec/header size mismatches:\n  " + "\n  ".join(mismatches), file=sys.stderr)
        return 1

    print(f"[PASS] M5.5.5 C-header-vs-spec/kbase_uapi.py parity verified ({checked}/{checked} IOCTLs match exact byte size)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
