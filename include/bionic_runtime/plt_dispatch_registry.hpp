#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include "guest_memory_map.h"
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "aot_cpu_state.h"

extern "C" {

static constexpr size_t MALI_AOT_MAX_PLT_SLOTS = 1024U;
typedef void (*MaliAotPltFn)(AOTCPUState *cpu);

/**
 * Single canonical PLT dispatch table shared by `ddk_compiler` and
 * `ddk_vulkan_icd` (and resolved by dynamically loaded JIT batches via
 * `RTLD_GLOBAL`).
 */
__attribute__((visibility("default")))
extern MaliAotPltFn g_aot_plt_table[MALI_AOT_MAX_PLT_SLOTS];

/** Fallback no-op stub referenced by lifted AOT/JIT objects for unbound slots. */
__attribute__((visibility("default")))
uint64_t __mali_unhandled_plt_stub(AOTCPUState *cpu);

/** Patches a named PLT slot in `g_aot_plt_table`. Returns true if found. */
__attribute__((visibility("default")))
bool aot_patch_plt_by_name(const char *sym_name, MaliAotPltFn fn);

} // extern "C"

namespace mali_bionic {

constexpr uint64_t kSynthPltVaBase = mali_bionic::mem::kGuestPltBase;

/**
 * Unified PLT slot registry, lifted `libc++_shared.so` export map
 * (`St6__ndk1` + `St3__1` aliases), and host `R_AARCH64_GLOB_DAT` resolver
 * shared across `ddk_compiler` and `ddk_vulkan_icd`.
 */
class PltDispatchRegistry {
public:
    /** Installs default Bionic/libc++ fallback trampolines into all 1024 slots of `g_aot_plt_table`. */
    void installDefaultTrampolines();

    /** Registers the ordered PLT slot names (`0..count-1`) and builds the name -> index map. */
    size_t bindSlotNames(const char *const *names, size_t count);

    /** Registers a lifted `libc++_shared.so` function or data export (plus `St3__1` alias). */
    void registerLibcppExport(const char *sym, uint64_t rva, MaliAotPltFn fn, bool is_func);

    /** Clears all registered `libc++_shared.so` exports. */
    void clearLibcppExports();

    /** Looks up a lifted `libc++_shared.so` function by mangled symbol name. */
    MaliAotPltFn lookupLibcppFunc(const std::string &sym) const;

    /** Looks up a lifted `libc++_shared.so` function RVA (returns 0 if absent). */
    uint64_t lookupLibcppFuncRva(const std::string &sym) const;

    /** Looks up a lifted `libc++_shared.so` data RVA (returns 0 if absent). */
    uint64_t lookupLibcppDataRva(const std::string &sym) const;

    /** Looks up a PLT slot index by symbol name (returns -1 if absent). */
    int64_t lookupPltIndex(const std::string &sym) const;

    /** Returns the bound symbol name for `slot`, or empty string if unbound. */
    const std::string &slotName(size_t slot) const;

    /** Dispatches a synthetic PLT VA (`0x600000000 + idx * 4`). Returns true if handled. */
    bool tryDispatchSynthPltVa(AOTCPUState *cpu, uint64_t target_va) const;

    /**
     * Resolves host-provided `R_AARCH64_GLOB_DAT` symbols (`__stack_chk_guard`,
     * `__progname`, `stdin`, `stdout`, `stderr`, `environ`, `IAllocator::descriptor`).
     */
    static void *resolveHostGlobDatSymbol(const std::string &sym);

    /** Default trampoline target for `g_aot_plt_table[idx]`. */
    void dispatchSlotDefault(size_t idx, AOTCPUState *cpu);

    /** Returns cumulative unhandled PLT hit count. */
    uint64_t unhandledHits() const { return unhandled_hits_.load(std::memory_order_relaxed); }

    /** Logs an unhandled PLT hit (deduplicated) and optionally aborts if `MALI_AOT_TRAP_UNHANDLED_PLT=1`. */
    void reportUnhandledPlt(const char *tag, size_t idx, const std::string &sym, AOTCPUState *cpu);

    static PltDispatchRegistry &global();

private:
    std::string slot_names_[MALI_AOT_MAX_PLT_SLOTS];
    size_t slot_count_ = 0;
    std::unordered_map<std::string, uint64_t> index_by_name_;
    std::unordered_map<std::string, MaliAotPltFn> libcpp_funcs_;
    std::unordered_map<std::string, uint64_t> libcpp_func_rvas_;
    std::unordered_map<std::string, uint64_t> libcpp_data_rvas_;
    std::atomic<uint64_t> unhandled_hits_{0};
    std::mutex log_mu_;
    std::unordered_set<std::string> unhandled_logged_;
};

} // namespace mali_bionic
