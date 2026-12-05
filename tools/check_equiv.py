#!/usr/bin/env python3
"""Quotiented Output-Layer Equivalence Checker (Concrete + Z3 Symbolic VA Alpha-Renaming).

Verifies that:
  Path 1: panvk -> panthor_emu -> OutputTrace_P
  Path 2: panvk -> panthor2kbase(v, kappa) -> kbase_emu -> OutputTrace_K
satisfy the quotiented simulation relation R_{Q(v, kappa)}, including multi-stage
SPD_0..SPD_3 shader binaries and multi-interval BO bindings (2x ringbuffers / partial maps).
"""

from __future__ import annotations

import argparse
import json
import sys
from collections import defaultdict
from pathlib import Path
from typing import Dict, List, Optional, Tuple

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


def collect_va_intervals(events: List[Dict]) -> Dict[int, List[Tuple[int, int]]]:
    """Collects all (gpu_va, size_bytes) intervals per logical_bo_id without overwriting."""
    by_bo: Dict[int, List[Tuple[int, int]]] = defaultdict(list)
    for e in events:
        if e["event"] == "va_bind":
            iv = (parse_hex(e["gpu_va"]), int(e["size_bytes"]))
            by_bo[e["logical_bo_id"]].append(iv)
    return dict(by_bo)


def find_bo_interval(
    va_map: Dict[int, List[Tuple[int, int]]], addr: int
) -> Optional[Tuple[int, int]]:
    for bid, intervals in va_map.items():
        for iv_idx, (base, sz) in enumerate(intervals):
            if base <= addr < base + sz:
                return bid, iv_idx
    return None


def check_equivalence(panthor_trace: Path, kbase_trace: Path, verbose: bool = True) -> Tuple[bool, str]:
    ev_p = load_jsonl(panthor_trace)
    ev_k = load_jsonl(kbase_trace)

    va_p = collect_va_intervals(ev_p)
    va_k = collect_va_intervals(ev_k)

    disp_p = [e for e in ev_p if e["event"] == "dispatch"]
    disp_k = [e for e in ev_k if e["event"] == "dispatch"]

    if len(disp_p) != len(disp_k):
        return False, f"Dispatch count mismatch: panthor={len(disp_p)} vs kbase={len(disp_k)}"

    solver = z3.Solver()
    deltas: Dict[Tuple[int, int], z3.BitVecRef] = {}
    total_intervals = 0
    for bo_id, ivs_p in va_p.items():
        if bo_id not in va_k:
            return False, f"Logical BO {bo_id} bound in Panthor trace but missing in Kbase trace"
        ivs_k = va_k[bo_id]
        if len(ivs_p) != len(ivs_k):
            return False, (
                f"Logical BO {bo_id} interval count mismatch: "
                f"panthor={len(ivs_p)} vs kbase={len(ivs_k)}"
            )
        for iv_idx, ((base_p, sz_p), (base_k, sz_k)) in enumerate(zip(ivs_p, ivs_k)):
            if sz_p != sz_k:
                return False, (
                    f"Logical BO {bo_id} interval #{iv_idx} size mismatch: "
                    f"panthor={sz_p} vs kbase={sz_k}"
                )
            d = z3.BitVec(f"delta_bo_{bo_id}_iv_{iv_idx}", 64)
            deltas[(bo_id, iv_idx)] = d
            solver.add(z3.BitVecVal(base_p, 64) + d == z3.BitVecVal(base_k, 64))
            total_intervals += 1

    def check_va_pair(label: str, vp: int, vk: int) -> Optional[str]:
        if vp == 0 and vk == 0:
            return None
        loc_p = find_bo_interval(va_p, vp)
        loc_k = find_bo_interval(va_k, vk)
        if loc_p is None or loc_p != loc_k:
            return (
                f"{label} maps to different logical BO/interval: "
                f"panthor={loc_p} (0x{vp:x}) vs kbase={loc_k} (0x{vk:x})"
            )
        solver.add(z3.BitVecVal(vp, 64) + deltas[loc_p] == z3.BitVecVal(vk, 64))
        return None

    total_stages_checked = 0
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

        for field in ("srdt_va", "spd_va", "fbd_va", "shader_va"):
            err = check_va_pair(f"Dispatch #{idx} field {field}", parse_hex(dp[field]), parse_hex(dk[field]))
            if err:
                return False, err

        stages_p = dp.get("stages", [])
        stages_k = dk.get("stages", [])
        if len(stages_p) != len(stages_k):
            return False, (
                f"Dispatch #{idx} active SPD stage count mismatch: "
                f"panthor={len(stages_p)} vs kbase={len(stages_k)}"
            )
        for s_idx, (sp, sk) in enumerate(zip(stages_p, stages_k)):
            if sp["shader_size"] != sk["shader_size"]:
                return False, (
                    f"Dispatch #{idx} stage #{s_idx} (r{sp['reg']}) shader_size mismatch: "
                    f"panthor={sp['shader_size']} vs kbase={sk['shader_size']}"
                )
            if sp["shader_isa_sha256"] != sk["shader_isa_sha256"]:
                return False, (
                    f"Dispatch #{idx} stage #{s_idx} (r{sp['reg']}) Valhall ISA SHA-256 mismatch: "
                    f"panthor={sp['shader_isa_sha256']} vs kbase={sk['shader_isa_sha256']}"
                )
            for sfield in ("spd_va", "shader_va"):
                err = check_va_pair(
                    f"Dispatch #{idx} stage #{s_idx} {sfield}",
                    parse_hex(sp[sfield]),
                    parse_hex(sk[sfield]),
                )
                if err:
                    return False, err
            total_stages_checked += 1

    res = solver.check()
    if res != z3.sat:
        return False, f"Z3 VA alpha-renaming UNSAT: {solver.unsat_core()}"

    summary = (
        f"EQUIVALENT (Z3 SAT): {len(disp_p)} shader dispatches ({total_stages_checked} SPD stages) "
        f"matched bit-exact under bijective VA alpha-renaming across "
        f"{len(va_p)} logical BOs ({total_intervals} VA intervals)."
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
