// Centralized C11/C++20-compatible environment configuration for Mali kbase
// lifted-ko runtime, kbase_emu_stub, and CSF firmware emulator.
// Replaces ad-hoc getenv() calls across lifted_kbase_runtime.c, lifted_csffw.c,
// mali_kbase_emu_stub_runtime.cpp, and stub_ioctl_router.cpp.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct KbaseStubConfig {
    uint32_t ko_debug_flags;
    size_t ko_profile_top_n;
    int stub_strict_mode;
    int stub_trace;
    const char *csffw_bin_path;
} KbaseStubConfig;

static inline bool kbase_stub_env_flag_on(const char *name) {
    const char *v = getenv(name);
    return v && v[0] && strcmp(v, "0") != 0 && strcmp(v, "false") != 0 && strcmp(v, "FALSE") != 0;
}

static inline KbaseStubConfig kbase_stub_config_from_env(void) {
    KbaseStubConfig cfg;
    memset(&cfg, 0, sizeof(cfg));

    uint32_t flags = 0;
    const char *raw_mask = getenv("LIFTED_KO_DEBUG_FLAGS");
    if (!raw_mask || !raw_mask[0]) raw_mask = getenv("MALI_KO_DEBUG_FLAGS");
    if (raw_mask && raw_mask[0]) {
        flags |= (uint32_t)strtoul(raw_mask, NULL, 0) & 0x7U;
    }
    if (kbase_stub_env_flag_on("LIFTED_KO_RECORD_STACKFRAMES") ||
        kbase_stub_env_flag_on("LIFTED_KO_STACK_TRACE") ||
        kbase_stub_env_flag_on("MALI_KO_RECORD_STACKFRAMES") ||
        kbase_stub_env_flag_on("MALI_LIFTED_RECORD_STACKFRAMES")) {
        flags |= 0x1U; /* LIFTED_KO_DEBUG_RECORD_STACKFRAMES */
    }
    if (kbase_stub_env_flag_on("LIFTED_KO_TRACE_CALLS") ||
        kbase_stub_env_flag_on("MALI_KO_TRACE_CALLS") ||
        kbase_stub_env_flag_on("MALI_LIFTED_TRACE_CALLS")) {
        flags |= 0x3U; /* RECORD_STACKFRAMES | TRACE_CALLS */
    }
    if (kbase_stub_env_flag_on("LIFTED_KO_PROFILE_CALLS") ||
        kbase_stub_env_flag_on("MALI_KO_PROFILE_CALLS") ||
        kbase_stub_env_flag_on("MALI_LIFTED_PROFILE_CALLS")) {
        flags |= 0x5U; /* RECORD_STACKFRAMES | PROFILE_CALLS */
    }
    const char *top_n_env = getenv("LIFTED_KO_PROFILE_TOP_N");
    if (!top_n_env || !top_n_env[0]) top_n_env = getenv("MALI_KO_PROFILE_TOP_N");
    if (top_n_env && top_n_env[0]) {
        cfg.ko_profile_top_n = (size_t)strtoull(top_n_env, NULL, 0);
        if (cfg.ko_profile_top_n > 0) {
            flags |= 0x5U;
        }
    }
    if (flags & 0x6U) {
        flags |= 0x1U;
    }
    cfg.ko_debug_flags = flags;

    const char *strict_env = getenv("MALI_KBASE_STUB_STRICT");
    cfg.stub_strict_mode = (strict_env && (strict_env[0] == '1' || strict_env[0] == 't' || strict_env[0] == 'T')) ? 1 : 0;

    const char *trace_env = getenv("MALI_KBASE_STUB_TRACE");
    cfg.stub_trace = (trace_env && trace_env[0] != '\0' && trace_env[0] != '0') ? 1 : 0;

    cfg.csffw_bin_path = getenv("MALI_CSFFW_BIN");
    return cfg;
}

#ifdef __cplusplus
}
#endif
