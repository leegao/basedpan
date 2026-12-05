// Clean host-callback binding contract for mali_bionic_runtime.
// Allows domain runtimes (ddk_compiler, ddk_vulkan_icd) to register their
// allocator, kbase backend, and guest invocation hooks into bionic_runtime
// without duplicating Bionic libc, pthread, errno, or stat emulation.
#pragma once

#include "aot_cpu_state.h"
#include "bionic_stat_abi.hpp"
#include "mali_kbase_backend_abi.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>

extern "C" void mali_bionic_set_kbase_backend_ops(const MaliKbaseBackendOps *hooks);

namespace mali_bionic {

using UnifiedStubFn = void (*)(AOTCPUState*);

struct BionicAllocatorOps {
    uint64_t (*alloc)(size_t size, size_t align) = nullptr;
    uint64_t (*realloc)(uint64_t ptr, size_t size) = nullptr;
    void (*free)(uint64_t ptr) = nullptr;
    bool (*owns)(uint64_t ptr) = nullptr;
};

struct BionicRuntimeBindings {
    BionicAllocatorOps allocator{};
    const MaliKbaseBackendOps* kbase_ops = nullptr;
    bool (*invoke_guest_va)(AOTCPUState* cpu, uint64_t target_va) = nullptr;
};

namespace detail {
inline BionicRuntimeBindings& runtimeBindingsStorage() {
    static BionicRuntimeBindings s_bindings{};
    return s_bindings;
}
} // namespace detail

inline void bindRuntimeCallbacks(const BionicRuntimeBindings& bindings) {
    detail::runtimeBindingsStorage() = bindings;
    if (bindings.kbase_ops != nullptr) {
        mali_bionic_set_kbase_backend_ops(bindings.kbase_ops);
    }
}

inline const BionicRuntimeBindings& currentRuntimeBindings() {
    return detail::runtimeBindingsStorage();
}

// Looks up a canonical Bionic libc PLT stub owned by bionic_libc_plt_dispatch.cpp.
UnifiedStubFn lookupUnifiedLibcStub(std::string_view symbol);

/** Exports every registered unified Bionic stub (libc, pthread, futex, hidl_string, etc.) into `out`. */
void exportUnifiedLibcStubs(std::unordered_map<std::string, UnifiedStubFn> &out);

} // namespace mali_bionic
