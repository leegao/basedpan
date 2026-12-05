/*
 * SPDX-License-Identifier: MIT
 *
 * Canonical Lifted Kernel Module CPU Context ABI (`emulator/lifted_kbase_cpu.h`).
 *
 * Source-of-truth ABI header exported by bionic2llvm (`liblifted_kbase_abi.a`).
 * `struct LiftedKbaseCPU` wraps `struct AOTCPUState cpu` at byte offset 0 and
 * appends `struct LiftedKbaseKoContext ko` as a kernel runtime sidecar at byte
 * offset 784 (`AOT_CPU_STATE_SIZE`).
 *
 * Downstream consumers (such as panthor2kbase) import this header and link
 * against `liblifted_kbase_abi.a` rather than duplicating the struct layout or
 * runtime bridge implementation.
 */
#ifndef LIFTED_KBASE_CPU_H
#define LIFTED_KBASE_CPU_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "aot_cpu_state.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LIFTED_KBASE_CPU_ABI_VERSION 2U

typedef struct LiftedKbaseCPU LiftedKbaseCPU;
typedef void (*LiftedKbaseShimHook)(LiftedKbaseCPU *cpu, const char *ko_profile, const char *callee);

/* Target kernel module hardware/platform profile ID */
enum LiftedKoProfileId {
    KO_PROFILE_R44P1          = 0,
    KO_PROFILE_HUSKY_R54P1    = 1,
    KO_PROFILE_GS201_R47P0    = 2,
    KO_PROFILE_GS101_R47P0_JM = 3,
};

/* Kernel shim dispatch IDs (matches lifted_kernel_shim_dispatch_id) */
enum LiftedKernelShimId {
    KO_SHIM_UNKNOWN                          = 0,
    KO_SHIM_INDIRECT_BLR                     = 1,
    KO_SHIM_KMALLOC                          = 2,
    KO_SHIM_KMALLOC_TRACE                    = 3,
    KO_SHIM_KFREE                            = 4,
    KO_SHIM_MEMSET                           = 5,
    KO_SHIM_MEMCPY                           = 6,
    KO_SHIM_COPY_FROM_USER                   = 7,
    KO_SHIM_COPY_TO_USER                     = 8,
    KO_SHIM_CHECK_OBJECT_SIZE                = 9,
    KO_SHIM_SW_HWEIGHT64                     = 10,
    KO_SHIM_KBASE_HAS_EXEC_VA_ZONE           = 11,
    KO_SHIM_SCNPRINTF                        = 12,
    KO_SHIM_KBASE_DEVICE_GET_LIST            = 13,
    KO_SHIM_KBASE_CREATE_CONTEXT             = 14,
    KO_SHIM_KBASE_DESTROY_CONTEXT            = 15,
    KO_SHIM_KBASE_MEM_POOL_ALLOC_PAGES       = 16,
    KO_SHIM_KERNEL_MAP_USER_IO_PAGES         = 17,
    KO_SHIM_KBASE_MEM_ALLOC                  = 18,
    KO_SHIM_KBASE_MEM_ALIAS                  = 19,
    KO_SHIM_KBASE_CSF_FIRMWARE_GET_GLB_IFACE = 20,
    KO_SHIM_CSF_QUEUE_REGISTER_INTERNAL      = 21,
    KO_SHIM_CREATE_QUEUE_GROUP               = 22,
    KO_SHIM_KBASE_CSF_TILER_HEAP_INIT        = 23,
    KO_SHIM_NOOP_EXTERNAL                    = 24,
    KO_SHIM_JD_SUBMIT_ATOM                   = 25,
    KO_SHIM_JD_RUN_ATOM                      = 26,
    KO_SHIM_REGION_FIND_ENCLOSING            = 27,
    KO_SHIM_LIST_ADD_VALID                   = 28,
    KO_SHIM_LIST_DEL_ENTRY_VALID             = 29,
};

#define LIFTED_KO_DEBUG_RECORD_STACKFRAMES (1U << 0)
#define LIFTED_KO_DEBUG_TRACE_CALLS        (1U << 1)
#define LIFTED_KO_DEBUG_PROFILE_CALLS      (1U << 2)
#define LIFTED_KO_MAX_CALL_FRAMES          64U

struct LiftedKoStackFrame {
    const char *ko_profile;
    const char *fn_name;
    uint64_t entry_pc;
    uint64_t caller_pc;
    uint64_t sp;
    uint64_t fp;
    uint64_t lr;
    uint64_t args[4];
    uint64_t enter_ns;
    uint64_t child_ns;
};

struct LiftedKoFnProfileEntry {
    const char *ko_profile;
    const char *fn_name;
    uint64_t entry_pc;
    uint64_t call_count;
    uint64_t total_inclusive_ns;
    uint64_t total_exclusive_ns;
    uint64_t max_ns;
};

#define LIFTED_KO_HEAP_MAGIC        0x4B414C43U
#define LIFTED_KO_STATE_ALLOCATED   0xA110CA7EU
#define LIFTED_KO_STATE_FREED       0xF2EED00DU
#define LIFTED_KO_POISON_FREE_BYTE  0x6BU
#define LIFTED_KO_REDZONE_BYTE      0xFEU

struct LiftedKoHeapBlockHdr {
    uint32_t magic;
    uint32_t state;
    uint32_t payload_size;
    uint32_t alloc_seq;
    uint64_t alloc_guest_pc;
    uint64_t free_guest_pc;
    const char *alloc_fn;
    const char *free_fn;
    void *alloc_host_bt[4];
    void *free_host_bt[4];
} __attribute__((aligned(16)));

struct LiftedKoHeap {
    uint32_t used;
    uint32_t alloc_count;
    uint32_t free_count;
    uint32_t double_free_errors;
    uint32_t uaf_errors;
    uint8_t arena[65536] __attribute__((aligned(16)));
};

/* Kernel-module-specific runtime sidecar appended immediately after AOTCPUState. */
struct LiftedKbaseKoContext {
    uint8_t n, z, c, v;
    uint32_t _pad_flags;
    uint64_t sp_el0;
    uint64_t daif;
    uint64_t ttbr0_el1;
    uint64_t ttbr1_el1;
    uint64_t totalram_pages;
    uint64_t kmalloc_cache_dummy;
    uint64_t cpu_hwcaps;
    uint64_t _reserved_dummy_slot;
    uint64_t dev_list_head[2];
    uint64_t insns_executed;
    uint64_t calls_executed;
    void *user_ctx;
    LiftedKbaseShimHook shim_hook;
    struct LiftedKoHeap heap;
    uint64_t scs_stack[128];
    uint8_t stack[65536] __attribute__((aligned(16)));
    uint8_t task_struct[4096] __attribute__((aligned(16)));
    uint64_t cur_pc;
    const char *cur_fn;
    uint32_t debug_flags;
    uint32_t call_depth;
    uint32_t max_call_depth;
    struct LiftedKoStackFrame call_frames[LIFTED_KO_MAX_CALL_FRAMES];
    /* Dedicated 4 KiB zeroed scratch page for unmapped kernel .data/.bss globals
     * so non-zero struct field accesses never clobber shim_hook or heap metadata. */
    uint8_t dummy_global_page[4096] __attribute__((aligned(16)));
};

/* Unified lifted kernel CPU state: AOTCPUState at offset 0 + KO sidecar at offset 784. */
struct LiftedKbaseCPU {
    struct AOTCPUState cpu;
    struct LiftedKbaseKoContext ko;
};

#define LIFTED_KBASE_OFF_X0              offsetof(struct LiftedKbaseCPU, cpu.x)
#define LIFTED_KBASE_OFF_SP              offsetof(struct LiftedKbaseCPU, cpu.sp)
#define LIFTED_KBASE_OFF_PC              offsetof(struct LiftedKbaseCPU, cpu.pc)
#define LIFTED_KBASE_OFF_TPIDR_EL0       offsetof(struct LiftedKbaseCPU, cpu.tpidr_el0)
#define LIFTED_KBASE_OFF_V0              offsetof(struct LiftedKbaseCPU, cpu.v)
#define LIFTED_KBASE_OFF_KO_CTX          offsetof(struct LiftedKbaseCPU, ko)
#define LIFTED_KBASE_OFF_N               offsetof(struct LiftedKbaseCPU, ko.n)
#define LIFTED_KBASE_OFF_Z               offsetof(struct LiftedKbaseCPU, ko.z)
#define LIFTED_KBASE_OFF_C               offsetof(struct LiftedKbaseCPU, ko.c)
#define LIFTED_KBASE_OFF_V               offsetof(struct LiftedKbaseCPU, ko.v)
#define LIFTED_KBASE_OFF_SP_EL0          offsetof(struct LiftedKbaseCPU, ko.sp_el0)
#define LIFTED_KBASE_OFF_DAIF            offsetof(struct LiftedKbaseCPU, ko.daif)
#define LIFTED_KBASE_OFF_TTBR0_EL1       offsetof(struct LiftedKbaseCPU, ko.ttbr0_el1)
#define LIFTED_KBASE_OFF_TTBR1_EL1       offsetof(struct LiftedKbaseCPU, ko.ttbr1_el1)
#define LIFTED_KBASE_OFF_TOTALRAM_PAGES  offsetof(struct LiftedKbaseCPU, ko.totalram_pages)
#define LIFTED_KBASE_OFF_KMALLOC_CACHE   offsetof(struct LiftedKbaseCPU, ko.kmalloc_cache_dummy)
#define LIFTED_KBASE_OFF_CPU_HWCAPS      offsetof(struct LiftedKbaseCPU, ko.cpu_hwcaps)
#define LIFTED_KBASE_OFF_DUMMY_GLOBAL    offsetof(struct LiftedKbaseCPU, ko.dummy_global_page)
#define LIFTED_KBASE_OFF_DEV_LIST_HEAD   offsetof(struct LiftedKbaseCPU, ko.dev_list_head)
#define LIFTED_KBASE_OFF_INSNS_EXECUTED  offsetof(struct LiftedKbaseCPU, ko.insns_executed)
#define LIFTED_KBASE_OFF_CALLS_EXECUTED  offsetof(struct LiftedKbaseCPU, ko.calls_executed)

#if defined(__cplusplus)
static_assert(offsetof(struct LiftedKbaseCPU, cpu) == 0U,
              "LiftedKbaseCPU::cpu must start at byte offset 0");
static_assert(offsetof(struct LiftedKbaseCPU, ko) == AOT_CPU_STATE_SIZE,
              "LiftedKbaseCPU::ko sidecar must start immediately after AOTCPUState (784)");
static_assert(offsetof(struct LiftedKbaseCPU, ko.n) == 784U &&
              offsetof(struct LiftedKbaseCPU, ko.z) == 785U &&
              offsetof(struct LiftedKbaseCPU, ko.c) == 786U &&
              offsetof(struct LiftedKbaseCPU, ko.v) == 787U,
              "LiftedKbaseCPU NZCV flags must match unified lifter NZCV offsets (784..787)");
#else
_Static_assert(offsetof(struct LiftedKbaseCPU, cpu) == 0U,
               "LiftedKbaseCPU::cpu must start at byte offset 0");
_Static_assert(offsetof(struct LiftedKbaseCPU, ko) == AOT_CPU_STATE_SIZE,
               "LiftedKbaseCPU::ko sidecar must start immediately after AOTCPUState (784)");
_Static_assert(offsetof(struct LiftedKbaseCPU, ko.n) == 784U &&
               offsetof(struct LiftedKbaseCPU, ko.z) == 785U &&
               offsetof(struct LiftedKbaseCPU, ko.c) == 786U &&
               offsetof(struct LiftedKbaseCPU, ko.v) == 787U,
               "LiftedKbaseCPU NZCV flags must match unified lifter NZCV offsets (784..787)");
#endif

uint32_t lifted_kbase_cpu_abi_version(void);
void lifted_kbase_cpu_init(LiftedKbaseCPU *cpu, void *user_ctx, LiftedKbaseShimHook shim_hook);
void lifted_ko_set_debug_flags(LiftedKbaseCPU *cpu, uint32_t flags);
uint32_t lifted_ko_get_debug_flags(const LiftedKbaseCPU *cpu);
typedef void (*LiftedKoTraceSinkFn)(const char *ko_profile, const char *fn_name, uint64_t entry_pc, bool is_enter, int64_t ret_val);
void lifted_ko_set_trace_sink(LiftedKoTraceSinkFn sink);
LiftedKoTraceSinkFn lifted_ko_get_trace_sink(void);
void lifted_ko_trace_fn_enter(LiftedKbaseCPU *cpu, uint32_t profile_id, const char *fn_name, uint64_t entry_pc);
void lifted_ko_trace_fn_exit(LiftedKbaseCPU *cpu, uint32_t profile_id, const char *fn_name, uint64_t entry_pc, int64_t ret_val);
void lifted_ko_reset_profile(void);
size_t lifted_ko_get_profile_entries(struct LiftedKoFnProfileEntry *out_entries, size_t max_entries);
void lifted_ko_dump_profile(FILE *out);
void *lifted_ko_heap_alloc(LiftedKbaseCPU *cpu, size_t sz);
int lifted_ko_heap_free(LiftedKbaseCPU *cpu, void *ptr);
bool lifted_ko_heap_reset_if_quiescent(LiftedKbaseCPU *cpu);
bool lifted_ko_check_mem_access(LiftedKbaseCPU *cpu, const void *ptr, size_t sz, bool is_write);
void lifted_ko_print_stacktrace(LiftedKbaseCPU *cpu, const char *reason, const struct LiftedKoHeapBlockHdr *hdr);
const void *lifted_ko_rodata_ptr(LiftedKbaseCPU *cpu, const char *ko_profile, uint32_t rodata_offset, const void *fallback_slice);
const void *lifted_ko_rodata_ptr_id(LiftedKbaseCPU *cpu, uint32_t profile_id, uint32_t rodata_offset, const void *fallback_slice);
bool lifted_ko_is_image_mapped(const char *ko_profile, size_t *out_rodata_size);
const char *lifted_kernel_shim_id_name(uint32_t shim_id);
void lifted_kernel_shim_dispatch_id(LiftedKbaseCPU *cpu, uint32_t profile_id, uint32_t shim_id);
void lifted_kernel_shim_dispatch(LiftedKbaseCPU *cpu, const char *ko_profile, const char *callee);

#ifdef __cplusplus
}
#endif

#endif /* LIFTED_KBASE_CPU_H */
