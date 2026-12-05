#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Canonical C ABI connecting `mali_bionic_runtime`, `ddk_compiler`, and
 * `ddk_vulkan_icd` to an external `libmali_kbase_emu.{a,so}` backend (or
 * the in-repo test-only CSF stub).
 *
 * Build modes:
 *  - `MALI_VK_BACKEND_UAPI_PASSTHROUGH` (0): ICD emits standard POSIX/UAPI
 *    calls (`open`, `ioctl`, `mmap`, `munmap`, `poll`, `close`) expecting a
 *    client-specific runtime hook or `LD_PRELOAD` interposer.
 *  - `MALI_VK_BACKEND_KBASE_EMU_DIRECT` (1): ICD routes directly to the
 *    standardized `MaliKbaseBackendOps` vtable (defaulting to linked
 *    `libmali_kbase_emu.{a,so}` symbols).
 */
#define MALI_KBASE_BACKEND_ABI_VERSION 1U

#define MALI_VK_BACKEND_UAPI_PASSTHROUGH 0
#define MALI_VK_BACKEND_KBASE_EMU_DIRECT 1

typedef struct MaliKbaseBackendStats {
    uint64_t open_calls;
    uint64_t close_calls;
    uint64_t ioctl_calls;
    uint64_t mmap_calls;
    uint64_t munmap_calls;
    uint64_t csf_queues_registered;
    uint64_t csf_queue_groups_created;
    uint64_t csf_queue_kicks;
    uint64_t dmabuf_alloc_calls;
    uint64_t sync_wait_calls;
} MaliKbaseBackendStats;

/**
 * Single unified kbase/dmabuf/sync backend vtable consumed directly by
 * `mali_bionic_runtime` (Bionic libc PLT dispatch) and `ddk_vulkan_icd`.
 * Trailing optional hooks (`is_mali_fd`, `fstat_mali`, `stat_mali`,
 * `access_mali`) may be NULL (defaulting to `fd >= 10000` and synthetic
 * `/dev/mali0` char-device stat metadata).
 */
typedef struct MaliKbaseBackendOps {
    uint32_t abi_version;
    const char *backend_name;

    int (*open_mali)(const char *path, int flags, unsigned int mode);
    int (*close_mali)(int fd);
    int (*ioctl_mali)(int fd, unsigned long req, void *arg);
    void *(*mmap_mali)(void *addr, size_t len, int prot, int flags, int fd, int64_t off);
    int (*munmap_mali)(void *addr, size_t len);
    int (*poll_mali)(void *fds, unsigned long nfds, int timeout_ms);
    int64_t (*read_mali)(int fd, void *buf, size_t count);

    uint64_t (*dmabuf_create_allocator)(void);
    int (*dmabuf_alloc)(uint64_t allocator, const char *heap, size_t len, unsigned int fd_flags, uint64_t heap_flags);
    int (*sync_wait)(int fd, int timeout_ms);
    int (*sync_merge)(const char *name, int fd1, int fd2);

    void (*get_stats)(MaliKbaseBackendStats *out_stats);
    void (*reset_stats)(void);

    /* Optional Bionic libc syscall hooks (NULL -> bionic_runtime defaults). */
    int (*is_mali_fd)(int fd);
    int (*fstat_mali)(int fd, void *bionic_stat_buf);
    int (*stat_mali)(const char *path, void *bionic_stat_buf);
    int (*access_mali)(const char *path, int mode);
} MaliKbaseBackendOps;

/** Registers (or clears when NULL) the active Mali backend vtable in `mali_bionic_runtime`. */
void mali_bionic_set_kbase_backend_ops(const MaliKbaseBackendOps *ops);

/** Returns the currently registered Mali backend vtable in `mali_bionic_runtime`, or NULL. */
const MaliKbaseBackendOps *mali_bionic_get_kbase_backend_ops(void);

/** Direct C symbols exported by `libmali_kbase_emu.{a,so}` (or `libmali_kbase_emu_stub.so`). */
int mali_kbase_backend_open(const char *path, int flags, unsigned int mode);
int mali_kbase_backend_close(int fd);
int mali_kbase_backend_ioctl(int fd, unsigned long req, void *arg);
void *mali_kbase_backend_mmap(void *addr, size_t len, int prot, int flags, int fd, int64_t off);
int mali_kbase_backend_munmap(void *addr, size_t len);
int mali_kbase_backend_poll(void *fds, unsigned long nfds, int timeout_ms);
int64_t mali_kbase_backend_read(int fd, void *buf, size_t count);
uint64_t mali_kbase_backend_dmabuf_create(void);
int mali_kbase_backend_dmabuf_alloc(uint64_t allocator, const char *heap, size_t len, unsigned int fd_flags, uint64_t heap_flags);
int mali_kbase_backend_sync_wait(int fd, int timeout_ms);
int mali_kbase_backend_sync_merge(const char *name, int fd1, int fd2);
void mali_kbase_backend_get_stats(MaliKbaseBackendStats *out_stats);
void mali_kbase_backend_reset_stats(void);

/** Returns the default vtable wired to the linked `mali_kbase_backend_*` symbols. */
const MaliKbaseBackendOps *mali_kbase_backend_default_ops(void);

#ifdef __cplusplus
}
#endif
