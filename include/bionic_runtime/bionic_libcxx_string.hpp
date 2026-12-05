#pragma once

#include <cstddef>
#include <cstdint>
#include "guest_memory_map.h"
#include <cstdlib>
#include <cstring>
#include <string>

namespace mali_bionic {

/**
 * Canonical Android AArch64 libc++ `std::__1::basic_string<char>` ABI bridge.
 *
 * LP64 libc++ SSO layout (24 bytes):
 *   - Short mode (`(w0 & 1) == 0`): byte 0 holds `(len << 1)`, bytes 1..22 hold chars,
 *     byte `1 + len` holds '\0' (max short length = 22).
 *   - Long mode  (`(w0 & 1) != 0`): `w0` = `(cap | 1)`, `w1` = `len`, `w2` = heap ptr.
 *
 * Parameterized by allocator callbacks so callers using a dedicated guest heap
 * (e.g. `ddk_compiler`'s `GuestHeapAllocator`) never mix `guest_heap_alloc()`
 * with host `std::free()`.
 */
struct GuestLibcxxString {
    uint64_t w0;
    uint64_t w1;
    uint64_t w2;

    using AllocFn = uint64_t (*)(size_t size, size_t align);
    using FreeFn  = void (*)(uint64_t addr);
    using OwnsFn  = bool (*)(uint64_t addr);

    bool isLong() const { return (w0 & 1ULL) != 0; }

    size_t size() const {
        return isLong()
            ? static_cast<size_t>(w1)
            : static_cast<size_t>(reinterpret_cast<const uint8_t *>(this)[0] >> 1);
    }

    const char *c_str() const {
        return isLong()
            ? reinterpret_cast<const char *>(w2)
            : (reinterpret_cast<const char *>(this) + 1);
    }

    std::string toStdString() const {
        const char *p = c_str();
        return p ? std::string(p, size()) : std::string();
    }

    void destroy(OwnsFn owns_fn, FreeFn free_fn) {
        if (isLong() && w2 != 0) {
            if (owns_fn && free_fn && owns_fn(w2)) {
                free_fn(w2);
            } else if (w2 >= 0x10000ULL && (w2 < ::mali_bionic::mem::kGuestDriverBase || w2 >= ::mali_bionic::mem::kGuestPltBase) &&
                       (!owns_fn || !owns_fn(w2))) {
                std::free(reinterpret_cast<void *>(w2));
            }
        }
        w0 = 0;
        w1 = 0;
        w2 = 0;
    }

    void setFromSpan(const char *src, size_t len,
                     AllocFn alloc_fn, OwnsFn owns_fn, FreeFn free_fn) {
        std::string tmp(src ? src : "", len);
        destroy(owns_fn, free_fn);
        if (len <= 22U) {
            auto *b = reinterpret_cast<uint8_t *>(this);
            b[0] = static_cast<uint8_t>(len << 1);
            if (len > 0) std::memcpy(b + 1, tmp.data(), len);
            b[1 + len] = '\0';
        } else {
            size_t cap = (len + 16U) & ~size_t{15};
            cap |= 1U;
            uint64_t buf_va = alloc_fn
                ? alloc_fn(cap + 1U, 16U)
                : reinterpret_cast<uint64_t>(std::malloc(cap + 1U));
            if (buf_va != 0) {
                auto *buf = reinterpret_cast<char *>(buf_va);
                std::memcpy(buf, tmp.data(), len);
                buf[len] = '\0';
                w0 = cap;
                w1 = len;
                w2 = buf_va;
            }
        }
    }
};

} // namespace mali_bionic
