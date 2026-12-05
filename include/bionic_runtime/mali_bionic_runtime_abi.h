#pragma once

#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include "aot_cpu_state.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Shared Bionic libc / pthread / TLS / Android property runtime interface
 * consumed by both `ddk_compiler` (compiler-only slice) and `ddk_vulkan_icd`
 * (full Vulkan driver slice). Keeps Android userspace libc shims out of
 * `bionic2llvm` core and out of external `libmali_kbase_emu`.
 */
typedef struct MaliBionicRuntimeStats {
    uint64_t property_queries;
    uint64_t tls_slots_allocated;
    uint64_t dl_lookups;
    uint64_t mutex_locks;
    uint64_t mutex_contentions;
    uint64_t cond_waits;
    uint64_t cond_wakes;
    uint64_t threads_created;
    uint64_t dsl_dispatches;
} MaliBionicRuntimeStats;

/** Bionic `pthread_mutexattr_settype` constants (AArch64 Android). */
enum {
    MALI_BIONIC_PTHREAD_MUTEX_NORMAL = 0,
    MALI_BIONIC_PTHREAD_MUTEX_RECURSIVE = 1,
    MALI_BIONIC_PTHREAD_MUTEX_ERRORCHECK = 2,
};

/** Callback used by `mali_bionic_pthread_create` to enter a lifted guest thread routine. */
typedef void (*MaliBionicGuestEntryDispatcher)(AOTCPUState *cpu, uint64_t entry_va);

/**
 * Registers or overrides an Android system property (e.g. `debug.mali.*` or
 * `ro.hardware.vulkan`) returned to guest code calling `__system_property_get`.
 */
int mali_bionic_runtime_set_property(const char *key, const char *value);

/**
 * Queries an Android system property into `out_buf` (null-terminated).
 * Returns the string length written, or 0 if not set.
 */
int mali_bionic_runtime_get_property(const char *key, char *out_buf, size_t out_cap);

/**
 * Looks up a property handle (`prop_info*`) compatible with Bionic's
 * `__system_property_find` / `__system_property_read`. Returns NULL if unset.
 */
const void *mali_bionic_runtime_find_property(const char *key);

/** Reads a property previously located by `mali_bionic_runtime_find_property`. */
int mali_bionic_runtime_read_property(const void *prop_info, char *out_name, char *out_value);

/**
 * Retrieve stable C-string pointers and current serial for a property record
 * returned by `mali_bionic_runtime_find_property`. Used to implement Android's
 * `__system_property_read_callback(pi, cb, cookie)`. Returns 0 on success, -1 if invalid.
 */
int mali_bionic_runtime_get_property_record(const void *prop_info,
                                            const char **out_name,
                                            const char **out_value,
                                            uint32_t *out_serial);

/**
 * Emulate `android::base::CachedProperty::CachedProperty(const char* name)` and
 * `android::base::CachedProperty::Get(bool* changed)` using a layout-agnostic
 * host side-table keyed by guest object address.
 */
void mali_bionic_cached_property_ctor(uint64_t self_addr, const char *prop_name);
const char *mali_bionic_cached_property_get(uint64_t self_addr, uint8_t *out_changed);

/** Returns cumulative runtime telemetry for diagnostics and tests. */
void mali_bionic_runtime_get_stats(MaliBionicRuntimeStats *out_stats);

/** Resets runtime telemetry counters. */
void mali_bionic_runtime_reset_stats(void);

/**
 * 4-byte Bionic `pthread_mutex_t` over Linux `SYS_futex`.
 * Touches ONLY the first 4 bytes (`uint32_t`) of `guest_mutex` so forwarding
 * compact Bionic mutexes never overwrites adjacent guest heap memory.
 */
int mali_bionic_pthread_mutexattr_init(uint32_t *guest_attr);
int mali_bionic_pthread_mutexattr_destroy(uint32_t *guest_attr);
int mali_bionic_pthread_mutexattr_settype(uint32_t *guest_attr, int type);
int mali_bionic_pthread_mutexattr_gettype(const uint32_t *guest_attr, int *out_type);

int mali_bionic_pthread_mutex_init(uint32_t *guest_mutex, const uint32_t *guest_attr);
int mali_bionic_pthread_mutex_destroy(uint32_t *guest_mutex);
int mali_bionic_pthread_mutex_lock(uint32_t *guest_mutex);
int mali_bionic_pthread_mutex_trylock(uint32_t *guest_mutex);
int mali_bionic_pthread_mutex_unlock(uint32_t *guest_mutex);

/**
 * 4-byte Bionic `pthread_cond_t` over Linux `SYS_futex`.
 * Uses a 32-bit generation sequence word at offset 0 of `guest_cond`.
 */
int mali_bionic_pthread_condattr_init(uint32_t *guest_attr);
int mali_bionic_pthread_condattr_destroy(uint32_t *guest_attr);
int mali_bionic_pthread_condattr_setclock(uint32_t *guest_attr, int clock_id);
int mali_bionic_pthread_condattr_getclock(const uint32_t *guest_attr, int *out_clock_id);

int mali_bionic_pthread_cond_init(uint32_t *guest_cond, const uint32_t *guest_attr);
int mali_bionic_pthread_cond_destroy(uint32_t *guest_cond);
int mali_bionic_pthread_cond_wait(uint32_t *guest_cond, uint32_t *guest_mutex);
int mali_bionic_pthread_cond_timedwait(uint32_t *guest_cond,
                                       uint32_t *guest_mutex,
                                       const struct timespec *abstime);
int mali_bionic_pthread_cond_signal(uint32_t *guest_cond);
int mali_bionic_pthread_cond_broadcast(uint32_t *guest_cond);

/** 4-byte Bionic `pthread_rwlock_t` and `pthread_once_t` over `SYS_futex`. */
int mali_bionic_pthread_rwlock_init(uint32_t *guest_rwlock, const void *guest_attr);
int mali_bionic_pthread_rwlock_destroy(uint32_t *guest_rwlock);
int mali_bionic_pthread_rwlock_rdlock(uint32_t *guest_rwlock);
int mali_bionic_pthread_rwlock_wrlock(uint32_t *guest_rwlock);
int mali_bionic_pthread_rwlock_unlock(uint32_t *guest_rwlock);

int mali_bionic_pthread_once(uint32_t *once_ctrl, uint64_t init_routine_va);

/**
 * Guest thread bootstrap (`pthread_create` / `join` / `detach` / TLS keys).
 * Each spawned guest thread receives its own `AOTCPUState`, 1 MiB aligned guest
 * stack, and 4 KiB `TPIDR_EL0` TLS block (with Bionic stack canary at `+0x28`).
 */
void mali_bionic_set_guest_dispatcher(MaliBionicGuestEntryDispatcher fn);
int mali_bionic_pthread_create(uint64_t *thread_out,
                               const void *guest_attr,
                               uint64_t start_routine_va,
                               uint64_t arg);
int mali_bionic_pthread_join(uint64_t thread_id, uint64_t *retval_out);
int mali_bionic_pthread_detach(uint64_t thread_id);
uint64_t mali_bionic_pthread_self(void);
uint64_t mali_bionic_current_tpidr_el0(void);

int mali_bionic_pthread_key_create(uint32_t *key_out, uint64_t destructor_va);
int mali_bionic_pthread_key_delete(uint32_t key);
int mali_bionic_pthread_setspecific(uint32_t key, uint64_t value);
uint64_t mali_bionic_pthread_getspecific(uint32_t key);

/** Core Bionic libc shims (ABI-translated where Bionic differs from glibc). */
int *mali_bionic_errno(void);
int mali_bionic_clock_gettime(int bionic_clk_id, struct timespec *tp);
int mali_bionic_prctl(int option,
                      unsigned long arg2,
                      unsigned long arg3,
                      unsigned long arg4,
                      unsigned long arg5);
long mali_bionic_sysconf(int bionic_name);
int mali_bionic_gettid(void);

/** Virtualized Android dynamic loader shims (`libandroid.so`, `liblog.so`, etc.). */
void *mali_bionic_dlopen(const char *filename, int flags);
void *mali_bionic_dlsym(void *handle, const char *symbol);
int mali_bionic_dlclose(void *handle);
const char *mali_bionic_dlerror(void);

/** ARM64 Bionic auxiliary vector (`getauxval`) and thread-local atexit registration. */
unsigned long mali_bionic_getauxval(unsigned long type);
int mali_bionic_cxa_thread_atexit_impl(uint64_t dtor_va, uint64_t obj, uint64_t dso_handle);

/** Dispatches a Bionic PLT symbol through the default declarative stub DSL registry. */
int mali_bionic_dispatch_plt_symbol(const char *symbol_name, AOTCPUState *cpu);

/** Returns recorded hit count for a symbol in the default Bionic stub DSL registry. */
uint64_t mali_bionic_runtime_get_stub_hit_count(const char *symbol_name);

/**
 * Thread-safe Itanium C++ ABI function-local static guard helpers.
 * Byte 0 states: 0 = uninit, 1 = initialized (bit 0 set for ARM64 fast-path),
 * 2 = initializing on another thread.
 */
int64_t mali_bionic_cxa_guard_acquire(uint64_t guard_va);
void mali_bionic_cxa_guard_release(uint64_t guard_va);
void mali_bionic_cxa_guard_abort(uint64_t guard_va);

/**
 * Dispatches libc++ (`std::__1`) synchronization primitives (`mutex`,
 * `recursive_mutex`, `condition_variable`, `__shared_mutex_base`) onto the
 * real futex-backed Bionic pthread primitives above. Returns 1 if handled.
 */
int mali_bionic_dispatch_libcxx_sync_plt(const char *symbol_name, AOTCPUState *cpu);

/** Formats an AAPCS64 va_list into dst (up to maxlen bytes, NUL-terminated). */
size_t mali_bionic_format_aapcs64_vsnprintf(char *dst,
                                            size_t maxlen,
                                            const char *fmt,
                                            const void *aapcs64_va_list);

#ifdef __cplusplus
}
#endif
