#!/usr/bin/env python3
"""Programmatic extractor: compiles spec/semantics_dsl.py into C++20 translation code.

Outputs:
  - <out_dir>/panthor2kbase_spec_gen.hpp
  - <out_dir>/panthor2kbase_spec_gen.cpp
"""

from __future__ import annotations

import argparse
from pathlib import Path
from typing import List

from kbase_versions import PROFILES
from panthor_uapi import PANTHOR_IOCTLS
from semantics_dsl import (
    And,
    CallRuntime,
    EmitKbase,
    Expr,
    If,
    NormalizeStream,
    Not,
    ProfilePred,
    ReturnOk,
    Seq,
    Stmt,
    build_panthor_to_kbase_spec,
)


def emit_expr_cpp(expr: Expr) -> str:
    if isinstance(expr, ProfilePred):
        mapping = {
            "always_true": "true",
            "supports_mem_alloc_ex": "cfg.supportsMemAllocEx()",
            "supports_tiler_heap_buf_desc_va": "cfg.supportsTilerHeapBufDescVa()",
            "effective_single_csg": "cfg.effectiveSingleCsg()",
            "use_fixed_va_strategy": "(cfg.dof.va_strategy == VaStrategy::kFixedVa && cfg.supportsFixedVa())",
            "enable_grow_on_gpf": "cfg.dof.enable_grow_on_gpf",
            "requires_deferred_sync_drain": "cfg.quirks.requires_deferred_sync_drain",
            "strict_oom_vt_end_check": "cfg.quirks.strict_oom_vt_end_check",
            "non_coherent_l2": "cfg.quirks.non_coherent_l2",
        }
        return mapping[expr.name]
    if isinstance(expr, Not):
        return f"(!({emit_expr_cpp(expr.inner)}))"
    if isinstance(expr, And):
        return f"(({emit_expr_cpp(expr.lhs)}) && ({emit_expr_cpp(expr.rhs)}))"
    raise TypeError(f"Unsupported Expr node: {expr!r}")


def emit_stmt_cpp(stmt: Stmt, indent: int = 2) -> List[str]:
    pad = " " * indent
    lines: List[str] = []
    if isinstance(stmt, Seq):
        for step in stmt.steps:
            lines.extend(emit_stmt_cpp(step, indent))
    elif isinstance(stmt, If):
        lines.append(f"{pad}if ({emit_expr_cpp(stmt.cond)}) {{")
        lines.extend(emit_stmt_cpp(stmt.then_branch, indent + 2))
        lines.append(f"{pad}}} else {{")
        lines.extend(emit_stmt_cpp(stmt.else_branch, indent + 2))
        lines.append(f"{pad}}}")
    elif isinstance(stmt, CallRuntime):
        if stmt.op == "noop":
            lines.append(f"{pad}(void)rt;")
        else:
            args_str = ", ".join(stmt.args)
            lines.append(f"{pad}if (int rc = rt.{stmt.op}({args_str}); rc != 0) return rc;")
    elif isinstance(stmt, EmitKbase):
        chain = ", ".join(f"KbaseOpId::k{op}" for op in stmt.ioctl_chain)
        lines.append(
            f"{pad}if (int rc = rt.emitKbaseChain({{{chain}}}, req, &{stmt.binding}); rc != 0) return rc;"
        )
    elif isinstance(stmt, NormalizeStream):
        lines.append(f"{pad}CsNormPolicy norm_policy{{}};")
        lines.append(
            f"{pad}norm_policy.upgrade_sync_scope_to_system = {emit_expr_cpp(stmt.upgrade_sync_scope_to_system)};"
        )
        lines.append(
            f"{pad}norm_policy.drain_deferred_sync_slot = {emit_expr_cpp(stmt.drain_deferred_sync_slot)};"
        )
        lines.append(
            f"{pad}norm_policy.rewrite_tiler_heap_ops = {emit_expr_cpp(stmt.rewrite_tiler_heap_ops)};"
        )
        lines.append(
            f"{pad}norm_policy.clear_finish_fragment_inc = {emit_expr_cpp(stmt.clear_finish_fragment_inc)};"
        )
        lines.append(
            f"{pad}norm_policy.fix_flush_cache2_move32 = {emit_expr_cpp(stmt.fix_flush_cache2_move32)};"
        )
        lines.append(
            f"{pad}norm_policy.elide_finish_cs_syncobj_load = {emit_expr_cpp(stmt.elide_finish_cs_syncobj_load)};"
        )
        lines.append(f"{pad}if (int rc = rt.submit_normalize_streams(req, norm_policy); rc != 0) return rc;")
    elif isinstance(stmt, ReturnOk):
        lines.append(f"{pad}return 0;")
    else:
        raise TypeError(f"Unsupported Stmt node: {stmt!r}")
    return lines


def collect_bindings(stmt: Stmt) -> List[str]:
    seen: List[str] = []
    def walk(s: Stmt) -> None:
        if isinstance(s, Seq):
            for st in s.steps: walk(st)
        elif isinstance(s, If):
            walk(s.then_branch); walk(s.else_branch)
        elif isinstance(s, EmitKbase):
            if s.binding not in seen: seen.append(s.binding)
    walk(stmt)
    return seen

def generate_cpp(out_dir: Path) -> None:
    out_dir.mkdir(parents=True, exist_ok=True)
    rules = build_panthor_to_kbase_spec()

    # Verify 100% coverage of all 17 Panthor IOCTLs
    missing = set(PANTHOR_IOCTLS.keys()) - set(rules.keys())
    if missing:
        raise RuntimeError(f"DSL missing Panthor IOCTL rules: {sorted(missing)}")

    hpp_lines = [
        "// Auto-generated from spec/semantics_dsl.py by spec/codegen_cpp.py.",
        "// Do not edit manually.",
        "#pragma once",
        "",
        "#include <cstdint>",
        "#include <initializer_list>",
        "#include \"panthor2kbase/kbase_version_profile.h\"",
        "",
        "namespace panthor2kbase::gen {",
        "",
        "enum class KbaseOpId : uint32_t {",
        "  kMEM_ALLOC,",
        "  kMEM_ALLOC_EX,",
        "  kMEM_SYNC,",
        "  kCS_TILER_HEAP_INIT,",
        "  kCS_TILER_HEAP_INIT_1_13,",
        "  kCS_TILER_HEAP_TERM,",
        "  kCS_QUEUE_GROUP_CREATE_1_6,",
        "  kCS_QUEUE_GROUP_CREATE_1_18,",
        "  kCS_QUEUE_GROUP_CREATE_64,",
        "  kCS_QUEUE_GROUP_CREATE_112,",
        "};",
        "",
        "struct KbaseCallResult {",
        "  uint64_t handle_or_va = 0;",
        "  uint64_t aux_va = 0;",
        "  uint64_t out_flags = 0;",
        "  uint32_t selected_layout_bytes = 0;",
        "  uint8_t group_handle = 0;",
        "};",
        "",
        "struct CsNormPolicy {",
        "  bool upgrade_sync_scope_to_system = false;",
        "  bool drain_deferred_sync_slot = true;",
        "  bool rewrite_tiler_heap_ops = true;",
        "  bool clear_finish_fragment_inc = true;",
        "  bool fix_flush_cache2_move32 = true;",
        "  bool elide_finish_cs_syncobj_load = false;",
        "};",
        "",
        "/** Abstract runtime interface driven by the DSL-extracted operational translator. */",
        "class TranslatorRuntime {",
        " public:",
        "  virtual ~TranslatorRuntime() = default;",
        "  virtual int emitKbaseChain(std::initializer_list<KbaseOpId> chain, void *req, KbaseCallResult *out) = 0;",
        "  virtual int dispatch_dev_query(void *req) = 0;",
        "  virtual int vm_create_logical(void *req) = 0;",
        "  virtual int vm_destroy_logical(void *req) = 0;",
        "  virtual int vm_get_state(void *req) = 0;",
        "  virtual int bo_register_deferred(void *req) = 0;",
        "  virtual int bo_ensure_committed(void *req) = 0;",
        "  virtual int bo_assign_mmap_cookie(void *req) = 0;",
        "  virtual int vm_bind_fixed_va(void *req) = 0;",
        "  virtual int vm_bind_same_va_or_alias(void *req) = 0;",
        "  virtual int tiler_heap_register(void *req, const KbaseCallResult &init) = 0;",
        "  virtual int tiler_heap_unregister(void *req) = 0;",
        "  virtual int group_bind_subqueues_shared_csg(void *req, const KbaseCallResult &csg) = 0;",
        "  virtual int group_bind_subqueues_split_csg(void *req, const KbaseCallResult &csg) = 0;",
        "  virtual int group_teardown_queues_and_csgs(void *req) = 0;",
        "  virtual int group_get_state(void *req) = 0;",
        "  virtual int submit_prescan_waits(void *req) = 0;",
        "  virtual int submit_normalize_streams(void *req, const CsNormPolicy &policy) = 0;",
        "  virtual int submit_stage_ring_and_kick(void *req) = 0;",
        "  virtual int submit_propagate_signals(void *req) = 0;",
        "  virtual int bo_set_label(void *req) = 0;",
        "  virtual int set_user_mmio_offset(void *req) = 0;",
        "  virtual int bo_query_info(void *req) = 0;",
        "};",
        "",
        "/** Syntax-directed dispatcher extracted from spec/semantics_dsl.py. */",
        "int translatePanthorIoctl(uint32_t panthor_nr, void *req, const TargetConfig &cfg, TranslatorRuntime &rt);",
        "",
        "/** Returns a built-in Kbase TargetConfig by profile name, or nullptr if unknown. */",
        "const TargetConfig *lookupBuiltinProfile(const char *name);",
        "",
        "}  // namespace panthor2kbase::gen",
        "",
    ]

    cpp_lines = [
        "// Auto-generated from spec/semantics_dsl.py by spec/codegen_cpp.py.",
        "// Do not edit manually.",
        "#include \"panthor2kbase_spec_gen.hpp\"",
        "",
        "#include <cerrno>",
        "#include <cstring>",
        "",
        "namespace panthor2kbase::gen {",
        "",
        "namespace {",
    ]

    # Emit built-in TargetConfig table from PROFILES
    for pname, prof in PROFILES.items():
        cpp_lines.extend([
            f"const TargetConfig kProfile_{pname} = {{",
            f"  \"{prof.name}\",",
            f"  {{{prof.version.major}U, {prof.version.minor}U}},",
            f"  {{",
            f"    {'true' if prof.quirks.broken_shared_csg else 'false'},",
            f"    {'true' if prof.quirks.non_coherent_l2 else 'false'},",
            f"    {'true' if prof.quirks.strict_oom_vt_end_check else 'false'},",
            f"    {'true' if prof.quirks.forbids_dmabuf_coherent_sys_change else 'false'},",
            f"    {'true' if prof.quirks.same_va_munmap_destroys_gpu_va else 'false'},",
            f"    {'true' if prof.quirks.requires_deferred_sync_drain else 'false'},",
            f"  }},",
            f"  {{VaStrategy::{'kFixedVa' if prof.supports_fixed_va else 'kShadowVaRewrite'}, CsgTopologyPolicy::kAutoByQuirk, SyncobjBackingPolicy::kEventBoSeqno, true, true, false, true}},",
            f"  {prof.user_io_csi_stride}U,",
            f"}};",
        ])

    cpp_lines.append("}  // namespace")
    cpp_lines.append("")
    cpp_lines.append("const TargetConfig *lookupBuiltinProfile(const char *name) {")
    cpp_lines.append("  if (!name) return nullptr;")
    for pname in PROFILES:
        cpp_lines.append(f"  if (std::strcmp(name, \"{pname}\") == 0) return &kProfile_{pname};")
    cpp_lines.append("  return nullptr;")
    cpp_lines.append("}")
    cpp_lines.append("")

    # Emit per-IOCTL translated functions
    for op_name, rule in rules.items():
        cpp_lines.append(f"static int translate_{op_name}(void *req, const TargetConfig &cfg, TranslatorRuntime &rt) {{")
        cpp_lines.append("  (void)cfg;")
        for b in collect_bindings(rule.body):
            cpp_lines.append(f"  KbaseCallResult {b}{{}};")
        cpp_lines.extend(emit_stmt_cpp(rule.body, indent=2))
        cpp_lines.append("}")
        cpp_lines.append("")

    # Emit master switch
    cpp_lines.append(
        "int translatePanthorIoctl(uint32_t panthor_nr, void *req, const TargetConfig &cfg, TranslatorRuntime &rt) {"
    )
    cpp_lines.append("  switch (panthor_nr) {")
    for op_name, spec in PANTHOR_IOCTLS.items():
        cpp_lines.append(f"    case 0x{spec.nr:02x}U:  // {spec.name}")
        cpp_lines.append(f"      return translate_{op_name}(req, cfg, rt);")
    cpp_lines.append("    default:")
    cpp_lines.append("      return -EINVAL;")
    cpp_lines.append("  }")
    cpp_lines.append("}")
    cpp_lines.append("")
    cpp_lines.append("}  // namespace panthor2kbase::gen")
    cpp_lines.append("")

    (out_dir / "panthor2kbase_spec_gen.hpp").write_text("\n".join(hpp_lines), encoding="utf-8")
    (out_dir / "panthor2kbase_spec_gen.cpp").write_text("\n".join(cpp_lines), encoding="utf-8")


def main() -> None:
    parser = argparse.ArgumentParser(description="Compile Panthor->Kbase DSL to C++20.")
    parser.add_argument("--out-dir", type=Path, required=True)
    args = parser.parse_args()
    generate_cpp(args.out_dir)


if __name__ == "__main__":
    main()
