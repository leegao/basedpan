#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <unordered_map>
#include <vector>

namespace panthor2kbase {

/** Single GPU VA interval mapping inside a Panthor VM (drm_gpuvm equivalent). */
struct VaMapping {
  uint64_t va = 0;
  uint64_t size = 0;
  uint32_t bo_handle = 0;
  uint64_t bo_offset = 0;
  /** Non-zero when backed by a dedicated Kbase VA (e.g. KBASE_IOCTL_MEM_ALIAS). */
  uint64_t kbase_va_override = 0;
  uint32_t flags = 0;
};

/**
 * Pure GPU VA interval map and CPU mmap range tracker for `PanthorToKbaseAdapter`.
 *
 * Separates `drm_gpuvm`-equivalent interval splitting/merging and multi-interval
 * BO lookups (supporting 2x circular ringbuffer aliasing) from Kbase IOCTL
 * orchestration, and tracks adapter-owned CPU mmap ranges for safe `munmap()`
 * pass-through in `libpanthor_preload.so`.
 */
class VaMapper {
 public:
  void createVm(uint32_t vm_id);
  void destroyVm(uint32_t vm_id);

  /** Unmaps `[start, start + len)` from `vm_id`, splitting overlapping intervals. */
  void unmapRange(uint32_t vm_id, uint64_t start, uint64_t len,
                  std::vector<uint32_t> *out_removed_bos = nullptr);

  /** Inserts `[m.va, m.va + m.size)` into `vm_id` after splitting/removing overlaps. */
  void mapRange(uint32_t vm_id, const VaMapping &m);

  /** Looks up the interval containing `panthor_va` in `vm_id` (or across all VMs if `vm_id == 0`). */
  const VaMapping *findMapping(uint32_t vm_id, uint64_t panthor_va) const;

  /** Returns the number of active VA mappings referencing `bo_handle` across all VMs. */
  uint32_t countMappingsForBo(uint32_t bo_handle) const;

  /** Tracks a CPU virtual address range returned by `mmapDrm` so `munmap` only guards adapter VMAs. */
  void trackManagedCpuRange(void *addr, size_t len, uint32_t bo_handle);
  void untrackManagedCpuRange(void *addr);
  bool isManagedCpuAddr(void *addr, uint32_t *out_bo_handle = nullptr) const;
  size_t managedCpuRangeCount() const { return managed_cpu_ranges_.size(); }

 private:
  struct ManagedCpuRange {
    size_t len = 0;
    uint32_t bo_handle = 0;
  };

  std::unordered_map<uint32_t, std::map<uint64_t, VaMapping>> vm_maps_;
  std::map<uintptr_t, ManagedCpuRange> managed_cpu_ranges_;
};

}  // namespace panthor2kbase
