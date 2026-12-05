#pragma once

#include <cstddef>
#include <cstdint>
#include "panthor2kbase/kbase_version_profile.h"

namespace panthor2kbase {

struct CsNormStats {
  uint32_t total_insns = 0;
  uint32_t sync_scope_upgrades = 0;
  uint32_t deferred_sync_waits = 0;
  uint32_t heap_op_rewrites = 0;
  uint32_t finish_frag_clears = 0;
  uint32_t move32_to_move48_fixes = 0;
  uint32_t finish_cs_load_elisions = 0;
  uint64_t extracted_subq_ctx_va = 0;
  uint8_t extracted_subq_ctx_reg = 0;
};

struct CsNormOptions {
  bool upgrade_sync_scope_to_system = false;
  bool drain_deferred_sync_slot = true;
  bool rewrite_tiler_heap_ops = true;
  bool clear_finish_fragment_inc = true;
  bool fix_flush_cache2_move32 = true;
  bool elide_finish_cs_syncobj_load = false;
};

/**
 * Normalizes a 64-bit Valhall CSF command stream buffer in-place according to
 * the version/quirk-derived normalization options.
 */
void normalizeCsStream(uint64_t *stream, size_t size_bytes, bool is_initial_submit,
                       const CsNormOptions &opts, CsNormStats *out_stats);

/**
 * Stages a self-contained Kbase CSF ring-buffer slot that invokes `stream_va`
 * via CALL, waits on `all_sb_mask`, and atomically increments `seqno_gpu_va`.
 * Returns the exact number of bytes written (always a multiple of 8).
 */
size_t emitKbaseRingSlot(uint64_t *slot_out, size_t max_qwords, uint64_t subq_ctx_va,
                         uint64_t tiler_heap_ctx_va, uint64_t stream_va, uint32_t stream_size,
                         uint64_t seqno_gpu_va, uint16_t all_sb_mask, bool use_system_sync_scope);

}  // namespace panthor2kbase
