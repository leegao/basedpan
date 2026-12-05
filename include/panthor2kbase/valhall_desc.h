#pragma once

#include <stddef.h>
#include <stdint.h>

#include "panthor2kbase/output_trace.h"

struct csffw_emu_state;
struct MaliCsfGpuRunInfo;

#ifdef __cplusplus
extern "C" {
#endif

/** Callback to read `len` bytes from GPU virtual address `gpu_va` into `dst`. */
typedef bool (*ValhallReadMemFn)(uint64_t gpu_va, void *dst, size_t len, void *user_data);

/** Parsed shader binary metadata extracted from a Valhall SPD or DCD/FBD. */
typedef struct ValhallSpdResult {
  bool valid;
  bool is_real_v11_spd;
  uint64_t spd_va;
  uint64_t shader_va;
  uint32_t shader_size_bytes;
  uint32_t wg_x;
  uint32_t wg_y;
  uint32_t wg_z;
  char shader_isa_sha256[65];
} ValhallSpdResult;

/**
 * Walks a Valhall Shader Program Descriptor at `spd_va` (supporting both real
 * 32-byte v11 SPDs with Type==8 & Binary at +8 B + END flow-control scan, and
 * the 64-byte synthetic unit-test SPD fallback) and hashes the Valhall ISA bytes.
 */
bool valhall_extract_spd_shader(uint64_t spd_va, ValhallReadMemFn read_fn, void *user_data,
                                ValhallSpdResult *out);

/**
 * Populates a canonical `OutputShaderDispatchRecord` from a CSF GPU run event.
 * Shared symmetrically by `libpanthor_emu.so` (Path 1) and `PanthorToKbaseAdapter`
 * / `libpanthor_preload.so` (Path 2) so both paths decode identical Valhall v11
 * registers (SPD_0..SPD_3, SRT_0..SRT_3, DCD, FBD) and ISA SHA-256 digests.
 */
void valhall_populate_dispatch_record(const struct csffw_emu_state *st,
                                      const struct MaliCsfGpuRunInfo *info,
                                      ValhallReadMemFn read_fn, void *user_data,
                                      uint64_t seq_id, uint32_t group_id, uint32_t queue_index,
                                      OutputShaderDispatchRecord *out);

#ifdef __cplusplus
}
#endif
