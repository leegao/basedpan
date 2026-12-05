// Shared X-macro manifest helper for generated PLT & libc++ export tables.
// Keeps r54p3_*.inc expansion in one place so ddk_compiler and ddk_vulkan_icd
// do not duplicate #include ladders or St6__ndk1 -> St3__1 alias registration.
// Note: libmali_bionic_runtime.a never includes this header with the manifest
// macros enabled, preserving DDK-agnostic layering.
#pragma once

#include "aot_cpu_state.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>

namespace mali_bionic {

using ManifestPltFn = void (*)(AOTCPUState *);

struct LibcppFuncExportDesc {
    const char *sym;
    uint64_t rva;
    ManifestPltFn fn;
};

struct LibcppDataExportDesc {
    const char *sym;
    uint64_t rva;
};

/// Registers a lifted libc++ symbol (and its `St6__ndk1` -> `St3__1` alias) into
/// optional function and RVA maps.
inline void registerLibcppSymbolWithNdkAlias(
    const char *sym,
    uint64_t rva,
    ManifestPltFn fn,
    std::unordered_map<std::string, ManifestPltFn> *fn_reg,
    std::unordered_map<std::string, uint64_t> &rva_map) {
    if (!sym) return;
    std::string s(sym);
    if (fn_reg) (*fn_reg)[s] = fn;
    rva_map[s] = rva;
    size_t p = s.find("St6__ndk1");
    if (p != std::string::npos) {
        std::string a = s;
        a.replace(p, 9, "St3__1");
        if (fn_reg) (*fn_reg)[a] = fn;
        rva_map[a] = rva;
    }
}

} // namespace mali_bionic

#if defined(MALI_PLT_MANIFEST_ENABLE_AOT) && MALI_PLT_MANIFEST_ENABLE_AOT
#include "r54p3_plt_imports.inc"
#endif

#if defined(MALI_PLT_MANIFEST_ENABLE_LIBCPP) && MALI_PLT_MANIFEST_ENABLE_LIBCPP
#include "r54p3_libcpp_plt_imports.inc"
extern "C" {
#define LIBCPP_FUNC_EXPORT(sym, rva, fn) void fn(AOTCPUState *cpu);
#include "r54p3_libcpp_exports.inc"
#undef LIBCPP_FUNC_EXPORT
}
#endif

namespace mali_bionic::manifest {

#if defined(MALI_PLT_MANIFEST_ENABLE_AOT) && MALI_PLT_MANIFEST_ENABLE_AOT
inline constexpr size_t kAotPltCount = MALI_PLT_TABLE_COUNT;
inline const char *const kAotPltNames[MALI_PLT_TABLE_COUNT > 0 ? MALI_PLT_TABLE_COUNT : 1] = {
#define MALI_PLT_IMPORT(idx, name) name,
#include "r54p3_plt_imports.inc"
#undef MALI_PLT_IMPORT
};
#else
inline constexpr size_t kAotPltCount = 0;
inline const char *const kAotPltNames[1] = {nullptr};
#endif

#if defined(MALI_PLT_MANIFEST_ENABLE_LIBCPP) && MALI_PLT_MANIFEST_ENABLE_LIBCPP
inline constexpr size_t kLibcppPltCount = LIBCPP_PLT_TABLE_COUNT;
inline const char *const kLibcppPltNames[LIBCPP_PLT_TABLE_COUNT > 0 ? LIBCPP_PLT_TABLE_COUNT : 1] = {
#define LIBCPP_PLT_IMPORT(idx, name) name,
#include "r54p3_libcpp_plt_imports.inc"
#undef LIBCPP_PLT_IMPORT
};

inline constexpr mali_bionic::LibcppFuncExportDesc kLibcppFuncExports[] = {
#define LIBCPP_FUNC_EXPORT(sym, rva, fn) {sym, rva, &fn},
#include "r54p3_libcpp_exports.inc"
#undef LIBCPP_FUNC_EXPORT
};

inline constexpr mali_bionic::LibcppDataExportDesc kLibcppDataExports[] = {
#define LIBCPP_DATA_EXPORT(sym, rva) {sym, rva},
#include "r54p3_libcpp_exports.inc"
#undef LIBCPP_DATA_EXPORT
};
#else
inline constexpr size_t kLibcppPltCount = 0;
inline const char *const kLibcppPltNames[1] = {nullptr};
#endif

} // namespace mali_bionic::manifest
