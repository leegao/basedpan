#pragma once

#include <algorithm>
#include <cstdint>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <memory>
#include <mutex>
#include <vector>
#include <string>

namespace mali_bionic {

/**
 * Centralized runtime configuration parsed once from environment variables
 * for `mali_bionic_runtime` and shared by both `ddk_compiler` and
 * `ddk_vulkan_icd`. Legacy alias env vars are accepted as fallbacks so
 * existing scripts continue working without modification.
 */
struct RuntimeConfig {
    bool stub_trace = false;
    bool icd_log = false;
    bool logcat_stderr = false;

    uint32_t so_debug_flags = 0;
    size_t so_profile_top_n = 0;
    bool so_trace_std = false;
    bool so_ring_enabled = false;
    bool so_ring_explicit_disable = false;
    std::string so_trace_bb;

    bool disable_jit = false;
    std::string jit_lib_path;
    std::string jit_cache_dir;
    std::string jit_profile_path;
    std::string dump_seeds_path;
    bool auto_update_seeds = true;
    int jit_batch_max = 128;
    int jit_depth = 3;
    bool jit_log = false;

    bool vk_trace_calls = false;
    bool allow_build_id_mismatch = false;
    bool allow_synth_fallback = false;
    bool skip_init_array = false;
    uint64_t init_array_limit = UINT64_MAX;
    bool trace_init_array = false;
    bool trap_unhandled_plt = false;
    bool no_crash_handler = false;

    std::string driver_so_path;
    std::string libcpp_so_path;
    std::string vk_trace_out;
    std::string expected_build_id;
    bool vulkan_icd_auto_bootstrap = false;
    int vulkan_icd_auto_bootstrap_override = -1;
    std::string vulkan_icd_ddk_so;
    bool lir_dump_raw = false;
    bool lir_dump_full = false;
    int watchdog_seconds = 0;
    bool plt_profile = false;
    bool jit_batch_max_explicit = false;
    bool jit_depth_explicit = false;
    std::string vfs_overlay;
    bool vfs_strict = true;

    static bool envFlagOn(const char *name) {
        const char *v = std::getenv(name);
        return v && v[0] && std::strcmp(v, "0") != 0 && std::strcmp(v, "false") != 0;
    }

    static const char *firstNonEmptyEnv(const char *primary, const char *fallback = nullptr) {
        if (const char *v = std::getenv(primary); v && v[0]) return v;
        if (fallback) {
            if (const char *v = std::getenv(fallback); v && v[0]) return v;
        }
        return nullptr;
    }


    // Process-wide cached immutable snapshot so hot paths never call std::getenv()
    // and never race with reloadForTests(). Published snapshots are retained in
    // s_history so existing const references remain valid without locks.
    static const RuntimeConfig &cached() {
        if (const RuntimeConfig *cur = snapshotPtr().load(std::memory_order_acquire)) {
            return *cur;
        }
        std::lock_guard<std::mutex> lk(snapshotMutex());
        if (const RuntimeConfig *cur = snapshotPtr().load(std::memory_order_relaxed)) {
            return *cur;
        }
        return publishLocked(fromEnvironment());
    }

    static const RuntimeConfig &reloadForTests() {
        std::lock_guard<std::mutex> lk(snapshotMutex());
        return publishLocked(fromEnvironment());
    }

private:
    static std::atomic<const RuntimeConfig *> &snapshotPtr() {
        static std::atomic<const RuntimeConfig *> s_ptr{nullptr};
        return s_ptr;
    }

    static std::mutex &snapshotMutex() {
        static std::mutex s_mu;
        return s_mu;
    }

    static const RuntimeConfig &publishLocked(RuntimeConfig next) {
        static std::vector<std::unique_ptr<const RuntimeConfig>> s_history;
        auto owned = std::make_unique<const RuntimeConfig>(std::move(next));
        const RuntimeConfig *raw = owned.get();
        s_history.push_back(std::move(owned));
        snapshotPtr().store(raw, std::memory_order_release);
        return *raw;
    }

public:

    static RuntimeConfig fromEnvironment() {
        RuntimeConfig cfg;
        const char *e1 = std::getenv("MALI_BIONIC_STUB_TRACE");
        const char *e2 = std::getenv("MALI_KBASE_STUB_TRACE");
        cfg.stub_trace = (e1 && e1[0] == '1') || (e2 && e2[0] == '1');

        const char *icd = std::getenv("MALI_AOT_ICD_LOG");
        cfg.icd_log = (icd && icd[0] && icd[0] != '0');
        cfg.logcat_stderr = envFlagOn("MALI_BIONIC_LOGCAT") || envFlagOn("MALI_LOGCAT") || envFlagOn("MALI_DFC_LIST");

        if (const char *raw_mask = firstNonEmptyEnv("AOT_SO_DEBUG_FLAGS", "MALI_SO_DEBUG_FLAGS")) {
            cfg.so_debug_flags |= static_cast<uint32_t>(std::strtoul(raw_mask, nullptr, 0)) & 0xFU;
        }
        if (envFlagOn("AOT_SO_STACK_TRACE") || envFlagOn("AOT_SO_RECORD_STACKFRAMES") ||
            envFlagOn("MALI_SO_RECORD_STACKFRAMES") || envFlagOn("MALI_LIFTED_RECORD_STACKFRAMES")) {
            cfg.so_debug_flags |= 1U;
        }
        if (envFlagOn("AOT_SO_TRACE_CALLS") || envFlagOn("MALI_SO_TRACE_CALLS") ||
            envFlagOn("MALI_LIFTED_TRACE_CALLS")) {
            cfg.so_debug_flags |= (1U | 2U);
        }
        if (envFlagOn("AOT_SO_PROFILE_CALLS") || envFlagOn("MALI_SO_PROFILE_CALLS") ||
            envFlagOn("MALI_LIFTED_PROFILE_CALLS")) {
            cfg.so_debug_flags |= (1U | 4U);
        }
        if (const char *top_n_env = firstNonEmptyEnv("AOT_SO_PROFILE_TOP_N", "MALI_SO_PROFILE_TOP_N")) {
            cfg.so_profile_top_n = static_cast<size_t>(std::strtoull(top_n_env, nullptr, 0));
            if (cfg.so_profile_top_n > 0) {
                cfg.so_debug_flags |= (1U | 4U);
            }
        }
        cfg.so_trace_std = envFlagOn("MALI_SO_TRACE_STD") || envFlagOn("AOT_SO_TRACE_STD");
        cfg.so_ring_enabled = envFlagOn("AOT_SO_RING") || envFlagOn("MALI_SO_RING");
        cfg.so_ring_explicit_disable = envFlagOn("AOT_SO_NO_RING") || envFlagOn("MALI_SO_NO_RING");
        if (const char *bb = firstNonEmptyEnv("AOT_SO_TRACE_BB", "MALI_SO_TRACE_BB")) {
            if (std::strcmp(bb, "0") != 0 && std::strcmp(bb, "false") != 0) {
                cfg.so_trace_bb = bb;
            }
        }

        // Unified JIT fallback knobs (accepting both compiler and legacy ICD names).
        cfg.disable_jit = envFlagOn("MALI_AOT_DISABLE_JIT") || envFlagOn("MALI_AOT_NO_JIT");
        if (const char *v = firstNonEmptyEnv("MALI_AOT_JIT_LIB", "MALI_JIT_LIB")) {
            cfg.jit_lib_path = v;
        }
        if (const char *v = firstNonEmptyEnv("MALI_AOT_JIT_CACHE", "MALI_VK_ICD_JIT_CACHE")) {
            cfg.jit_cache_dir = v;
        }
        if (const char *v = firstNonEmptyEnv("MALI_AOT_JIT_PROFILE")) {
            cfg.jit_profile_path = v;
        }
        if (const char *v = firstNonEmptyEnv("MALI_AOT_DUMP_SEEDS")) {
            cfg.dump_seeds_path = v;
        }
        if (const char *v = std::getenv("MALI_AOT_AUTO_UPDATE_SEEDS")) {
            cfg.auto_update_seeds = (std::strcmp(v, "0") != 0 && std::strcmp(v, "false") != 0);
        }
        if (const char *bm = firstNonEmptyEnv("MALI_AOT_JIT_BATCH_MAX")) {
            cfg.jit_batch_max = std::max(1, std::atoi(bm));
            cfg.jit_batch_max_explicit = true;
        } else if (envFlagOn("MALI_AOT_JIT_SINGLE")) {
            cfg.jit_batch_max = 1;
            cfg.jit_batch_max_explicit = true;
        }
        cfg.jit_depth = (cfg.jit_batch_max == 1) ? 0 : 3;
        if (const char *bd = firstNonEmptyEnv("MALI_AOT_JIT_DEPTH")) {
            cfg.jit_depth = std::max(0, std::atoi(bd));
            cfg.jit_depth_explicit = true;
        }
        cfg.jit_log = envFlagOn("MALI_AOT_JIT_LOG");

        // Call tracing, bootstrap, and diagnostics knobs.
        cfg.vk_trace_calls = envFlagOn("MALI_VK_TRACE_CALLS");
        cfg.allow_build_id_mismatch = envFlagOn("MALI_AOT_ALLOW_BUILD_ID_MISMATCH");
        cfg.allow_synth_fallback = envFlagOn("MALI_AOT_ALLOW_SYNTH_FALLBACK");
        cfg.skip_init_array = envFlagOn("MALI_AOT_SKIP_INIT_ARRAY");
        if (const char *lim = firstNonEmptyEnv("MALI_AOT_INIT_ARRAY_LIMIT")) {
            cfg.init_array_limit = static_cast<uint64_t>(std::strtoull(lim, nullptr, 10));
        }
        cfg.trace_init_array = envFlagOn("MALI_AOT_TRACE_INIT_ARRAY");
        cfg.trap_unhandled_plt = envFlagOn("MALI_AOT_TRAP_UNHANDLED_PLT");
        cfg.no_crash_handler = envFlagOn("MALI_AOT_NO_CRASH_HANDLER");

        if (const char *v = firstNonEmptyEnv("MALI_DDK_LIB", "MALI_AOT_DRIVER_SO")) {
            cfg.driver_so_path = v;
        }
        if (const char *v = firstNonEmptyEnv("MALI_AOT_LIBCPP_SO")) {
            cfg.libcpp_so_path = v;
        }
        if (const char *v = firstNonEmptyEnv("MALI_VK_TRACE_OUT", "MALI_SO_TRACE_OUT")) {
            cfg.vk_trace_out = v;
            cfg.so_debug_flags |= 8U;
        }

        if (const char *v = firstNonEmptyEnv("MALI_AOT_EXPECTED_BUILD_ID")) {
            cfg.expected_build_id = v;
        }
        if (const char *v = std::getenv("MALI_VULKAN_ICD_AUTO_BOOTSTRAP"); v && v[0]) {
            if (std::strcmp(v, "0") == 0 || std::strcmp(v, "false") == 0) {
                cfg.vulkan_icd_auto_bootstrap = false;
                cfg.vulkan_icd_auto_bootstrap_override = 0;
            } else {
                cfg.vulkan_icd_auto_bootstrap = true;
                cfg.vulkan_icd_auto_bootstrap_override = 1;
            }
        }
        if (const char *v = firstNonEmptyEnv("MALI_VULKAN_ICD_DDK_SO")) {
            cfg.vulkan_icd_ddk_so = v;
        }
        cfg.lir_dump_raw = envFlagOn("MALI_LIR_DUMP_RAW");
        cfg.lir_dump_full = envFlagOn("MALI_LIR_DUMP_FULL");
        if (const char *wd = firstNonEmptyEnv("AOT_SO_WATCHDOG_S", "MALI_AOT_WATCHDOG_S")) {
            cfg.watchdog_seconds = std::atoi(wd);
        }
        cfg.plt_profile = envFlagOn("MALI_PLT_PROFILE");
        if (const char *v = firstNonEmptyEnv("MALI_VFS_OVERLAY")) {
            cfg.vfs_overlay = v;
        }
        if (const char *v = std::getenv("MALI_VFS_STRICT")) {
            cfg.vfs_strict = (std::strcmp(v, "0") != 0 && std::strcmp(v, "false") != 0);
        }
        return cfg;
    }
};

} // namespace mali_bionic
