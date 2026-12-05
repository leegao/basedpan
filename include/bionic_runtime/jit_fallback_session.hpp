#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include "guest_memory_map.h"
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "aot_cpu_state.h"

namespace mali_bionic {

using MaliJitFn = void (*)(AOTCPUState *);

struct MaliJitProfileEntry {
    uint64_t rva = 0;
    std::string name;
    uint32_t fn_size = 0;
    std::atomic<uint64_t> hits{0};
    std::atomic<uint64_t> first_lr{0};
    std::atomic<uint64_t> caller_rva{0};
};

struct JitSessionConfig {
    uint64_t image_base = mali_bionic::mem::kGuestDriverBase;
    uint64_t image_span = 0x04000000ULL;
    std::string so_path;
    std::string default_cache_dir;
    std::string compiled_jit_lib_hint;
    const char *const *plt_slot_names = nullptr;
    size_t plt_slot_count = 0;
    const char *plt_table_name = "g_aot_plt_table";
    bool embedded_text_stripped = false;
    bool disable_jit_compile_time = false;
    const void *self_symbol_addr = nullptr;
    int default_batch_max = 128;
    int default_batch_depth = 3;

    // Optional hooks for target-specific debug symbol resolution and SIGSEGV guard pausing.
    std::function<const char *(uint64_t va)> debug_symbol_resolver;
    std::function<void()> on_before_compile;
    std::function<void()> on_after_compile;
};

struct JitSessionStats {
    uint32_t batches_compiled = 0;
    uint32_t funcs_compiled = 0;
    uint32_t unique_funcs_executed = 0;
    uint64_t total_calls_executed = 0;
};

/**
 * Shared runtime on-demand JIT fallback session and lock-free indirect
 * dispatch cache used by both `ddk_compiler` and `ddk_vulkan_icd`.
 *
 * Unifies:
 *   - 131,072-slot (2 MiB) lock-free open-addressed VA -> MaliJitFn cache
 *   - Self-DSO `dlopen(..., RTLD_NOW | RTLD_NOLOAD | RTLD_GLOBAL)` promotion
 *     so dynamically compiled JIT batches resolve `g_aot_plt_table` and
 *     `aot_sub_*` symbols even when loaded under `RTLD_LOCAL`
 *   - `libmali_jit.so` discovery (`MALI_AOT_JIT_LIB` / `MALI_JIT_LIB`) and
 *     subgraph compilation (`MALI_AOT_JIT_BATCH_MAX` / `MALI_AOT_JIT_DEPTH`)
 *   - Cumulative profile & incremental seed dumping (`MALI_AOT_DUMP_SEEDS`
 *     and `MALI_AOT_AUTO_UPDATE_SEEDS`)
 */
class JitFallbackSession {
public:
    static constexpr size_t kFastCacheSize = 1ULL << 17;

    JitFallbackSession() = default;

    /** Configures (or reconfigures) the session parameters before first JIT compile. */
    void configure(const JitSessionConfig &cfg);

    /** Promotes the owning DSO to RTLD_GLOBAL (idempotent) and returns its dlopen handle. */
    void *ensureSelfGlobal();

    /** Lock-free O(1) lookup in the 131,072-slot VA -> MaliJitFn fast cache. */
    MaliJitFn lookupFast(uint64_t target_va) const;

    /** Inserts a resolved or freshly JIT-compiled function into the fast cache. */
    void insertFast(uint64_t target_va, MaliJitFn fn);

    /** Looks up an already-AOT-compiled `aot_sub_<rva>` symbol in the owning DSO. */
    MaliJitFn lookupAotSymbol(uint64_t rva);

    /** Looks up a `libcpp_sub_<rva>` symbol in the owning DSO. */
    MaliJitFn lookupLibcppSymbol(uint64_t rva);

    /**
     * Resolves `target_va` via fast cache -> exported AOT symbol -> on-demand
     * `libmali_jit.so` subgraph compilation. Returns nullptr if unresolvable or
     * if JIT is disabled.
     */
    MaliJitFn getOrCompile(AOTCPUState *cpu, uint64_t target_va);

    /** Attempts to resolve and invoke `target_va` within `[image_base, image_base + image_span)`. */
    bool tryDispatch(AOTCPUState *cpu, uint64_t target_va);

    /** Records a hit on a JIT-compiled or missing guest RVA for seed profiling. */
    void recordEnter(AOTCPUState *cpu, uint64_t rva, const char *fn_name = nullptr, uint32_t fn_size = 0);

    /** Appends all JIT-compiled RVAs to `MALI_AOT_DUMP_SEEDS` if configured. */
    void dumpSeedsIfRequested();

    /** Writes cumulative `unhandled_jit.txt` profile and merges `aot_seeds.txt`. */
    void dumpProfile(const char *default_profile_path,
                     const char *fallback_profile_path,
                     const char *auto_seeds_path,
                     bool print_summary);

    /** Returns current telemetry counters. */
    JitSessionStats getStats() const;

    /** Resets failed-RVA negative cache (useful in tests when toggling env vars). */
    void resetFailedCache();

    static JitFallbackSession &global();

private:
    struct FastSlot {
        std::atomic<uint64_t> va{0};
        std::atomic<MaliJitFn> fn{nullptr};
    };

    using PFN_init_session = int (*)(const char *so_path, const char *cache_dir);
    using PFN_init_session_ex = int (*)(const char *so_path,
                                        const char *cache_dir,
                                        const char *const *plt_slot_names,
                                        size_t plt_slot_count,
                                        const char *plt_table_name);
    using PFN_find_func_start = uint64_t (*)(uint64_t rva);
    using PFN_get_func_info = int (*)(uint64_t rva, const char **out_name, uint32_t *out_size);
    using PFN_compile_subgraph = int (*)(
        uint64_t root_rva,
        int max_batch_funcs,
        int max_depth,
        int (*query_rva_status)(uint64_t rva, void *user),
        void (*on_compiled)(uint64_t rva, void *fn_ptr, const char *fn_name, uint32_t fn_size, void *user),
        void *user);

    void *ensureSelfGlobalLocked();
    MaliJitFn lookupAotSymbolLocked(uint64_t rva);
    bool ensureLoadedLocked();
    MaliJitProfileEntry *getOrCreateProfileEntry(uint64_t rva, const char *fn_name = nullptr, uint32_t fn_size = 0);

    static int queryRvaStatusCb(uint64_t rva, void *user);
    static void onCompiledCb(uint64_t rva, void *fn_ptr, const char *fn_name, uint32_t fn_size, void *user);

    FastSlot fast_cache_[kFastCacheSize];

    mutable std::mutex jit_mu_;
    std::mutex prof_mu_;
    std::mutex dump_mu_;
    JitSessionConfig cfg_{};
    void *self_handle_ = nullptr;
    bool self_handle_initialized_ = false;
    void *jit_lib_handle_ = nullptr;
    bool jit_lib_tried_ = false;
    bool jit_ready_ = false;

    PFN_init_session pfn_init_ = nullptr;
    PFN_init_session_ex pfn_init_ex_ = nullptr;
    PFN_find_func_start pfn_find_start_ = nullptr;
    PFN_get_func_info pfn_get_info_ = nullptr;
    PFN_compile_subgraph pfn_compile_subgraph_ = nullptr;

    std::unordered_set<uint64_t> compiled_rvas_;
    std::unordered_set<uint64_t> failed_rvas_;
    std::unordered_map<uint64_t, std::unique_ptr<MaliJitProfileEntry>> profile_map_;

    std::atomic<uint32_t> batches_compiled_{0};
    std::atomic<uint32_t> funcs_compiled_{0};
    std::atomic<uint32_t> unique_funcs_executed_{0};
    std::atomic<uint64_t> total_calls_executed_{0};
};

} // namespace mali_bionic

extern "C" {

/**
 * Unified indirect-call dispatcher backed by `JitFallbackSession::global()`.
 * Returns 1 if `target_va` was dispatched (via fast cache, AOT symbol, or
 * on-demand JIT compilation), or 0 if unhandled.
 */
__attribute__((visibility("default")))
int mali_aot_dispatch_indirect(AOTCPUState *cpu, uint64_t target_va);

} // extern "C"
