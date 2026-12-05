#include "panthor2kbase/va_mapper.h"

#include <iterator>

namespace panthor2kbase {

void VaMapper::createVm(uint32_t vm_id) { vm_maps_[vm_id]; }

void VaMapper::destroyVm(uint32_t vm_id) { vm_maps_.erase(vm_id); }

void VaMapper::unmapRange(uint32_t vm_id, uint64_t start, uint64_t len,
                          std::vector<uint32_t> *out_removed_bos) {
  if (len == 0ULL) return;
  auto vit = vm_maps_.find(vm_id);
  if (vit == vm_maps_.end()) return;
  auto &mappings = vit->second;

  const uint64_t end = start + len;
  auto it = mappings.lower_bound(start);
  if (it != mappings.begin()) {
    auto prev = std::prev(it);
    if (prev->second.va + prev->second.size > start) it = prev;
  }
  while (it != mappings.end() && it->second.va < end) {
    VaMapping cur = it->second;
    const uint64_t cur_end = cur.va + cur.size;
    it = mappings.erase(it);
    if (out_removed_bos && cur.bo_handle != 0U) {
      out_removed_bos->push_back(cur.bo_handle);
    }
    if (cur.va < start) {
      VaMapping left = cur;
      left.size = start - cur.va;
      mappings[left.va] = left;
    }
    if (cur_end > end) {
      VaMapping right = cur;
      const uint64_t delta = end - cur.va;
      right.bo_offset += delta;
      if (right.kbase_va_override != 0ULL) right.kbase_va_override += delta;
      right.va = end;
      right.size = cur_end - end;
      mappings[right.va] = right;
    }
  }
}

void VaMapper::mapRange(uint32_t vm_id, const VaMapping &m) {
  if (m.size == 0ULL) return;
  unmapRange(vm_id, m.va, m.size, nullptr);
  vm_maps_[vm_id][m.va] = m;
}

const VaMapping *VaMapper::findMapping(uint32_t vm_id, uint64_t panthor_va) const {
  auto searchMap = [&](const std::map<uint64_t, VaMapping> &maps) -> const VaMapping * {
    auto it = maps.upper_bound(panthor_va);
    if (it == maps.begin()) return nullptr;
    --it;
    const auto &m = it->second;
    if (panthor_va >= m.va && panthor_va < m.va + m.size) return &m;
    return nullptr;
  };

  if (vm_id != 0U) {
    auto vit = vm_maps_.find(vm_id);
    if (vit == vm_maps_.end()) return nullptr;
    return searchMap(vit->second);
  }
  for (const auto &kv : vm_maps_) {
    if (const VaMapping *m = searchMap(kv.second)) return m;
  }
  return nullptr;
}

uint32_t VaMapper::countMappingsForBo(uint32_t bo_handle) const {
  uint32_t count = 0U;
  for (const auto &kv : vm_maps_) {
    for (const auto &mkv : kv.second) {
      if (mkv.second.bo_handle == bo_handle) ++count;
    }
  }
  return count;
}

void VaMapper::trackManagedCpuRange(void *addr, size_t len, uint32_t bo_handle) {
  if (!addr || len == 0U) return;
  managed_cpu_ranges_[reinterpret_cast<uintptr_t>(addr)] = ManagedCpuRange{len, bo_handle};
}

void VaMapper::untrackManagedCpuRange(void *addr) {
  if (!addr) return;
  managed_cpu_ranges_.erase(reinterpret_cast<uintptr_t>(addr));
}

bool VaMapper::isManagedCpuAddr(void *addr, uint32_t *out_bo_handle) const {
  if (!addr) return false;
  const uintptr_t p = reinterpret_cast<uintptr_t>(addr);
  auto it = managed_cpu_ranges_.upper_bound(p);
  if (it == managed_cpu_ranges_.begin()) return false;
  --it;
  if (p >= it->first && p < it->first + it->second.len) {
    if (out_bo_handle) *out_bo_handle = it->second.bo_handle;
    return true;
  }
  return false;
}

}  // namespace panthor2kbase
