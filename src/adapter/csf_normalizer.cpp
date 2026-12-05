#include "panthor2kbase/csf_normalizer.h"

#include <cstring>
#include <deque>
#include <set>
#include <utility>

namespace panthor2kbase {

namespace {

// Hardware Valhall v10/v11 CSF opcodes (Mesa src/panfrost/genxml/v11.xml).
constexpr uint64_t kOpNop = 0x00ULL;
constexpr uint64_t kOpMove48 = 0x01ULL;
constexpr uint64_t kOpMove32 = 0x02ULL;
constexpr uint64_t kOpWait = 0x03ULL;
constexpr uint64_t kOpFinishFragment = 0x0bULL;
constexpr uint64_t kOpLoadMultiple = 0x14ULL;
constexpr uint64_t kOpStoreMultiple = 0x15ULL;
constexpr uint64_t kOpBranch = 0x16ULL;
constexpr uint64_t kOpCall = 0x20ULL;
constexpr uint64_t kOpJump = 0x21ULL;
constexpr uint64_t kOpFlushCache2 = 0x24ULL;
constexpr uint64_t kOpSyncAdd32 = 0x25ULL;
constexpr uint64_t kOpSyncSet32 = 0x26ULL;
constexpr uint64_t kOpSyncWait32 = 0x27ULL;
constexpr uint64_t kOpHeapSet = 0x30ULL;
constexpr uint64_t kOpHeapOperation = 0x31ULL;
constexpr uint64_t kOpSyncAdd64 = 0x33ULL;
constexpr uint64_t kOpSyncSet64 = 0x34ULL;
constexpr uint64_t kOpSyncWait64 = 0x35ULL;

constexpr uint64_t kSyncScopeShift = 1ULL;
constexpr uint64_t kSyncScopeMask = 0x3ULL << kSyncScopeShift;
constexpr uint64_t kSyncScopeSystem = 0ULL;
constexpr uint64_t kSyncScopeCsg = 2ULL;
constexpr uint64_t kDeferredSyncWaitBit = (1ULL << 1) << 16;  // SB_ID(DEFERRED_SYNC) = slot 1
constexpr uint64_t kHeapOpModeShift = 32ULL;
constexpr uint64_t kHeapOpModeMask = 0x7ULL << kHeapOpModeShift;
constexpr uint64_t kHeapOpVtStart = 0ULL;
constexpr uint64_t kWaitMaskField = 0xffffULL << 16;

constexpr uint32_t kMaxCallDepth = 8U;
constexpr size_t kMaxVisitedChunks = 64U;

inline bool isSyncAddOrSet(uint64_t op) {
  return op == kOpSyncAdd32 || op == kOpSyncSet32 || op == kOpSyncAdd64 || op == kOpSyncSet64;
}

inline bool isSyncWait(uint64_t op) {
  return op == kOpSyncWait32 || op == kOpSyncWait64;
}

inline uint64_t encMove48(uint8_t dst, uint64_t imm48) {
  return (kOpMove48 << 56) | (static_cast<uint64_t>(dst) << 48) | (imm48 & 0xffffffffffffULL);
}

inline uint64_t encMove32(uint8_t dst, uint32_t imm32) {
  return (kOpMove32 << 56) | (static_cast<uint64_t>(dst) << 48) | static_cast<uint64_t>(imm32);
}

inline uint64_t encWait(uint16_t mask) {
  return (kOpWait << 56) | (static_cast<uint64_t>(mask) << 16);
}

inline uint64_t encCall(uint8_t addr_reg, uint8_t size_reg) {
  return (kOpCall << 56) | (static_cast<uint64_t>(addr_reg) << 40) |
         (static_cast<uint64_t>(size_reg) << 32);
}

inline uint64_t encHeapSet(uint8_t addr_reg) {
  return (kOpHeapSet << 56) | (static_cast<uint64_t>(addr_reg) << 40);
}

inline uint64_t encSyncAdd64(uint8_t addr_reg, uint8_t data_reg, uint64_t scope, bool error_prop) {
  return (kOpSyncAdd64 << 56) | (static_cast<uint64_t>(addr_reg) << 40) |
         (static_cast<uint64_t>(data_reg) << 32) | ((scope & 0x3ULL) << kSyncScopeShift) |
         (error_prop ? 1ULL : 0ULL);
}

}  // namespace

void normalizeCsStream(uint64_t *stream, size_t size_bytes, bool is_initial_submit,
                       const CsNormOptions &opts, CsNormStats *out_stats) {
  CsNormStats st{};
  if (!stream || size_bytes < sizeof(uint64_t)) {
    if (out_stats) *out_stats = st;
    return;
  }

  const uint32_t count = static_cast<uint32_t>(size_bytes / sizeof(uint64_t));
  st.total_insns = count;
  st.chunks_visited = 1U;

  for (uint32_t i = 0; i < count; ++i) {
    uint64_t insn = stream[i];
    const uint64_t op = (insn >> 56) & 0xffULL;

    if (op == kOpMove48) {
      const uint8_t dst = static_cast<uint8_t>((insn >> 48) & 0xffU);
      if (dst == 90U && st.extracted_subq_ctx_va == 0ULL) {
        st.extracted_subq_ctx_reg = dst;
        st.extracted_subq_ctx_va = insn & 0xffffffffffffULL;
      } else if (is_initial_submit && i == 0 && st.extracted_subq_ctx_va == 0ULL) {
        st.extracted_subq_ctx_reg = dst;
        st.extracted_subq_ctx_va = insn & 0xffffffffffffULL;
      }
    }

    // Pass 1: Elide finish_cs non-atomic LOAD_MULTIPLE on queue->syncobjs (+8/+24/+40)
    // to prevent 0x88 GPU_SHAREABILITY_FAULT on non-coherent L2 SoCs.
    if (opts.elide_finish_cs_syncobj_load && i + 6U < count && op == kOpLoadMultiple &&
        ((stream[i + 1U] >> 56) & 0xffULL) == kOpWait &&
        ((stream[i + 2U] >> 56) & 0xffULL) == kOpLoadMultiple &&
        ((stream[i + 3U] >> 56) & 0xffULL) == kOpWait &&
        ((stream[i + 4U] >> 56) & 0xffULL) == kOpBranch &&
        ((stream[i + 5U] >> 56) & 0xffULL) == kOpStoreMultiple &&
        ((stream[i + 6U] >> 56) & 0xffULL) == kOpWait) {
      const uint16_t lm2_mask = static_cast<uint16_t>((stream[i + 2U] >> 16) & 0xffffU);
      const int16_t lm2_off = static_cast<int16_t>(stream[i + 2U] & 0xffffU);
      const int16_t sm5_off = static_cast<int16_t>(stream[i + 5U] & 0xffffU);
      if (lm2_mask == 0x0001U && (lm2_off == 8 || lm2_off == 24 || lm2_off == 40) && sm5_off == 12) {
        for (uint32_t k = 0; k < 7U; ++k) stream[i + k] = kOpNop;
        st.finish_cs_load_elisions++;
        i += 6U;
        continue;
      }
    }

    // Pass 2: Upgrade SYNC_ADD/SET Scope at bits [2:1] from CSG (2) to SYSTEM (0)
    // when subqueues are split across multiple Kbase CSGs.
    if (isSyncAddOrSet(op) && opts.upgrade_sync_scope_to_system) {
      const uint64_t scope = (insn & kSyncScopeMask) >> kSyncScopeShift;
      if (scope == kSyncScopeCsg) {
        insn = (insn & ~kSyncScopeMask) | (kSyncScopeSystem << kSyncScopeShift);
        stream[i] = insn;
        st.sync_scope_upgrades++;
      }
      continue;
    }

    // Pass 3: Fix FLUSH_CACHE2 preceded by MOVE32 on an even register (prevents stale high 32-bit word).
    if (op == kOpFlushCache2 && opts.fix_flush_cache2_move32 && i > 0U) {
      const uint64_t prev = stream[i - 1U];
      const uint64_t prev_op = (prev >> 56) & 0xffULL;
      const uint8_t prev_dst = static_cast<uint8_t>((prev >> 48) & 0xffU);
      if (prev_op == kOpMove32 && (prev_dst & 1U) == 0U && (prev & 0xffffffffULL) == 0ULL) {
        stream[i - 1U] = encMove48(prev_dst, 0ULL);
        st.move32_to_move48_fixes++;
      }
      continue;
    }

    // Pass 4: Drain SB_ID(DEFERRED_SYNC) (slot 1) in preceding WAIT before SYNC_WAIT32/64.
    if (isSyncWait(op) && opts.drain_deferred_sync_slot) {
      const uint32_t min_j = (i >= 4U) ? (i - 4U) : 0U;
      for (uint32_t j = i; j > min_j; --j) {
        const uint64_t prev = stream[j - 1U];
        if (((prev >> 56) & 0xffULL) == kOpWait) {
          if ((prev & kDeferredSyncWaitBit) == 0ULL) {
            stream[j - 1U] = prev | kDeferredSyncWaitBit;
            st.deferred_sync_waits++;
          }
          break;
        }
      }
      continue;
    }

    // Pass 5: Rewrite non-VT_START HEAP_OPERATION (VT_END=1, FRAG_COMPLETED=3) to WAIT/NOP
    // so vt_end and frag_end stay 0 under kbase handle_oom_event.
    if (op == kOpHeapOperation && opts.rewrite_tiler_heap_ops) {
      const uint64_t mode = (insn & kHeapOpModeMask) >> kHeapOpModeShift;
      if (mode != kHeapOpVtStart) {
        const uint64_t wait_mask = insn & kWaitMaskField;
        stream[i] = wait_mask ? ((kOpWait << 56) | wait_mask) : kOpNop;
        st.heap_op_rewrites++;
      }
      continue;
    }

    // Pass 6: Clear bit 0 (Increment Fragment Completed) on FINISH_FRAGMENT so chunks recycle
    // without violating frag_end <= vt_end in kbase handle_oom_event.
    if (op == kOpFinishFragment && opts.clear_finish_fragment_inc) {
      if ((insn & 1ULL) != 0ULL) {
        stream[i] = insn & ~1ULL;
        st.finish_frag_clears++;
      }
      continue;
    }
  }

  if (out_stats) *out_stats = st;
}

void normalizeCsStreamWorklist(uint64_t root_va, size_t root_size, bool is_initial_submit,
                               const CsNormOptions &opts, CsResolveVaFn resolve_fn,
                               void *resolve_ud, CsChunkVisitorFn post_visitor, void *visitor_ud,
                               CsNormStats *out_stats) {
  CsNormStats total{};
  if (!resolve_fn || root_va == 0ULL || root_size < sizeof(uint64_t)) {
    if (out_stats) *out_stats = total;
    return;
  }

  struct WorkItem {
    uint64_t va;
    size_t size;
    uint32_t depth;
  };

  std::deque<WorkItem> queue;
  std::set<std::pair<uint64_t, size_t>> visited;
  queue.push_back(WorkItem{root_va, root_size, 0U});
  visited.insert({root_va, root_size});

  while (!queue.empty()) {
    WorkItem item = queue.front();
    queue.pop_front();

    auto *chunk_cpu = static_cast<uint64_t *>(resolve_fn(item.va, item.size, resolve_ud));
    if (!chunk_cpu) continue;

    /* Discover transitive CALL (0x20) / JUMP (0x21) targets BEFORE any VA alpha-renaming
     * in post_visitor, tracking constant MOVE48 / MOVE32 register values. */
    const size_t count = item.size / sizeof(uint64_t);
    uint32_t regs[96] = {0};
    bool reg_valid[96] = {false};
    for (size_t i = 0; i < count; ++i) {
      const uint64_t insn = chunk_cpu[i];
      const uint64_t op = (insn >> 56) & 0xffULL;
      if (op == kOpMove48) {
        const uint8_t dst = static_cast<uint8_t>((insn >> 48) & 0xffU);
        if (dst + 1U < 96U) {
          const uint64_t imm48 = insn & 0xffffffffffffULL;
          regs[dst] = static_cast<uint32_t>(imm48 & 0xffffffffULL);
          regs[dst + 1U] = static_cast<uint32_t>((imm48 >> 32) & 0xffffULL);
          reg_valid[dst] = true;
          reg_valid[dst + 1U] = true;
        }
      } else if (op == kOpMove32) {
        const uint8_t dst = static_cast<uint8_t>((insn >> 48) & 0xffU);
        if (dst < 96U) {
          regs[dst] = static_cast<uint32_t>(insn & 0xffffffffULL);
          reg_valid[dst] = true;
        }
      } else if ((op == kOpCall || op == kOpJump) && item.depth < kMaxCallDepth &&
                 visited.size() < kMaxVisitedChunks) {
        const uint8_t addr_r = static_cast<uint8_t>((insn >> 40) & 0xffU);
        const uint8_t size_r = static_cast<uint8_t>((insn >> 32) & 0xffU);
        if (addr_r + 1U < 96U && size_r < 96U && reg_valid[addr_r] && reg_valid[addr_r + 1U] &&
            reg_valid[size_r]) {
          const uint64_t target_va =
              static_cast<uint64_t>(regs[addr_r]) | (static_cast<uint64_t>(regs[addr_r + 1U]) << 32);
          const size_t target_sz = static_cast<size_t>(regs[size_r]);
          if (target_va != 0ULL && target_sz >= sizeof(uint64_t) && target_sz <= (4U << 20)) {
            if (visited.insert({target_va, target_sz}).second) {
              queue.push_back(WorkItem{target_va, target_sz, item.depth + 1U});
            }
          }
        }
      }
    }

    CsNormStats chunk_st{};
    normalizeCsStream(chunk_cpu, item.size, is_initial_submit && item.depth == 0U, opts, &chunk_st);
    total.total_insns += chunk_st.total_insns;
    total.chunks_visited += 1U;
    total.sync_scope_upgrades += chunk_st.sync_scope_upgrades;
    total.deferred_sync_waits += chunk_st.deferred_sync_waits;
    total.heap_op_rewrites += chunk_st.heap_op_rewrites;
    total.finish_frag_clears += chunk_st.finish_frag_clears;
    total.move32_to_move48_fixes += chunk_st.move32_to_move48_fixes;
    total.finish_cs_load_elisions += chunk_st.finish_cs_load_elisions;
    if (item.depth == 0U && chunk_st.extracted_subq_ctx_va != 0ULL) {
      total.extracted_subq_ctx_va = chunk_st.extracted_subq_ctx_va;
      total.extracted_subq_ctx_reg = chunk_st.extracted_subq_ctx_reg;
    }

    if (post_visitor) {
      post_visitor(item.va, chunk_cpu, item.size, item.depth, visitor_ud);
    }
  }

  if (out_stats) *out_stats = total;
}

size_t emitKbaseRingSlot(uint64_t *slot_out, size_t max_qwords, uint64_t subq_ctx_va,
                         uint64_t tiler_heap_ctx_va, uint64_t stream_va, uint32_t stream_size,
                         uint64_t seqno_gpu_va, uint16_t all_sb_mask, bool use_system_sync_scope) {
  if (!slot_out || max_qwords < 16U) return 0U;
  size_t idx = 0U;

  if (subq_ctx_va != 0ULL) {
    slot_out[idx++] = encMove48(90U, subq_ctx_va);
  }
  if (tiler_heap_ctx_va != 0ULL) {
    /* Use ring-slot scratch pair r76:r77 so we never clobber PanVK's r66:r67 scratch regs. */
    slot_out[idx++] = encMove48(76U, tiler_heap_ctx_va);
    slot_out[idx++] = encHeapSet(76U);
  }

  // Invoke the submitted indirect command stream via CALL [r68], r70.
  slot_out[idx++] = encMove48(68U, stream_va);
  slot_out[idx++] = encMove32(70U, stream_size);
  slot_out[idx++] = encCall(68U, 70U);

  // Drain all scoreboards before signaling completion seqno in event_bo.
  slot_out[idx++] = encWait(all_sb_mask);

  if (seqno_gpu_va != 0ULL) {
    slot_out[idx++] = encMove48(72U, seqno_gpu_va);
    slot_out[idx++] = encMove48(74U, 1ULL);
    slot_out[idx++] = encSyncAdd64(72U, 74U,
                                   use_system_sync_scope ? kSyncScopeSystem : kSyncScopeCsg,
                                   false);
  }

  // Pad to 16-qword (128-byte) aligned slot boundary for clean ring wrapping.
  while (idx < 16U) {
    slot_out[idx++] = kOpNop;
  }
  return idx * sizeof(uint64_t);
}

}  // namespace panthor2kbase
