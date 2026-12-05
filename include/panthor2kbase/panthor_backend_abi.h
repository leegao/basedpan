#pragma once

#include <stddef.h>
#include <stdint.h>
#include "panthor2kbase/output_trace.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Userspace Panthor DRM Harness ABI (`libpanthor_emu.so`), designed to be
 * structurally and semantically compatible with `MaliKbaseBackendOps` and
 * `lifted_csffw.h` (`MaliCsfGpuRunHookFn` / `MaliCsfTranslateVaFn`).
 */
#define PANTHOR_EMU_ABI_VERSION 2U

typedef struct PanthorEmuStats {
  uint64_t open_calls;
  uint64_t close_calls;
  uint64_t dup_calls;
  uint64_t ioctl_calls;
  uint64_t mmap_calls;
  uint64_t munmap_calls;
  uint64_t vm_binds;
  uint64_t bo_creates;
  uint64_t prime_exports;
  uint64_t prime_imports;
  uint64_t group_creates;
  uint64_t group_submits;
  uint64_t tiler_heap_creates;
  uint64_t csf_insns_executed;
  uint64_t run_compute_dispatches;
  uint64_t run_idvs_dispatches;
  uint64_t run_fragment_dispatches;
  uint64_t run_tiler_dispatches;
  uint64_t sync_ops_executed;
  uint64_t sync_wait_resumes;
} PanthorEmuStats;

typedef void (*PanthorEmuGpuRunHookFn)(const OutputShaderDispatchRecord *rec, void *user_data);

typedef struct PanthorBackendOps {
  uint32_t abi_version;
  const char *backend_name;

  int (*open_drm)(const char *path, int flags, unsigned int mode);
  int (*close_drm)(int fd);
  int (*ioctl_drm)(int fd, unsigned long req, void *arg);
  void *(*mmap_drm)(void *addr, size_t len, int prot, int flags, int fd, int64_t off);
  int (*munmap_drm)(void *addr, size_t len);
  int (*poll_drm)(void *fds, unsigned long nfds, int timeout_ms);
  int (*is_panthor_fd)(int fd);

  void (*get_stats)(PanthorEmuStats *out_stats);
  void (*reset_stats)(void);
  void (*set_gpu_run_hook)(PanthorEmuGpuRunHookFn fn, void *user_data);
  void (*attach_trace_recorder)(OutputTraceRecorder *rec);

  int (*dup_drm)(int fd);
  int (*fstat_drm)(int fd, void *statbuf);
} PanthorBackendOps;

const PanthorBackendOps *panthor_emu_default_ops(void);
void panthor_emu_reset_all(void);

#ifdef __cplusplus
}
#endif
