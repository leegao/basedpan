#pragma once

#include <sys/types.h>

#include <cstdint>
#include <condition_variable>
#include <map>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "mali_kbase_backend_abi.h"
#include "mali_kbase_uapi.h"
#include "panthor2kbase/kbase_version_profile.h"
#include "panthor2kbase/output_trace.h"
#include "panthor2kbase/va_mapper.h"
#include "panthor_drm.h"

namespace panthor2kbase {

constexpr int kAdapterVirtualFdBase = 30000;
constexpr uint64_t kAdapterMmapCookieBase = 0x200000000ULL;
constexpr uint32_t kRingBufSize = 64U * 1024U;
constexpr uint32_t kDrmRenderMajor = 226U;
constexpr uint32_t kDrmRenderMinor = 128U;
constexpr size_t kEventBoPages = 16U;
constexpr size_t kEventBoBytes = kEventBoPages * 4096U;

/* Husky mali_kbase_reg_track.h:96-112:
 *   EXEC_VA:       [2^47,         2^47 + 4 GiB)
 *   EXEC_FIXED_VA: [2^47 + 4 GiB, 2^47 + 8 GiB)
 *   FIXED_VA:      [2^47 + 8 GiB, 2^48) */
constexpr uint64_t kHuskyExecFixedVaBase = 0x800100000000ULL;
constexpr uint64_t kHuskyExecFixedVaEnd = 0x800200000000ULL;
constexpr uint64_t kHuskyFixedVaBase = 0x800200000000ULL;
constexpr uint64_t kHuskyFixedVaEnd = 0x1000000000000ULL;

/* Verified Kbase GET_GPUPROPS TLV property IDs (husky mali_kbase_ioctl.h:757-796). */
constexpr uint32_t kKbasePropRawShaderPresent = 25U;
constexpr uint32_t kKbasePropRawGpuId = 55U;
constexpr uint32_t kKbasePropRawCoherencyMode = 60U;
constexpr uint32_t kKbasePropCoherencyFeatures = 63U;

/**
 * Collision-free bump + coalescing free-list VA range allocator for Kbase
 * FIXED_VA_ZONE and EXEC_FIXED_VA_ZONE. Replaces modulo-4 GiB folding.
 */
class ZoneRangeAllocator {
 public:
  ZoneRangeAllocator() = default;
  ZoneRangeAllocator(uint64_t base, uint64_t end) { reset(base, end); }

  void reset(uint64_t base, uint64_t end) {
    base_ = base;
    end_ = end;
    free_ranges_.clear();
    if (end > base) {
      free_ranges_[base] = end - base;
    }
  }

  uint64_t allocate(uint64_t size, uint64_t align = 4096ULL) {
    if (size == 0ULL) return 0ULL;
    if (align < 4096ULL) align = 4096ULL;
    for (auto it = free_ranges_.begin(); it != free_ranges_.end(); ++it) {
      const uint64_t rstart = it->first;
      const uint64_t rend = rstart + it->second;
      const uint64_t aligned = (rstart + align - 1ULL) & ~(align - 1ULL);
      if (aligned >= rstart && aligned + size <= rend) {
        free_ranges_.erase(it);
        if (aligned > rstart) free_ranges_[rstart] = aligned - rstart;
        if (aligned + size < rend) free_ranges_[aligned + size] = rend - (aligned + size);
        return aligned;
      }
    }
    return 0ULL;
  }

  bool reserveExact(uint64_t addr, uint64_t size) {
    if (size == 0ULL || addr < base_ || addr + size > end_ || addr + size < addr) return false;
    auto it = free_ranges_.upper_bound(addr);
    if (it == free_ranges_.begin()) return false;
    --it;
    const uint64_t rstart = it->first;
    const uint64_t rend = rstart + it->second;
    if (addr < rstart || addr + size > rend) return false;
    free_ranges_.erase(it);
    if (addr > rstart) free_ranges_[rstart] = addr - rstart;
    if (addr + size < rend) free_ranges_[addr + size] = rend - (addr + size);
    return true;
  }

  void release(uint64_t addr, uint64_t size) {
    if (size == 0ULL || addr < base_ || addr + size > end_) return;
    uint64_t start = addr;
    uint64_t end = addr + size;
    auto it = free_ranges_.lower_bound(start);
    if (it != free_ranges_.begin()) {
      auto prev = std::prev(it);
      if (prev->first + prev->second == start) {
        start = prev->first;
        free_ranges_.erase(prev);
      }
    }
    while (it != free_ranges_.end() && it->first <= end) {
      end = std::max(end, it->first + it->second);
      it = free_ranges_.erase(it);
    }
    free_ranges_[start] = end - start;
  }

 private:
  uint64_t base_ = 0ULL;
  uint64_t end_ = 0ULL;
  std::map<uint64_t, uint64_t> free_ranges_;
};

struct AdapterBo {
  uint32_t gem_handle = 0;
  uint64_t size = 0;
  uint32_t flags = 0;
  uint64_t va_pages = 0;
  uint64_t committed_pages = 0;
  uint32_t owner_vm_id = 0;
  int kbase_mali_fd = -1;
  uint64_t kbase_cookie_or_va = 0;
  uint64_t kbase_gpu_va = 0;
  uint64_t mmap_cookie = 0;
  int staging_memfd = -1;
  ino_t staging_ino = 0;
  void *staging_cpu_ptr = nullptr;
  std::vector<uint8_t> staging_shadow;
  void *kbase_cpu_ptr = nullptr;
  void *cpu_ptr = nullptr;
  bool kbase_allocated = false;
  bool is_same_va = true;
  bool is_fixed_va = false;
  bool is_exec_fixed = false;
  bool is_growable = false;
  bool is_imported = false;
  uint64_t zone_alloc_va = 0;
  uint32_t vm_bind_count = 0;
};

struct AdapterVm {
  uint32_t id = 0;
  uint64_t user_va_range = 0;
  int vm_mali_fd = -1;
  bool owns_mali_fd = false;
  bool unusable = false;
  uint64_t event_bo_va = 0;
  uint8_t *event_bo_cpu = nullptr;
  ZoneRangeAllocator exec_fixed_alloc{kHuskyExecFixedVaBase, kHuskyExecFixedVaEnd};
  ZoneRangeAllocator fixed_va_alloc{kHuskyFixedVaBase, kHuskyFixedVaEnd};
};

struct AdapterSubqueue {
  uint32_t csi_index = 0;
  uint8_t kbase_group_handle = 0;
  uint64_t ring_gpu_va = 0;
  uint64_t *ring_cpu_ptr = nullptr;
  void *user_io_ptr = nullptr;
  uint64_t insert_offset = 0;
  uint64_t emitted_jobs = 0;
  uint64_t cached_subq_ctx_va = 0;
  uint64_t cached_subq_ctx_panthor_va = 0;
  uint64_t seqno_gpu_va = 0;
  volatile uint64_t *seqno_cpu_ptr = nullptr;
  bool syncobjs_redirected = false;
};

struct AdapterGroup {
  uint32_t group_handle = 0;
  uint8_t primary_kbase_group = 0;
  uint32_t vm_id = 0;
  int vm_mali_fd = -1;
  uint32_t queue_count = 0;
  uint64_t active_tiler_heap_va = 0;
  uint32_t fatal_state = 0;
  uint32_t fatal_queues = 0;
  std::vector<AdapterSubqueue> subqueues;
};

struct AdapterHeap {
  uint32_t handle = 0;
  uint32_t vm_id = 0;
  int vm_mali_fd = -1;
  uint64_t kbase_heap_va = 0;
  uint64_t first_chunk_va = 0;
};

struct AdapterSyncobj {
  uint32_t handle = 0;
  uint64_t value = 0;
  uint64_t submitted = 0;
  uint32_t dep_group = 0;
  std::vector<uint64_t> dep_subq_seqno;
};

/** Shared synchronized state accessed by VmManager, BoManager, SyncobjScheduler, and CsgManager. */
struct AdapterContext {
  TargetConfig cfg;
  const MaliKbaseBackendOps *kbase = nullptr;
  OutputTraceRecorder *trace_rec = nullptr;

  mutable std::mutex mu;
  std::condition_variable sync_cv;
  int mali_fd = -1;
  int next_vfd = kAdapterVirtualFdBase;
  std::unordered_set<int> virtual_fds;

  uint64_t total_kbase_ioctls = 0;
  uint64_t total_sync_upgrades = 0;
  uint64_t total_heap_rewrites = 0;
  uint64_t fixed_va_alloc_count = 0;
  uint64_t exec_fixed_bias_count = 0;
  uint64_t last_user_io_insert_offset = 0;
  uint64_t mem_alias_calls = 0;
  uint64_t mem_commit_calls = 0;
  uint64_t mem_import_calls = 0;
  uint64_t glb_iface_probed_count = 0;
  uint64_t timeinfo_probed_count = 0;
  uint64_t transitive_chunks_normalized = 0;

  uint32_t probed_gpu_id = 0xb8020000U;
  uint32_t probed_coherency_features = 0x00000001U;
  uint64_t probed_shader_present = 0x7fULL;

  void *user_mmio_page = nullptr;

  uint32_t next_vm_id = 1;
  uint32_t next_bo_handle = 1;
  uint32_t next_group_handle = 1;
  uint32_t next_heap_handle = 1;
  uint32_t next_syncobj_handle = 1;
  uint64_t next_mmap_cookie = kAdapterMmapCookieBase;
  uint64_t user_mmio_offset = DRM_PANTHOR_USER_MMIO_OFFSET;

  std::vector<uint64_t> pending_group_dep_seqno;
  uint32_t pending_dep_group_handle = 0;

  VaMapper va_mapper;
  std::unordered_map<uint32_t, AdapterVm> vms;
  std::unordered_map<uint32_t, AdapterBo> bos;
  std::unordered_map<uint64_t, uint32_t> cookie_to_bo;
  std::unordered_map<uint32_t, AdapterGroup> groups;
  std::unordered_map<uint32_t, AdapterHeap> heaps;
  std::unordered_map<uint32_t, AdapterSyncobj> syncobjs;

  int vmMaliFd(uint32_t vm_id) const {
    if (vm_id != 0U) {
      if (auto vit = vms.find(vm_id); vit != vms.end() && vit->second.vm_mali_fd >= 0) {
        return vit->second.vm_mali_fd;
      }
    }
    return mali_fd;
  }

  int kbaseIoctlOnFd(int fd, unsigned long req, void *arg) {
    if (!kbase || !kbase->ioctl_mali || fd < 0) {
      errno = ENODEV;
      return -1;
    }
    total_kbase_ioctls++;
    return kbase->ioctl_mali(fd, req, arg);
  }

  int kbaseIoctl(unsigned long req, void *arg) { return kbaseIoctlOnFd(mali_fd, req, arg); }
};

}  // namespace panthor2kbase
