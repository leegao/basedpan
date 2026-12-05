/*
 * Mali CSF MCU Firmware (mali_csffw.bin) Reverse-Engineered Header, ARMv7-M Thumb-2
 * Static Lifter & Formal Operational Semantics Model (ported from panthor2kbase).
 *
 * Extended with:
 *   - `MaliCsfTranslateVaFn`: safe GPU VA -> host pointer translation callback
 *     supporting both 1:1 MEM_ALLOC_EX mappings and non-identity MEM_ALLOC+mmap
 *     mappings without raw pointer casts.
 *   - `MaliCsfGpuRunHookFn`: pluggable GPU endpoint dispatch hook for
 *     RUN_COMPUTE (0x04), RUN_TILING (0x05), RUN_IDVS (0x06), RUN_FRAGMENT (0x07),
 *     RUN_FULLSCREEN (0x08), and RUN_COMPUTE_INDIRECT (0x2C), defaulting to
 *     `default_valhall_gpu_run_stub`.
 */

#ifndef LIFTED_CSFFW_H
#define LIFTED_CSFFW_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CSFFW_BIN_MAGIC              0xC3F13A6EU
#define CSFFW_HEADER_SIZE_EXPECTED   968U
#define CSFFW_OPCODE_TABLE_VA        0x004100BCU
#define CSFFW_OPCODE_TABLE_FILE_OFF  0x0000125CU
#define CSFFW_OPCODE_TABLE_ENTRIES   129U
#define CSFFW_FUNC_LIST_VA_START     0x00410DE4U
#define CSFFW_FUNC_LIST_VA_END       0x0041131CU
#define CSFFW_FUNC_LIST_PAIRS        167U
#define CSFFW_SHARED_IFACE_VA        0x04000000U
#define CSFFW_SHARED_IFACE_FILE_OFF  0x00042000U
#define CSFFW_CSHWIF_MMIO_BASE       0x40034000U
#define CSFFW_CSHWIF_REGFILE_BASE    0x40038000U
#define CSFFW_MAX_REGS_DEFAULT       96U
#define CSFFW_MAX_SCOREBOARDS        16U
#define CSFFW_MAX_CSG_SLOTS          8U
#define CSFFW_STREAMS_PER_CSG        8U
#define CSFFW_MAX_CSI_SLOTS          64U
#define CSFFW_MAX_CALL_STACK_DEPTH   8U

enum csffw_opcode_ret {
    CSFFW_OP_RET_COMPLETED        = 0,
    CSFFW_OP_RET_BLOCKED_DEFERRED = 1,
    CSFFW_OP_RET_BLOCKED_RESOURCE = 2,
    CSFFW_OP_RET_BRANCHED         = 3,
    CSFFW_OP_RET_PROTM_PEND       = 4,
    CSFFW_OP_RET_FAULT            = 5
};

enum csffw_csi_state {
    CSFFW_CSI_STOPPED               = 0x0,
    CSFFW_CSI_STOPPING              = 0x1,
    CSFFW_CSI_SUSPENDING            = 0x2,
    CSFFW_CSI_TERMINATING           = 0x3,
    CSFFW_CSI_BLOCKED_PROGRESS      = 0x4,
    CSFFW_CSI_BLOCKED_DEFERRED      = 0x5,
    CSFFW_CSI_BLOCKED_RESOURCE      = 0x6,
    CSFFW_CSI_BLOCKED_PROTM_PEND    = 0x7,
    CSFFW_CSI_BLOCKED_SHARED_SB_DEC = 0x8,
    CSFFW_CSI_FAULT                 = 0x9,
    CSFFW_CSI_SUSPENDING_FAULT      = 0xA,
    CSFFW_CSI_RUNNABLE              = 0xB,
    CSFFW_CSI_BLOCKED_SYNC_WAIT     = 0xC,
    CSFFW_CSI_EMPTY                 = 0xD
};

enum csffw_csg_state {
    CSFFW_TL_CSG_DISABLING        = 0,
    CSFFW_TL_CSG_ENABLING         = 1,
    CSFFW_TL_CSG_SUSPENDING       = 2,
    CSFFW_TL_CSG_TERMINATING      = 3,
    CSFFW_TL_CSG_PROTM_SUSPENDING = 4,
    CSFFW_TL_CSG_ENABLED          = 5,
    CSFFW_TL_CSG_DISABLED         = 6
};

enum csffw_cshwif_state {
    CSFFW_TL_CSHWIF_DISABLED  = 0,
    CSFFW_TL_CSHWIF_ENABLED   = 1,
    CSFFW_TL_CSHWIF_HALTED    = 2,
    CSFFW_TL_CSHWIF_DISABLING = 3,
    CSFFW_TL_CSHWIF_PAUSING   = 4,
    CSFFW_TL_CSHWIF_PAUSED    = 5
};

enum csffw_iter_state {
    CSFFW_ITER_DISABLED  = 0,
    CSFFW_ITER_ENABLED   = 1,
    CSFFW_ITER_ENABLING  = 2,
    CSFFW_ITER_PAUSING   = 3,
    CSFFW_ITER_HALTING   = 4,
    CSFFW_ITER_HALTED    = 5,
    CSFFW_ITER_DISABLING = 6
};

enum csffw_iter_type {
    CSFFW_TL_ITER_TYPE_TILER    = 0,
    CSFFW_TL_ITER_TYPE_COMPUTE  = 1,
    CSFFW_TL_ITER_TYPE_FRAGMENT = 2,
    CSFFW_TL_ITER_TYPE_NEURAL   = 3
};

struct csffw_emu_state;

/**
 * Translates a GPU virtual address range `[gpu_va, gpu_va + len)` into a
 * validated host memory pointer, or returns NULL if unmapped / out of bounds.
 */
typedef void *(*MaliCsfTranslateVaFn)(uint64_t gpu_va, size_t len, void *user_data);

/** Decoded metadata passed to `MaliCsfGpuRunHookFn` on every GPU endpoint dispatch. */
typedef struct MaliCsfGpuRunInfo {
    uint8_t opcode;
    uint64_t insn;
    uint32_t wg_x;
    uint32_t wg_y;
    uint32_t wg_z;
    uint32_t r33_task_axis_or_cfg;
    uint64_t srdt_va;
    uint64_t spd_va;
    uint64_t fbd_va;
} MaliCsfGpuRunInfo;

/**
 * Pluggable GPU endpoint dispatch hook invoked for RUN_COMPUTE (0x04),
 * RUN_TILING (0x05), RUN_IDVS (0x06), RUN_FRAGMENT (0x07),
 * RUN_FULLSCREEN (0x08), and RUN_COMPUTE_INDIRECT (0x2C).
 */
typedef void (*MaliCsfGpuRunHookFn)(struct csffw_emu_state *st,
                                    const MaliCsfGpuRunInfo *info,
                                    void *user_data);

/** Per-ring execution telemetry counters populated by `csffw_emu_execute_ring`. */
typedef struct MaliCsfExecStats {
    uint64_t nonzero_words;
    uint64_t move48_ops;
    uint64_t call_ops;
    uint64_t run_compute_ops;
    uint64_t run_tiler_idvs_ops;
    uint64_t run_fragment_ops;
    uint64_t run_fullscreen_ops;
    uint64_t run_compute_indirect_ops;
    uint64_t flush_cache_ops;
    uint64_t sync_ops;
    uint64_t fault_ops;
} MaliCsfExecStats;

struct csffw_iface_section {
    uint32_t flags;
    uint32_t va_start;
    uint32_t va_end;
    uint32_t data_start;
    uint32_t data_end;
};

struct csffw_parsed_image {
    bool valid;
    uint32_t magic;
    uint8_t ver_major;
    uint8_t ver_minor;
    uint32_t hdr_size;
    uint32_t file_size;
    uint32_t num_entries;
    uint32_t num_iface_sections;
    struct csffw_iface_section iface_sections[8];
    uint32_t initial_sp;
    uint32_t reset_handler_va;
    uint32_t systick_handler_va;
    uint32_t irq0_handler_va;
    uint32_t glb_group_num;
    uint32_t glb_group_stride;
    uint32_t glb_instr_features;
    uint32_t csg_stream_num;
    uint32_t csg_stream_stride;
    uint32_t func_list_count;
    uint32_t unique_tl_emitters;
    uint32_t non_null_opcode_handlers;
    uint32_t opcode_table[CSFFW_OPCODE_TABLE_ENTRIES];
};

struct csffw_emu_state {
    uint8_t max_regs;
    uint8_t max_scoreboards;
    uint8_t protm_active;
    uint8_t csi_slot_idx;
    uint8_t csg_slot_idx;
    uint8_t csi_iter_active;
    uint8_t csi_call_depth;
    uint8_t csi_tiler_state;
    uint8_t csi_req_res_mask;
    uint8_t csi_granted_res_mask;
    uint8_t csi_deferred_opcode;
    uint32_t csi_deferred_arg0;
    uint32_t csi_deferred_cmd_lo;
    uint32_t csi_deferred_cmd_hi;
    enum csffw_csi_state csi_state;
    enum csffw_csg_state csg_state;
    enum csffw_cshwif_state cshwif_state;
    enum csffw_iter_state iter_states[4];
    uint32_t cshwif_regs[CSFFW_MAX_REGS_DEFAULT];
    uint64_t cshwif_iter_state64;
    uint64_t cshwif_pc;
    uint64_t cshwif_end_pc;
    uint64_t call_stack_pc[CSFFW_MAX_CALL_STACK_DEPTH];
    uint64_t call_stack_end[CSFFW_MAX_CALL_STACK_DEPTH];
    uint64_t csg_heap_va[8];
    uint8_t  csg_heap_valid[8];
    uint32_t fault_code;
    uint64_t fault_pc;

    /* Callback interfaces & execution telemetry */
    MaliCsfTranslateVaFn translate_va_fn;
    void *translate_va_user;
    MaliCsfGpuRunHookFn gpu_run_hook_fn;
    void *gpu_run_hook_user;
    MaliCsfExecStats stats;
    bool trace_enabled;
};

bool csffw_parse_binary_file(const char *path, struct csffw_parsed_image *out_img);

/** Returns the cached process-wide parsed mali_csffw.bin image (loaded once via pthread_once). */
const struct csffw_parsed_image *csffw_get_loaded_image(void);

/** Initializes a clean Cortex-M7 + CSHWIF state with `default_valhall_gpu_run_stub`. */
void csffw_emu_state_init(struct csffw_emu_state *st);

/** Installs a custom GPU VA -> host pointer translator callback. */
void csffw_emu_set_va_translator(struct csffw_emu_state *st,
                                 MaliCsfTranslateVaFn fn,
                                 void *user_data);

/** Installs a custom GPU endpoint run hook (NULL restores `default_valhall_gpu_run_stub`). */
void csffw_emu_set_gpu_run_hook(struct csffw_emu_state *st,
                                MaliCsfGpuRunHookFn fn,
                                void *user_data);

/** Default GPU run stub: records endpoint job counts and traces wg/r33/srdt/spd/fbd. */
void default_valhall_gpu_run_stub(struct csffw_emu_state *st,
                                  const MaliCsfGpuRunInfo *info,
                                  void *user_data);

/** Executes a single 64-bit CSF instruction using lifted mali_csffw.bin semantics. */
enum csffw_opcode_ret lifted_csffw_dispatch_opcode(
    struct csffw_emu_state *st,
    uint32_t cshwif_idx,
    uint32_t cmd_lo,
    uint32_t cmd_hi);

/**
 * Executes a CSF command ring `[ring_gpu_va, ring_gpu_va + ring_bytes)`,
 * following `CALL`/`JUMP` sub-streams through `translate_va_fn` and invoking
 * `gpu_run_hook_fn` on every GPU endpoint dispatch.
 */
void csffw_emu_execute_ring(struct csffw_emu_state *st,
                            uint64_t ring_gpu_va,
                            size_t ring_bytes,
                            size_t max_instructions);

/**
 * Resumes a ring previously paused in `CSFFW_CSI_BLOCKED_SYNC_WAIT`,
 * preserving its call stack and register file. If `new_top_end_pc` is non-zero
 * and advances the top-level ring end address, the top-level bound is extended.
 */
void csffw_emu_resume_ring(struct csffw_emu_state *st,
                           uint64_t new_top_end_pc,
                           size_t max_instructions);

#ifdef __cplusplus
}
#endif

#endif /* LIFTED_CSFFW_H */
