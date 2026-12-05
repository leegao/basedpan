#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Observable hardware dispatch kinds at the Output Layer O. */
typedef enum OutputDispatchKind {
  OUTPUT_DISPATCH_COMPUTE = 0x04,
  OUTPUT_DISPATCH_TILER = 0x05,
  OUTPUT_DISPATCH_IDVS = 0x06,
  OUTPUT_DISPATCH_FRAGMENT = 0x07,
  OUTPUT_DISPATCH_FULLSCREEN = 0x08,
  OUTPUT_DISPATCH_COMPUTE_INDIRECT = 0x29,
} OutputDispatchKind;

/** Single shader stage extracted from SPD_0..SPD_3 or FBD (for multi-stage IDVS). */
typedef struct OutputShaderStage {
  uint32_t reg_index;
  uint64_t spd_va;
  uint64_t shader_va;
  uint32_t shader_size_bytes;
  char shader_isa_sha256[65];
} OutputShaderStage;

/** Canonical shader dispatch record emitted by both panthor_emu and kbase_emu. */
typedef struct OutputShaderDispatchRecord {
  uint64_t seq_id;
  uint32_t group_id;
  uint32_t queue_index;
  uint8_t opcode;
  uint64_t raw_insn;
  uint32_t wg_x;
  uint32_t wg_y;
  uint32_t wg_z;
  uint32_t task_axis_or_cfg;
  uint64_t srdt_va;
  uint64_t spd_va;
  uint64_t fbd_va;
  uint64_t shader_va;
  uint32_t shader_size_bytes;
  char shader_isa_sha256[65];
  uint32_t stage_count;
  OutputShaderStage stages[4];
} OutputShaderDispatchRecord;

/** Observable VA-to-allocation binding recorded for VA alpha-renaming verification. */
typedef struct OutputVaBindingRecord {
  uint64_t logical_bo_id;
  uint64_t gpu_va;
  uint64_t size_bytes;
  uint32_t flags;
} OutputVaBindingRecord;

/** Opaque JSONL trace recorder shared by panthor_emu and kbase_emu adapters. */
typedef struct OutputTraceRecorder OutputTraceRecorder;

OutputTraceRecorder *output_trace_create(const char *path_name, const char *backend_label);
void output_trace_destroy(OutputTraceRecorder *rec);
void output_trace_record_va_binding(OutputTraceRecorder *rec, const OutputVaBindingRecord *b);
void output_trace_record_dispatch(OutputTraceRecorder *rec, const OutputShaderDispatchRecord *d);
void output_trace_record_sync(OutputTraceRecorder *rec, uint32_t group_id, uint32_t queue_index,
                              uint64_t addr_va, uint64_t value, uint8_t scope, const char *kind);
void output_trace_record_kcpu(OutputTraceRecorder *rec, uint8_t kcpu_id, uint32_t cmd_type);
int output_trace_flush_jsonl(const OutputTraceRecorder *rec, const char *file_path);

/** Computes lowercase hex SHA-256 of raw Valhall ISA object code bytes. */
void output_trace_sha256_hex(const uint8_t *data, size_t len, char out_hex[65]);

#ifdef __cplusplus
}
#endif
