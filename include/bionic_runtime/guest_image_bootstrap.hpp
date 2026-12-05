#pragma once

#include <csignal>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <set>
#include <string>
#include <vector>

#include "aot_cpu_state.h"
#include "mali_kbase_backend_abi.h"

#include <unordered_map>

namespace mali_bionic {

/**
 * Per-DDK-release static BSS and format-table offsets used by both
 * `ddk_compiler` and `ddk_vulkan_icd` during guest image bootstrap.
 */
struct MaliDdkBssLayout {
    const char *release_prefix;
    uint64_t min_image_size;
    uint64_t fmt_rodata_src;
    uint64_t fmt_dst_scratch;
    uint64_t fmt_table_bytes;
    uint64_t fmt_max_bw_off;
    uint64_t fmt_max_bh_off;
    uint64_t fmt_max_layers_off;
    uint64_t fmt_table_ptr_off;
    uint64_t gpu_count_off;
    uint64_t gpu_tbl_ptr_off;
    uint64_t gpu_ready_flag_off;
    uint64_t gpu_entry_ptr_off;
    uint64_t ddebug_magic_off;
    uint64_t ddebug_cfg_ptr1_off;
    uint64_t ddebug_cfg_ptr2_off;
    uint64_t gpu_entry_alias_off;
    uint64_t kbase_page_shift_off;
};

struct InitArrayRunConfig {
    bool run_libcpp = false;
    bool run_driver = true;
    uint64_t driver_entry_count = 0;
    std::function<void(AOTCPUState *)> run_libcpp_fn;
    std::function<void(AOTCPUState *, uint64_t)> run_driver_entry_fn;
    std::function<void(AOTCPUState &)> reset_stack_fn;
    const char *log_tag = "MALI_AOT";
};

struct InitArrayRunResult {
    uint32_t total = 0;
    uint32_t succeeded = 0;
    uint32_t skipped = 0;
    bool skipped_by_env = false;
};

/**
 * Shared guest ELF image bootstrap helpers consolidating Build-ID verification,
 * DDK release detection, R_AARCH64_TLSDESC / relative relocation rebasing,
 * r54p3 format-table seeding, and SIGSEGV-guarded `DT_INIT_ARRAY` execution
 * across `ddk_compiler` and `ddk_vulkan_icd`.
 */
class GuestImageBootstrap {
public:
    /** Scans a mapped or raw ELF buffer for a Mali DDK release string (e.g. `r54p3-00eac0`). */
    static std::string detectMaliDdkRelease(const std::vector<uint8_t> &elf_bytes);

    /** Returns the known static BSS/format layout for `release`, or nullptr if unknown. */
    static const MaliDdkBssLayout *lookupDdkBssLayout(const std::string &release);

    /**
     * Verifies `so_path`'s ELF `NT_GNU_BUILD_ID` against `expected_prefix` unless
     * `allow_mismatch` (or `MALI_AOT_ALLOW_BUILD_ID_MISMATCH=1`) is set.
     * Returns true if the check passes or `expected_prefix` is empty.
     */
    static bool verifyGuestBuildId(const char *so_path,
                                   const char *expected_prefix,
                                   bool allow_mismatch,
                                   std::string *out_actual_bid = nullptr,
                                   std::string *out_err = nullptr);

    /**
     * Applies `R_AARCH64_TLSDESC` relocations (from both standard `SHT_RELA`
     * and Android packed `APS2` `SHT_ANDROID_RELA`) into `mapped`.
     */
    static uint32_t applyTlsDescRelocations(void *mapped,
                                            size_t img_sz,
                                            const std::vector<uint8_t> &raw_elf,
                                            uint64_t tls_data_base_offset = 0x100ULL);

    /** Rebases relative pointer slots in `mapped` by adding `base_va`. */
    static uint32_t rebaseRelativeDataSlots(void *mapped,
                                            size_t img_sz,
                                            uint64_t base_va,
                                            const std::set<uint64_t> &slots);

    /**
     * Copies the 271-entry Mali format table from `.rodata` into scratch BSS,
     * resolves negative sample-count bytes, sets MSAA bits on formats #12/#131,
     * and publishes the pointer into `.bss`.
     */
    static void seedR54p3FormatTable(uint8_t *img_base,
                                     size_t img_sz,
                                     size_t map_sz,
                                     const MaliDdkBssLayout *layout);

    /**
     * Executes lifted `libc++_shared.so` and `libGLES_mali.so` `DT_INIT_ARRAY`
     * constructors under a `SIGSEGV` `sigsetjmp`/`siglongjmp` guard, honoring
     * `MALI_AOT_SKIP_INIT_ARRAY`, `MALI_AOT_INIT_ARRAY_LIMIT`, and
     * `MALI_AOT_TRACE_INIT_ARRAY`, and unwinding `aot_so_profiler` on skipped entries.
     */
    static InitArrayRunResult runGuardedInitArray(AOTCPUState &cpu, const InitArrayRunConfig &cfg);

    /**
     * Seeds `kbase_page_shift` (= 12), queries `KBASE_IOCTL_GET_GPUPROPS` via
     * `kbase_ops` (if provided) to resolve the Mali GPU product ID, and
     * initializes the DDK static BSS pointers via `seedR54p3StaticBss`.
     */
    static bool seedMaliStaticBss(uint8_t *img_base,
                                  size_t img_sz,
                                  uint64_t image_base_va,
                                  uint64_t page_shift_va,
                                  const MaliDdkBssLayout *layout,
                                  const MaliKbaseBackendOps *kbase_ops,
                                  uint32_t default_product_id = 0xB883U);

    /**
     * Binds `slot_names[0..slot_count)` into `PltDispatchRegistry::global()`
     * and populates `out_table[i]` from `symbol_map` (falling back to
     * `unhandled_defaults[i]` when present).
     */
    using PltSlotFn = void (*)(AOTCPUState *);
    static size_t populatePltSlotTable(const char *const *slot_names,
                                       size_t slot_count,
                                       const std::unordered_map<std::string, PltSlotFn> &symbol_map,
                                       PltSlotFn *out_table,
                                       const PltSlotFn *unhandled_defaults = nullptr,
                                       std::unordered_map<std::string, uint64_t> *out_index_by_name = nullptr);

    /** Returns pointer to the shared `DT_INIT_ARRAY` SIGSEGV guard flag. */
    static volatile sig_atomic_t *initArrayGuardFlag();
};

} // namespace mali_bionic
