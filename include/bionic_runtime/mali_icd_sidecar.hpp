#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_set>

#include <vulkan/vulkan.h>

#ifndef MALI_SIDECAR_MAGIC
#define MALI_SIDECAR_MAGIC 0x4D414C4953435231ULL
#endif

namespace mali_bionic::sidecar_detail {

struct SidecarRegistry {
    std::mutex mu;
    std::unordered_set<uintptr_t> live_ptrs;

    static SidecarRegistry &instance() {
        static SidecarRegistry reg;
        return reg;
    }
};

} // namespace mali_bionic::sidecar_detail

/// Returns true iff `handle` is a live pointer allocated by `icdSidecarVkAlloc()`
/// and still carrying `MALI_SIDECAR_MAGIC`. Checking the synchronized registry first
/// guarantees we never dereference `meta[-3]` on unowned or arbitrary pointers.
static inline bool icdHasSidecarSlot(const void *handle) {
    if (!handle) return false;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(handle);
    if (addr < 0x10000ULL || (addr & 0x7ULL) != 0ULL) return false;
    auto &reg = mali_bionic::sidecar_detail::SidecarRegistry::instance();
    {
        std::lock_guard<std::mutex> lk(reg.mu);
        if (reg.live_ptrs.find(addr) == reg.live_ptrs.end()) {
            return false;
        }
    }
    const auto *meta = reinterpret_cast<const uint64_t *>(addr);
    return meta[-3] == MALI_SIDECAR_MAGIC;
}

static inline void icdSetSidecar(void *handle, uint64_t tag, void *sidecar) {
    if (!icdHasSidecarSlot(handle)) return;
    auto *meta = reinterpret_cast<uint64_t *>(handle);
    meta[-2] = tag;
    meta[-1] = reinterpret_cast<uintptr_t>(sidecar);
}

template <typename T>
static inline T *icdGetSidecar(const void *handle, uint64_t tag) {
    if (!icdHasSidecarSlot(handle)) return nullptr;
    const auto *meta = reinterpret_cast<const uint64_t *>(handle);
    if (meta[-2] != tag) return nullptr;
    return reinterpret_cast<T *>(meta[-1]);
}

static inline void *VKAPI_PTR icdSidecarVkAlloc(
    void *pUserData, size_t size, size_t alignment, VkSystemAllocationScope scope) {
    const auto *up = static_cast<const VkAllocationCallbacks *>(pUserData);
    size_t eff_align = (alignment == 0) ? 16 : alignment;
    if ((eff_align & (eff_align - 1)) != 0) {
        size_t p = 16;
        while (p < eff_align) p <<= 1;
        eff_align = p;
    }
    const size_t prefix_step = std::max<size_t>(eff_align, 64);
    const size_t extra = (eff_align <= 2048) ? (prefix_step * 2 + 64) : (eff_align + 64);
    const size_t req_sz = size + extra;
    void *raw = nullptr;
    if (up && up->pfnAllocation) {
        raw = up->pfnAllocation(up->pUserData, req_sz, eff_align, scope);
    } else {
        const size_t aligned_sz = (req_sz + eff_align - 1) & ~(eff_align - 1);
        raw = std::aligned_alloc(eff_align, aligned_sz ? aligned_sz : eff_align);
    }
    if (!raw) return nullptr;
    uintptr_t addr = (reinterpret_cast<uintptr_t>(raw) + 64 + eff_align - 1) &
                     ~static_cast<uintptr_t>(eff_align - 1);
    if (eff_align <= 2048 && (addr & 0xFFFULL) < 64ULL) {
        addr += prefix_step;
    }
    void *ptr = reinterpret_cast<void *>(addr);
    auto *meta = reinterpret_cast<uint64_t *>(ptr);
    meta[-5] = static_cast<uint64_t>(size);
    meta[-4] = reinterpret_cast<uintptr_t>(raw);
    meta[-3] = MALI_SIDECAR_MAGIC;
    meta[-2] = 0ULL;
    meta[-1] = 0ULL;
    {
        auto &reg = mali_bionic::sidecar_detail::SidecarRegistry::instance();
        std::lock_guard<std::mutex> lk(reg.mu);
        reg.live_ptrs.insert(addr);
    }
    return ptr;
}

static inline void VKAPI_PTR icdSidecarVkFree(void *pUserData, void *pMemory) {
    if (!pMemory) return;
    const auto *up = static_cast<const VkAllocationCallbacks *>(pUserData);
    if (icdHasSidecarSlot(pMemory)) {
        const uintptr_t addr = reinterpret_cast<uintptr_t>(pMemory);
        {
            auto &reg = mali_bionic::sidecar_detail::SidecarRegistry::instance();
            std::lock_guard<std::mutex> lk(reg.mu);
            reg.live_ptrs.erase(addr);
        }
        auto *meta = reinterpret_cast<uint64_t *>(pMemory);
        void *raw = reinterpret_cast<void *>(meta[-4]);
        meta[-3] = 0ULL;
        if (up && up->pfnFree) {
            up->pfnFree(up->pUserData, raw);
        } else {
            std::free(raw);
        }
        return;
    }
    if (up && up->pfnFree) {
        up->pfnFree(up->pUserData, pMemory);
    } else {
        std::free(pMemory);
    }
}

static inline void *VKAPI_PTR icdSidecarVkRealloc(
    void *pUserData, void *pOriginal, size_t size, size_t alignment, VkSystemAllocationScope scope) {
    if (!pOriginal) return icdSidecarVkAlloc(pUserData, size, alignment, scope);
    if (size == 0) {
        icdSidecarVkFree(pUserData, pOriginal);
        return nullptr;
    }
    if (!icdHasSidecarSlot(pOriginal)) {
        const auto *up = static_cast<const VkAllocationCallbacks *>(pUserData);
        if (up && up->pfnReallocation) {
            return up->pfnReallocation(up->pUserData, pOriginal, size, alignment, scope);
        }
        return std::realloc(pOriginal, size);
    }
    const auto *old_meta = reinterpret_cast<const uint64_t *>(pOriginal);
    const size_t old_size = static_cast<size_t>(old_meta[-5]);
    const uint64_t old_tag = old_meta[-2];
    const uint64_t old_sidecar = old_meta[-1];
    void *next = icdSidecarVkAlloc(pUserData, size, alignment, scope);
    if (!next) return nullptr;
    std::memcpy(next, pOriginal, std::min(old_size, size));
    auto *new_meta = reinterpret_cast<uint64_t *>(next);
    new_meta[-2] = old_tag;
    new_meta[-1] = old_sidecar;
    icdSidecarVkFree(pUserData, pOriginal);
    return next;
}
