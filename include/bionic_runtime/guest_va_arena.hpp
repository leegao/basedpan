#ifndef MALI_BIONIC_RUNTIME_GUEST_VA_ARENA_HPP
#define MALI_BIONIC_RUNTIME_GUEST_VA_ARENA_HPP

#include <cstddef>
#include <cstdint>
#include <mutex>

#include "guest_memory_map.h"

extern "C" {
/// Runtime guest driver base VA referenced by `--relocatable-guest-base` lifted AOT code.
/// Defaults to `MALI_GUEST_DRIVER_BASE` (0x400000000) and is updated if `GuestVaArena`
/// relocates away from a host/sanitizer collision.
extern uint64_t g_mali_guest_driver_base;
}

namespace mali_bionic {

/// Single contiguous 16 GiB PROT_NONE guest VA reservation with fixed sub-region offsets:
///   +0x0000_0000 (0..1 GiB)  : Guest driver image (libGLES_mali.so)
///   +0x4000_0000 (1..2 GiB)  : Guest libc++_shared.so + auxiliary DSOs
///   +0x8000_0000 (2..3 GiB)  : Synthetic PLT, HLE trampolines, guest stacks
///   +0xC000_0000 (3..16 GiB) : Guest heap arena (13 GiB)
class GuestVaArena {
public:
    static constexpr uint64_t kArenaSize        = 16ULL * 1024ULL * 1024ULL * 1024ULL;
    static constexpr uint64_t kAlignment        = 2ULL * 1024ULL * 1024ULL; // 2 MiB
    static constexpr uint64_t kDriverOffset     = 0x00000000ULL;
    static constexpr uint64_t kLibcppOffset     = 0x40000000ULL;
    static constexpr uint64_t kPltStackOffset   = 0x80000000ULL;
    static constexpr uint64_t kHeapOffset       = 0xC0000000ULL;
    static constexpr uint64_t kHeapSize         = kArenaSize - kHeapOffset;

    GuestVaArena() = default;
    ~GuestVaArena();

    GuestVaArena(const GuestVaArena &) = delete;
    GuestVaArena &operator=(const GuestVaArena &) = delete;

    /// Process-wide singleton arena.
    static GuestVaArena &global();

    /// Reserve the 16 GiB VA arena at `preferred_hint` (using `MAP_FIXED_NOREPLACE`),
    /// falling back to a kernel-chosen 2 MiB-aligned 16 GiB range on `EEXIST`.
    /// When `update_global_base` is true, updates `g_mali_guest_driver_base`.
    bool reserve(uint64_t preferred_hint = mali_bionic::mem::kGuestDriverBase,
                 bool update_global_base = true);

    /// Release the reserved VA arena (primarily for unit tests).
    void release();

    bool isReserved() const noexcept { return reserved_; }
    uint64_t base() const noexcept { return base_; }
    uint64_t driverBase() const noexcept { return base_ + kDriverOffset; }
    uint64_t libcppBase() const noexcept { return base_ + kLibcppOffset; }
    uint64_t pltBase() const noexcept { return base_ + kPltStackOffset; }
    uint64_t heapBase() const noexcept { return base_ + kHeapOffset; }
    int64_t relocationDelta() const noexcept {
        return static_cast<int64_t>(base_) - static_cast<int64_t>(mali_bionic::mem::kGuestDriverBase);
    }

    bool isGuestPtr(uint64_t addr) const noexcept {
        return reserved_ && (addr >= base_) && ((addr - base_) < kArenaSize);
    }

private:
    mutable std::mutex mu_;
    uint64_t base_ = 0;
    bool reserved_ = false;
};

} // namespace mali_bionic

#endif // MALI_BIONIC_RUNTIME_GUEST_VA_ARENA_HPP
