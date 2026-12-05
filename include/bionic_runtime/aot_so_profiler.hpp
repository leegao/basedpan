/*
 * Flag-toggled guest stackframe recorder and function call profiler/tracer
 * shared by ddk_compiler and ddk_vulkan_icd.
 */
#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include "aot_cpu_state.h"
#include "guest_memory_map.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "runtime_config.hpp"
#include <ctime>
#include <sys/mman.h>
#include <unistd.h>
#include <mutex>
#include <vector>

#define AOT_SO_DEBUG_RECORD_STACKFRAMES (1U << 0)
#define AOT_SO_DEBUG_TRACE_CALLS        (1U << 1)
#define AOT_SO_DEBUG_PROFILE_CALLS      (1U << 2)
#define AOT_SO_DEBUG_COMPILER_TRACE     (1U << 3)
#define AOT_SO_MAX_CALL_FRAMES          128U
#define AOT_SO_MAX_PROFILE_FUNCS        16384U

extern "C" {

struct AotSoStackFrame {
    uint64_t    fn_va;
    const char* fn_name;
    uint64_t    caller_va;
    uint64_t    sp;
    uint64_t    fp;
    uint64_t    lr;
    uint64_t    args[4];
    uint64_t    enter_ns;
    uint64_t    child_ns;
};

struct AotSoFnProfileEntry {
    uint64_t    fn_va;
    const char* fn_name;
    uint64_t    call_count;
    uint64_t    total_inclusive_ns;
    uint64_t    total_exclusive_ns;
    uint64_t    max_ns;
};

__attribute__((visibility("default"))) void aot_so_set_debug_flags(uint32_t flags);
__attribute__((visibility("default"))) uint32_t aot_so_get_debug_flags(void);
__attribute__((visibility("default"))) uint32_t aot_so_get_stack_depth(void);
__attribute__((visibility("default"))) void aot_so_unwind_to_depth(uint32_t target_depth);
__attribute__((visibility("default"))) uint32_t aot_so_get_max_stack_depth(void);
__attribute__((visibility("default"))) const struct AotSoStackFrame* aot_so_get_stack_frame(uint32_t idx);
__attribute__((visibility("default"))) void aot_so_reset_profile(void);
__attribute__((visibility("default"))) size_t aot_so_get_profile_entries(struct AotSoFnProfileEntry* out_entries, size_t max_entries);
__attribute__((visibility("default"))) void aot_so_dump_stacktrace(FILE* out);
__attribute__((visibility("default"))) void aot_so_dump_profile(FILE* out);
__attribute__((visibility("default"))) void aot_so_trace_fn_enter(void* cpu_ptr, uint64_t fn_va, const char* fn_name);
__attribute__((visibility("default"))) void aot_so_trace_fn_exit(void* cpu_ptr, uint64_t fn_va, const char* fn_name);
__attribute__((visibility("default"))) void aot_so_dump_ring(FILE* out);
__attribute__((visibility("default"))) void aot_so_ring_reset(void);
__attribute__((visibility("default"))) void aot_so_trace_bb(void* cpu_ptr, uint64_t fn_va, uint64_t bb_va);
__attribute__((visibility("default"))) void aot_so_dump_bb_ring(FILE* out);
__attribute__((visibility("default"))) void aot_so_bb_ring_reset(void);
__attribute__((visibility("default"))) void aot_so_warn_jt_miss(uint64_t fn_va, uint64_t br_va, uint64_t target_va);
__attribute__((visibility("default"))) extern uint64_t g_aot_so_trace_bb_target;
void mali_trace_on_fn_enter(uint64_t fn_va, uint64_t arg0, uint64_t arg1) __attribute__((weak));
void mali_trace_on_fn_exit(uint64_t fn_va) __attribute__((weak));

} // extern "C"

using AotSoSymbolResolverFn = const char* (*)(uint64_t fn_va);
extern "C" __attribute__((visibility("default"))) void aot_so_profiler_set_symbol_resolver(AotSoSymbolResolverFn fn);

