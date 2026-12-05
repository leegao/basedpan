"""Pythonic Denotational Semantics DSL for Panthor UAPI -> Versioned Kbase UAPI.

Every Panthor UAPI operation is modeled as a pure AST built from `Constructor(...)`
nodes. The AST is parameterized over:
  - Target Kbase profile (version v, quirk vector kappa)
  - Degrees of freedom delta (VA strategy, CSG topology, syncobj backing, etc.)

`spec/codegen_cpp.py` compiles these AST rules directly into C++20 dispatchers.
"""

from __future__ import annotations

from dataclasses import dataclass
from typing import Dict, List, Tuple, Union


class Expr:
    """Base class for pure semantic expressions."""


@dataclass(frozen=True)
class ProfilePred(Expr):
    """Predicate evaluated at runtime against the negotiated Kbase profile (v, kappa, delta)."""

    name: str


@dataclass(frozen=True)
class Not(Expr):
    inner: Expr


@dataclass(frozen=True)
class And(Expr):
    lhs: Expr
    rhs: Expr


class Stmt:
    """Base class for operational statements in the denotational semantics."""


@dataclass(frozen=True)
class Seq(Stmt):
    steps: Tuple[Stmt, ...]


@dataclass(frozen=True)
class If(Stmt):
    cond: Expr
    then_branch: Stmt
    else_branch: Stmt


@dataclass(frozen=True)
class CallRuntime(Stmt):
    """Invoke a well-typed primitive runtime step on AdapterState."""

    op: str
    args: Tuple[str, ...] = ()


@dataclass(frozen=True)
class EmitKbase(Stmt):
    """Emit a versioned Kbase UAPI IOCTL (or sequence) with explicit fallback chain."""

    ioctl_chain: Tuple[str, ...]
    binding: str


@dataclass(frozen=True)
class NormalizeStream(Stmt):
    """Apply CSF bytecode normalization passes required by (v, kappa, delta)."""

    upgrade_sync_scope_to_system: Expr
    drain_deferred_sync_slot: Expr
    rewrite_tiler_heap_ops: Expr
    clear_finish_fragment_inc: Expr
    fix_flush_cache2_move32: Expr
    elide_finish_cs_syncobj_load: Expr


@dataclass(frozen=True)
class ReturnOk(Stmt):
    note: str = ""


@dataclass(frozen=True)
class TranslationRule:
    """Denotation [[ panthor_op ]]_{v, kappa, delta}."""

    panthor_op: str
    doc: str
    body: Stmt
    invariants: Tuple[str, ...] = ()


def build_panthor_to_kbase_spec() -> Dict[str, TranslationRule]:
    """Construct the complete syntax-directed denotational semantics table."""

    rules: List[TranslationRule] = [
        TranslationRule(
            panthor_op="DEV_QUERY",
            doc="Synthesize Panthor GPU/CSIF/MMU/Timestamp/Priority queries from Kbase GET_GPUPROPS + CS_GET_GLB_IFACE.",
            body=Seq(
                (
                    CallRuntime("dispatch_dev_query", ("req",)),
                    ReturnOk("DEV_QUERY translated"),
                )
            ),
            invariants=(
                "mmu_info.va_bits <= min(hw_va_bits, host_canonical_va_bits)",
                "csif_info.cs_reg_count reflects hardware GLB_INSTR_FEATURES",
            ),
        ),
        TranslationRule(
            panthor_op="VM_CREATE",
            doc="Allocate logical Panthor VM identifier and record user_va_range clamped to host/kbase VA window.",
            body=Seq(
                (
                    CallRuntime("vm_create_logical", ("req",)),
                    ReturnOk("VM_CREATE translated"),
                )
            ),
            invariants=("All VMs share the single kbase_context address space with disjoint VA tracking",),
        ),
        TranslationRule(
            panthor_op="VM_DESTROY",
            doc="Release logical VM metadata and unmap any lingering VA bindings belonging to vm_id.",
            body=Seq(
                (
                    CallRuntime("vm_destroy_logical", ("req",)),
                    ReturnOk("VM_DESTROY translated"),
                )
            ),
        ),
        TranslationRule(
            panthor_op="VM_GET_STATE",
            doc="Report VM_STATE_USABLE unless an unrecoverable MMU fault was observed on the kbase context.",
            body=Seq(
                (
                    CallRuntime("vm_get_state", ("req",)),
                    ReturnOk("VM_GET_STATE translated"),
                )
            ),
        ),
        TranslationRule(
            panthor_op="BO_CREATE",
            doc=(
                "Allocate a Kbase memory region. On v >= 1.9 with VA_STRATEGY=FIXED_VA, defer GPU VA "
                "placement until VM_BIND or use BASE_MEM_FIXED; with SAME_VA_MAP_FIXED, allocate with "
                "BASE_MEM_SAME_VA and materialize at VM_BIND via MAP_FIXED_NOREPLACE."
            ),
            body=Seq(
                (
                    If(
                        ProfilePred("supports_mem_alloc_ex"),
                        EmitKbase(("MEM_ALLOC_EX", "MEM_ALLOC"), "bo_alloc"),
                        EmitKbase(("MEM_ALLOC",), "bo_alloc"),
                    ),
                    CallRuntime("bo_register_handle", ("req", "bo_alloc")),
                    ReturnOk("BO_CREATE translated"),
                )
            ),
            invariants=(
                "General BOs NEVER set BASE_MEM_CSF_EVENT (prevents 0x88 shareability fault and MEM_ALIAS ENOMEM)",
                "CPU mmap for SAME_VA BOs is pinned until VM_BIND(UNMAP) + GEM_CLOSE",
            ),
        ),
        TranslationRule(
            panthor_op="BO_MMAP_OFFSET",
            doc="Commit any GROW_ON_GPF backing pages via KBASE_IOCTL_MEM_COMMIT and return synthetic DRM mmap cookie.",
            body=Seq(
                (
                    If(
                        ProfilePred("enable_grow_on_gpf"),
                        CallRuntime("bo_ensure_committed", ("req",)),
                        CallRuntime("noop", ()),
                    ),
                    CallRuntime("bo_assign_mmap_cookie", ("req",)),
                    ReturnOk("BO_MMAP_OFFSET translated"),
                )
            ),
        ),
        TranslationRule(
            panthor_op="VM_BIND",
            doc=(
                "Bind/unbind Panthor BO ranges at explicit GPU VAs without mesa_overlay. "
                "Supports 2-op contiguous circular ringbuffer aliasing via KBASE_IOCTL_MEM_ALIAS, "
                "single-BO exact VA binding via FIXED_VA or SAME_VA+MAP_FIXED_NOREPLACE, and shadow VA table recording."
            ),
            body=Seq(
                (
                    If(
                        ProfilePred("use_fixed_va_strategy"),
                        CallRuntime("vm_bind_fixed_va", ("req",)),
                        CallRuntime("vm_bind_same_va_or_alias", ("req",)),
                    ),
                    ReturnOk("VM_BIND translated"),
                )
            ),
            invariants=(
                "Bijective VA alpha-renaming map alpha(va_P) = va_K is maintained for every live binding",
                "Contiguous 2x ringbuffer aliases never cross a 4 GiB boundary",
            ),
        ),
        TranslationRule(
            panthor_op="TILER_HEAP_CREATE",
            doc="Create a Kbase CSF tiler heap using 24-byte TILER_HEAP_INIT (v >= 1.14) with 16-byte 1.13 fallback.",
            body=Seq(
                (
                    If(
                        ProfilePred("supports_tiler_heap_buf_desc_va"),
                        EmitKbase(("CS_TILER_HEAP_INIT", "CS_TILER_HEAP_INIT_1_13"), "heap_init"),
                        EmitKbase(("CS_TILER_HEAP_INIT_1_13",), "heap_init"),
                    ),
                    CallRuntime("tiler_heap_register", ("req", "heap_init")),
                    ReturnOk("TILER_HEAP_CREATE translated"),
                )
            ),
        ),
        TranslationRule(
            panthor_op="TILER_HEAP_DESTROY",
            doc="Terminate the Kbase tiler heap via KBASE_IOCTL_CS_TILER_HEAP_TERM.",
            body=Seq(
                (
                    EmitKbase(("CS_TILER_HEAP_TERM",), "heap_term"),
                    CallRuntime("tiler_heap_unregister", ("req",)),
                    ReturnOk("TILER_HEAP_DESTROY translated"),
                )
            ),
        ),
        TranslationRule(
            panthor_op="GROUP_CREATE",
            doc=(
                "Create 1 shared CSG (when !broken_shared_csg) or N split CSGs (when broken_shared_csg), "
                "allocate SAME_VA ring buffers (+4 KiB guard), register queues, bind queues, mmap 3 USER_IO pages, "
                "and isolate per-subqueue seqno (event_bo) and diagnostic (diag_bo) cache lines."
            ),
            body=Seq(
                (
                    EmitKbase(
                        (
                            "CS_QUEUE_GROUP_CREATE_1_18",
                            "CS_QUEUE_GROUP_CREATE_64",
                            "CS_QUEUE_GROUP_CREATE_112",
                            "CS_QUEUE_GROUP_CREATE_1_6",
                        ),
                        "primary_csg",
                    ),
                    If(
                        ProfilePred("effective_single_csg"),
                        CallRuntime("group_bind_subqueues_shared_csg", ("req", "primary_csg")),
                        CallRuntime("group_bind_subqueues_split_csg", ("req", "primary_csg")),
                    ),
                    ReturnOk("GROUP_CREATE translated"),
                )
            ),
            invariants=(
                "USER_IO 3-page mmap completes strictly before first CS_QUEUE_KICK",
                "event_bo (BASE_MEM_CSF_EVENT) and diag_bo (BASE_MEM_COHERENT_LOCAL) occupy disjoint BOs",
            ),
        ),
        TranslationRule(
            panthor_op="GROUP_DESTROY",
            doc="Unmap USER_IO, terminate every bound CS queue, unmap ring buffers, and terminate all Kbase CSGs.",
            body=Seq(
                (
                    CallRuntime("group_teardown_queues_and_csgs", ("req",)),
                    ReturnOk("GROUP_DESTROY translated"),
                )
            ),
        ),
        TranslationRule(
            panthor_op="GROUP_GET_STATE",
            doc="Return latched CS_FATAL / TIMEDOUT state and fatal_queues mask for group_handle.",
            body=Seq(
                (
                    CallRuntime("group_get_state", ("req",)),
                    ReturnOk("GROUP_GET_STATE translated"),
                )
            ),
        ),
        TranslationRule(
            panthor_op="GROUP_SUBMIT",
            doc=(
                "Translate Panthor indirect CSF queue submits into Kbase ring-buffer slots: "
                "(1) transitive CALL/JUMP worklist normalization, "
                "(2) zero-overlay subq_ctx syncobj redirection when split-CSG, "
                "(3) wrap-safe ring slot staging + CS_INSERT update + CS_QUEUE_KICK, "
                "(4) full-batch dependency propagation to SIGNAL syncobjs."
            ),
            body=Seq(
                (
                    CallRuntime("submit_prescan_waits", ("req",)),
                    NormalizeStream(
                        upgrade_sync_scope_to_system=Not(ProfilePred("effective_single_csg")),
                        drain_deferred_sync_slot=ProfilePred("requires_deferred_sync_drain"),
                        rewrite_tiler_heap_ops=ProfilePred("strict_oom_vt_end_check"),
                        clear_finish_fragment_inc=ProfilePred("strict_oom_vt_end_check"),
                        fix_flush_cache2_move32=ProfilePred("always_true"),
                        elide_finish_cs_syncobj_load=ProfilePred("non_coherent_l2"),
                    ),
                    CallRuntime("submit_stage_ring_and_kick", ("req",)),
                    CallRuntime("submit_propagate_signals", ("req",)),
                    ReturnOk("GROUP_SUBMIT translated"),
                )
            ),
            invariants=(
                "Ring slot never straddles the 64 KiB ringbuf boundary (NOP-padded wrap)",
                "USER_IO CS_INSERT offset accounts for 1.35 CSI stride when v >= 1.35",
            ),
        ),
        TranslationRule(
            panthor_op="BO_SYNC",
            doc="Translate Panthor BO_SYNC flush/invalidate ops to KBASE_IOCTL_MEM_SYNC (+ CS_EVENT_SIGNAL if CSF_EVENT).",
            body=Seq(
                (
                    EmitKbase(("MEM_SYNC",), "bo_sync"),
                    ReturnOk("BO_SYNC translated"),
                )
            ),
        ),
        TranslationRule(
            panthor_op="BO_SET_LABEL",
            doc="Record human-readable BO label in adapter metadata (no-op on Kbase UAPI).",
            body=Seq(
                (
                    CallRuntime("bo_set_label", ("req",)),
                    ReturnOk("BO_SET_LABEL translated"),
                )
            ),
        ),
        TranslationRule(
            panthor_op="SET_USER_MMIO_OFFSET",
            doc="Record Panthor USER_MMIO mmap offset (FLUSH_ID / doorbell mapping window).",
            body=Seq(
                (
                    CallRuntime("set_user_mmio_offset", ("req",)),
                    ReturnOk("SET_USER_MMIO_OFFSET translated"),
                )
            ),
        ),
        TranslationRule(
            panthor_op="BO_QUERY_INFO",
            doc="Return Panthor BO extra_flags metadata.",
            body=Seq(
                (
                    CallRuntime("bo_query_info", ("req",)),
                    ReturnOk("BO_QUERY_INFO translated"),
                )
            ),
        ),
    ]
    return {r.panthor_op: r for r in rules}
