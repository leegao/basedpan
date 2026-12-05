#!/usr/bin/env python3
"""Quotiented Output-Layer Equivalence Checker (Concrete + Z3 Symbolic VA Alpha-Renaming).

Verifies that:
  Path 1: panvk -> panthor_emu -> OutputTrace_P
  Path 2: panvk -> panthor2kbase(v, kappa) -> kbase_emu -> OutputTrace_K
satisfy the quotiented simulation relation R_{Q(v, kappa)}.
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path
from typing import Dict, List, Tuple

import z3


def load_jsonl(path: Path) -> List[Dict]:
    events = []
    with path.open("r", encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if line:
                events.append(json.loads(line))
    return events


def parse_hex(v: str) -> int:
    return int(v, 16)


def check_equivalence(panthor_trace: Path, kbase_trace: Path, verbose: bool = True) -> Tuple[bool, str]:
    ev_p = load_jsonl(panthor_trace)
    ev_k = load_jsonl(kbase_trace)

    va_p = {e["logical_bo_id"]: (parse_hex(e["gpu_va"]), e["size_bytes"]) for e in ev_p if e["event"] == "va_bind"}
    va_k = {e["logical_bo_id"]: (parse_hex(e["gpu_va"]), e["size_bytes"]) for e in ev_k if e["event"] == "va_bind"}

    disp_p = [e for e in ev_p if e["event"] == "dispatch"]
    disp_k = [e for e in ev_k if e["event"] == "dispatch"]

    if len(disp_p) != len(disp_k):
        return False, f"Dispatch count mismatch: panthor={len(disp_p)} vs kbase={len(disp_k)}"

    # Build Z3 symbolic VA alpha-renaming constraints:
    # For each logical BO i, delta_i = va_K(i) - va_P(i) (mod 2^64).
    # Verify that every bound BO has identical size and that every dispatch pointer
    # (srdt_va, spd_va, fbd_va, shader_va) transforms consistently under alpha.
    solver = z3.Solver()
    deltas: Dict[int, z3.BitVecRef] = {}
    for bo_id, (base_p, sz_p) in va_p.items():
        if bo_id not in va_k:
            return False, f"Logical BO {bo_id} bound in Panthor trace but missing in Kbase trace"
        base_k, sz_k = va_k[bo_id]
        if sz_p != sz_k:
            return False, f"Logical BO {bo_id} size mismatch: panthor={sz_p} vs kbase={sz_k}"
        d = z3.BitVec(f"delta_bo_{bo_id}", 64)
        deltas[bo_id] = d
        solver.add(z3.BitVecVal(base_p, 64) + d == z3.BitVecVal(base_k, 64))

    def find_bo(va_map: Dict[int, Tuple[int, int]], addr: int) -> int | None:
        for bid, (base, sz) in va_map.items():
            if base <= addr < base + sz:
                return bid
        return None

    for idx, (dp, dk) in enumerate(zip(disp_p, disp_k)):
        if dp["opcode"] != dk["opcode"]:
            return False, f"Dispatch #{idx} opcode mismatch: panthor={dp['opcode']} vs kbase={dk['opcode']}"
        if dp["wg"] != dk["wg"]:
            return False, f"Dispatch #{idx} workgroup dims mismatch: panthor={dp['wg']} vs kbase={dk['wg']}"
        if dp["shader_size"] != dk["shader_size"]:
            return False, f"Dispatch #{idx} shader_size mismatch: panthor={dp['shader_size']} vs kbase={dk['shader_size']}"
        if dp["shader_isa_sha256"] != dk["shader_isa_sha256"]:
            return False, (
                f"Dispatch #{idx} Valhall ISA SHA-256 mismatch: "
                f"panthor={dp['shader_isa_sha256']} vs kbase={dk['shader_isa_sha256']}"
            )

        # Verify VA alpha-renaming for every non-zero descriptor VA.
        for field in ("srdt_va", "spd_va", "fbd_va", "shader_va"):
            vp = parse_hex(dp[field])
            vk = parse_hex(dk[field])
            if vp == 0 and vk == 0:
                continue
            bid_p = find_bo(va_p, vp)
            bid_k = find_bo(va_k, vk)
            if bid_p is None or bid_p != bid_k:
                return False, (
                    f"Dispatch #{idx} field {field} maps to different logical BOs: "
                    f"panthor_bo={bid_p} (0x{vp:x}) vs kbase_bo={bid_k} (0x{vk:x})"
                )
            solver.add(z3.BitVecVal(vp, 64) + deltas[bid_p] == z3.BitVecVal(vk, 64))

    res = solver.check()
    if res != z3.sat:
        return False, f"Z3 VA alpha-renaming UNSAT: {solver.unsat_core()}"

    summary = (
        f"EQUIVALENT (Z3 SAT): {len(disp_p)} shader dispatches matched bit-exact "
        f"(opcode, wg, shader_size, Valhall ISA SHA-256) under bijective VA alpha-renaming "
        f"across {len(va_p)} logical BOs."
    )
    if verbose:
        print(summary)
    return True, summary


def main() -> int:
    parser = argparse.ArgumentParser(description="Verify quotiented output-layer equivalence.")
    parser.add_argument("--panthor-trace", type=Path, required=True)
    parser.add_argument("--kbase-trace", type=Path, required=True)
    args = parser.parse_args()
    ok, msg = check_equivalence(args.panthor_trace, args.kbase_trace, verbose=True)
    if not ok:
        print(f"FAIL: {msg}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
