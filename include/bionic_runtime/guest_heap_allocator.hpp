#pragma once

#include <algorithm>
#include <cstdint>
#include "guest_memory_map.h"
#include <cstdio>
#include <cstring>
#include <mutex>
#include <sys/mman.h>
#include <vector>

// Segregated free-list + multi-slab guest heap allocator.
// Replaces the fixed 256MB bump allocator so freed guest blocks are actually
// reused and additional slabs are mapped on demand when the working set grows.
class GuestHeapAllocator {
public:
    static constexpr uint64_t kMagicLive    = 0x4748454150414C4CULL; // "GHEAPALL"
    static constexpr uint64_t kMagicFree    = 0x4748454150465245ULL; // "GHEAPFRE"
    static constexpr uint64_t kMagicAligned = 0x4748454150414C47ULL; // "GHEAPALG"

    static constexpr uint64_t kDefaultBaseAddr = mali_bionic::mem::kGuestHeapBase;
    static constexpr size_t   kDefaultSlabSize = 0x10000000ULL; // 256 MiB
    static constexpr size_t   kMinBlockSize    = 32;
    static constexpr size_t   kMinBucketShift  = 5;  // 2^5 = 32 B
    static constexpr size_t   kMaxBucketShift  = 24; // 2^24 = 16 MiB
    static constexpr size_t   kNumBuckets      = (kMaxBucketShift - kMinBucketShift) + 1;

    struct alignas(16) BlockHeader {
        uint64_t     magic;
        size_t       block_size; // usable payload capacity in bytes
        size_t       user_size;  // exact requested size (for realloc)
        uint64_t     raw_base;   // non-zero only for over-aligned redirect headers
    };
    static_assert(sizeof(BlockHeader) == 32, "BlockHeader must be 32 bytes (16-byte aligned)");

    struct FreeNode {
        FreeNode* next;
    };

    struct Slab {
        uint8_t* base;
        size_t   size;
        size_t   cursor;
        bool     dedicated; // true for >16 MiB single-block slabs (munmap on free)
    };

    static GuestHeapAllocator& global() {
        static GuestHeapAllocator* s_heap = []() {
            auto* h = new GuestHeapAllocator();
            (void)h->init(kDefaultBaseAddr, kDefaultSlabSize);
            return h;
        }();
        return *s_heap;
    }

    bool init(uint64_t preferred_base = kDefaultBaseAddr, size_t initial_slab_size = kDefaultSlabSize) {
        std::lock_guard<std::mutex> lk(mtx_);
        if (!slabs_.empty()) return true;
        next_hint_addr_ = preferred_base;
        return addSlabLocked(initial_slab_size, /*dedicated=*/false) != nullptr;
    }

    uint64_t baseAddr() const {
        std::lock_guard<std::mutex> lk(mtx_);
        return slabs_.empty() ? 0ULL : reinterpret_cast<uint64_t>(slabs_[0].base);
    }

    bool owns(uint64_t addr) const {
        if (addr < 0x10000ULL) return false;
        std::lock_guard<std::mutex> lk(mtx_);
        return ownsLocked(addr);
    }

    uint64_t alloc(size_t size, size_t align = 16) {
        if (size == 0) size = 1;
        if (align < 16) align = 16;
        // Round align up to a power of 2 if needed.
        if ((align & (align - 1)) != 0) {
            size_t p = 16;
            while (p < align && p < (1ULL << 30)) p <<= 1;
            align = p;
        }

        std::lock_guard<std::mutex> lk(mtx_);
        if (slabs_.empty()) {
            if (!addSlabLocked(kDefaultSlabSize, /*dedicated=*/false)) return 0;
        }

        if (align > 16) {
            size_t padded = size + align + sizeof(BlockHeader);
            uint64_t raw_payload = allocStandardLocked(padded);
            if (!raw_payload) return 0;
            uint64_t raw_hdr_addr = raw_payload - sizeof(BlockHeader);
            uint64_t aligned_user = (raw_payload + sizeof(BlockHeader) + align - 1) & ~(align - 1);
            auto* redir = reinterpret_cast<BlockHeader*>(aligned_user - sizeof(BlockHeader));
            redir->magic = kMagicAligned;
            redir->block_size = (raw_payload + reinterpret_cast<BlockHeader*>(raw_hdr_addr)->block_size) - aligned_user;
            redir->user_size = size;
            redir->raw_base = raw_hdr_addr;
            return aligned_user;
        }

        return allocStandardLocked(size);
    }

    uint64_t calloc(size_t nmemb, size_t size) {
        if (nmemb != 0 && size > (SIZE_MAX / nmemb)) return 0;
        size_t total = nmemb * size;
        uint64_t p = alloc(total, 16);
        if (p && total > 0) {
            std::memset(reinterpret_cast<void*>(p), 0, total);
        }
        return p;
    }

    void free(uint64_t ptr) {
        if (!ptr) return;
        std::lock_guard<std::mutex> lk(mtx_);
        freeLocked(ptr);
    }

    uint64_t realloc(uint64_t old_ptr, size_t new_size) {
        if (!old_ptr) return alloc(new_size, 16);
        if (new_size == 0) {
            free(old_ptr);
            return 0;
        }

        std::lock_guard<std::mutex> lk(mtx_);
        if (!ownsLocked(old_ptr)) {
            // Pointer not from guest heap: allocate fresh without touching old_ptr.
            return allocStandardLocked(new_size);
        }

        auto* hdr = reinterpret_cast<BlockHeader*>(old_ptr - sizeof(BlockHeader));
        if (hdr->magic != kMagicLive && hdr->magic != kMagicAligned) {
            return allocStandardLocked(new_size);
        }
        if (new_size <= hdr->block_size) {
            hdr->user_size = new_size;
            return old_ptr;
        }
        size_t copy_sz = std::min(hdr->user_size, new_size);
        uint64_t new_p = allocStandardLocked(new_size);
        if (!new_p) return 0;
        if (copy_sz > 0) {
            std::memcpy(reinterpret_cast<void*>(new_p), reinterpret_cast<const void*>(old_ptr), copy_sz);
        }
        freeLocked(old_ptr);
        return new_p;
    }

    void getStats(size_t& live_bytes, size_t& total_mapped_bytes, size_t& slab_count,
                  size_t& alloc_count, size_t& reuse_count) const {
        std::lock_guard<std::mutex> lk(mtx_);
        live_bytes = live_bytes_;
        total_mapped_bytes = total_mapped_bytes_;
        slab_count = slabs_.size();
        alloc_count = alloc_count_;
        reuse_count = reuse_count_;
    }

private:
    static size_t sizeToBucket(size_t size, size_t& bucket_cap) {
        size_t clamped = std::max(size, kMinBlockSize);
        size_t shift = kMinBucketShift;
        size_t cap = 1ULL << shift;
        while (cap < clamped && shift < kMaxBucketShift) {
            shift++;
            cap <<= 1;
        }
        bucket_cap = cap;
        return shift - kMinBucketShift;
    }

    bool ownsLocked(uint64_t addr) const {
        for (const auto& s : slabs_) {
            uint64_t lo = reinterpret_cast<uint64_t>(s.base);
            if (addr >= lo + sizeof(BlockHeader) && addr < lo + s.size) {
                return true;
            }
        }
        return false;
    }

    Slab* addSlabLocked(size_t min_size, bool dedicated) {
        size_t map_size = dedicated ? ((min_size + 0xFFFULL) & ~0xFFFULL)
                                    : std::max<size_t>(kDefaultSlabSize, (min_size + 0xFFFFFULL) & ~0xFFFFFULL);
        void* mem = MAP_FAILED;
        if (next_hint_addr_ != 0) {
            mem = mmap(reinterpret_cast<void*>(next_hint_addr_), map_size,
                       PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
            if (mem == MAP_FAILED) {
                // Fallback to kernel-chosen address if hint is occupied.
                mem = mmap(reinterpret_cast<void*>(next_hint_addr_), map_size,
                           PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            }
        } else {
            mem = mmap(nullptr, map_size, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        }
        if (mem == MAP_FAILED) {
            std::fprintf(stderr, "[GUEST_HEAP] mmap failed for %zu-byte slab\n", map_size);
            return nullptr;
        }
        uint64_t mapped_end = reinterpret_cast<uint64_t>(mem) + map_size;
        if (mapped_end > next_hint_addr_) {
            next_hint_addr_ = (mapped_end + 0xFFFFFULL) & ~0xFFFFFULL;
        }
        slabs_.push_back(Slab{static_cast<uint8_t*>(mem), map_size, 0, dedicated});
        total_mapped_bytes_ += map_size;
        return &slabs_.back();
    }

    uint64_t allocStandardLocked(size_t size) {
        alloc_count_++;
        if (size > (1ULL << kMaxBucketShift)) {
            size_t total = sizeof(BlockHeader) + ((size + 15ULL) & ~15ULL);
            Slab* s = addSlabLocked(total, /*dedicated=*/true);
            if (!s) return 0;
            auto* hdr = reinterpret_cast<BlockHeader*>(s->base);
            hdr->magic = kMagicLive;
            hdr->block_size = s->size - sizeof(BlockHeader);
            hdr->user_size = size;
            hdr->raw_base = 0;
            s->cursor = s->size;
            live_bytes_ += hdr->block_size;
            return reinterpret_cast<uint64_t>(s->base + sizeof(BlockHeader));
        }

        size_t bucket_cap = 0;
        size_t bidx = sizeToBucket(size, bucket_cap);
        if (free_lists_[bidx] != nullptr) {
            FreeNode* node = free_lists_[bidx];
            free_lists_[bidx] = node->next;
            auto* hdr = reinterpret_cast<BlockHeader*>(
                reinterpret_cast<uint8_t*>(node) - sizeof(BlockHeader));
            hdr->magic = kMagicLive;
            hdr->user_size = size;
            hdr->raw_base = 0;
            live_bytes_ += hdr->block_size;
            reuse_count_++;
            return reinterpret_cast<uint64_t>(node);
        }

        size_t total = sizeof(BlockHeader) + bucket_cap;
        Slab* target = nullptr;
        for (auto it = slabs_.rbegin(); it != slabs_.rend(); ++it) {
            if (it->dedicated) continue;
            size_t aligned = (it->cursor + 15ULL) & ~15ULL;
            if (aligned + total <= it->size) {
                target = &(*it);
                break;
            }
        }
        if (!target) {
            target = addSlabLocked(total, /*dedicated=*/false);
            if (!target) return 0;
        }
        size_t aligned = (target->cursor + 15ULL) & ~15ULL;
        uint8_t* raw = target->base + aligned;
        target->cursor = aligned + total;
        auto* hdr = reinterpret_cast<BlockHeader*>(raw);
        hdr->magic = kMagicLive;
        hdr->block_size = bucket_cap;
        hdr->user_size = size;
        hdr->raw_base = 0;
        live_bytes_ += bucket_cap;
        return reinterpret_cast<uint64_t>(raw + sizeof(BlockHeader));
    }

    void freeLocked(uint64_t ptr) {
        if (!ownsLocked(ptr)) return;
        auto* hdr = reinterpret_cast<BlockHeader*>(ptr - sizeof(BlockHeader));
        if (hdr->magic == kMagicAligned && hdr->raw_base != 0) {
            uint64_t real_hdr_addr = hdr->raw_base;
            hdr->magic = kMagicFree;
            hdr->raw_base = 0;
            hdr = reinterpret_cast<BlockHeader*>(real_hdr_addr);
            ptr = real_hdr_addr + sizeof(BlockHeader);
        }
        if (hdr->magic != kMagicLive) return;
        hdr->magic = kMagicFree;
        if (live_bytes_ >= hdr->block_size) live_bytes_ -= hdr->block_size;

        if (hdr->block_size > (1ULL << kMaxBucketShift)) {
            uint8_t* slab_base = reinterpret_cast<uint8_t*>(hdr);
            for (size_t i = 0; i < slabs_.size(); ++i) {
                if (slabs_[i].dedicated && slabs_[i].base == slab_base) {
                    size_t sz = slabs_[i].size;
                    munmap(slabs_[i].base, sz);
                    if (total_mapped_bytes_ >= sz) total_mapped_bytes_ -= sz;
                    slabs_.erase(slabs_.begin() + static_cast<ptrdiff_t>(i));
                    return;
                }
            }
            return;
        }

        size_t bucket_cap = 0;
        size_t bidx = sizeToBucket(hdr->block_size, bucket_cap);
        auto* node = reinterpret_cast<FreeNode*>(ptr);
        node->next = free_lists_[bidx];
        free_lists_[bidx] = node;
    }

    mutable std::mutex mtx_;
    std::vector<Slab>  slabs_;
    FreeNode*          free_lists_[kNumBuckets]{};
    uint64_t           next_hint_addr_ = kDefaultBaseAddr;
    size_t             live_bytes_ = 0;
    size_t             total_mapped_bytes_ = 0;
    size_t             alloc_count_ = 0;
    size_t             reuse_count_ = 0;
};
