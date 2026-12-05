#include "bo_manager.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <vector>

namespace panthor2kbase {

void BoManager::cleanupAllBosLocked() {
  for (auto &kv : ctx_.bos) {
    if (kv.second.staging_cpu_ptr) ::munmap(kv.second.staging_cpu_ptr, kv.second.size);
    if (kv.second.staging_memfd >= 0) ::close(kv.second.staging_memfd);
  }
  ctx_.bos.clear();
  ctx_.cookie_to_bo.clear();
}

uint64_t BoManager::translatePanthorVaToKbaseVa(uint32_t vm_id, uint64_t panthor_va) const {
  if (const VaMapping *m = ctx_.va_mapper.findMapping(vm_id, panthor_va)) {
    const uint64_t within = panthor_va - m->va;
    if (m->kbase_va_override != 0ULL) {
      return m->kbase_va_override + within;
    }
    if (auto bit = ctx_.bos.find(m->bo_handle);
        bit != ctx_.bos.end() && bit->second.kbase_allocated) {
      return bit->second.kbase_gpu_va + m->bo_offset + within;
    }
  }
  return panthor_va;
}

void *BoManager::resolvePanthorVaCpu(uint32_t vm_id, uint64_t panthor_va, size_t len) {
  if (const VaMapping *m = ctx_.va_mapper.findMapping(vm_id, panthor_va)) {
    auto bit = ctx_.bos.find(m->bo_handle);
    if (bit != ctx_.bos.end()) {
      const uint64_t off = m->bo_offset + (panthor_va - m->va);
      void *base = bit->second.kbase_cpu_ptr ? bit->second.kbase_cpu_ptr : bit->second.cpu_ptr;
      if (base && off + len <= bit->second.size) {
        return static_cast<uint8_t *>(base) + off;
      }
    }
  }
  return nullptr;
}

void BoManager::syncBoStagingToKbase(AdapterBo &b) {
  if (!b.staging_cpu_ptr || !b.kbase_cpu_ptr || b.staging_cpu_ptr == b.kbase_cpu_ptr) return;
  const auto *src = static_cast<const uint8_t *>(b.staging_cpu_ptr);
  auto *dst = static_cast<uint8_t *>(b.kbase_cpu_ptr);
  if (b.staging_shadow.size() != b.size) {
    b.staging_shadow.assign(src, src + b.size);
    std::memcpy(dst, src, b.size);
    return;
  }
  uint8_t *sh = b.staging_shadow.data();
  const size_t n64 = b.size / 8U;
  const auto *src64 = reinterpret_cast<const uint64_t *>(src);
  auto *dst64 = reinterpret_cast<uint64_t *>(dst);
  auto *sh64 = reinterpret_cast<uint64_t *>(sh);
  for (size_t i = 0; i < n64; ++i) {
    if (src64[i] != sh64[i]) {
      dst64[i] = src64[i];
      sh64[i] = src64[i];
    }
  }
}

void BoManager::syncAllStagingToKbase() {
  for (auto &kv : ctx_.bos) {
    syncBoStagingToKbase(kv.second);
  }
}

void BoManager::syncBoKbaseToStaging(AdapterBo &b) {
  /* V3-06: Propagate GPU-written 8-byte words from kbase_cpu_ptr back into
   * staging_cpu_ptr (updating staging_shadow) so CPU readbacks on pre-bind-mmapped
   * BOs observe GPU writes without needing MAP_FIXED. */
  if (!b.staging_cpu_ptr || !b.kbase_cpu_ptr || b.staging_cpu_ptr == b.kbase_cpu_ptr) return;
  auto *stg = static_cast<uint8_t *>(b.staging_cpu_ptr);
  const auto *kb = static_cast<const uint8_t *>(b.kbase_cpu_ptr);
  if (b.staging_shadow.size() != b.size) {
    b.staging_shadow.assign(kb, kb + b.size);
    std::memcpy(stg, kb, b.size);
    return;
  }
  uint8_t *sh = b.staging_shadow.data();
  const size_t n64 = b.size / 8U;
  auto *stg64 = reinterpret_cast<uint64_t *>(stg);
  const auto *kb64 = reinterpret_cast<const uint64_t *>(kb);
  auto *sh64 = reinterpret_cast<uint64_t *>(sh);
  for (size_t i = 0; i < n64; ++i) {
    if (kb64[i] != sh64[i]) {
      stg64[i] = kb64[i];
      sh64[i] = kb64[i];
    }
  }
}

void BoManager::syncAllKbaseToStaging() {
  for (auto &kv : ctx_.bos) {
    syncBoKbaseToStaging(kv.second);
  }
}

int BoManager::ensureStagingMapping(AdapterBo &bo) {
  if (bo.staging_cpu_ptr) return 0;
  int mfd = ::memfd_create("panthor_adapter_bo", MFD_CLOEXEC);
  void *mem = MAP_FAILED;
  ino_t ino = 0;
  if (mfd >= 0 && ::ftruncate(mfd, static_cast<off_t>(bo.size)) == 0) {
    struct stat st{};
    if (::fstat(mfd, &st) == 0) ino = st.st_ino;
    mem = ::mmap(nullptr, bo.size, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
  }
  if (mem == MAP_FAILED) {
    if (mfd >= 0) {
      ::close(mfd);
      mfd = -1;
    }
    mem = ::mmap(nullptr, bo.size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  }
  if (mem == MAP_FAILED) return -ENOMEM;
  bo.staging_memfd = mfd;
  bo.staging_ino = ino;
  bo.staging_cpu_ptr = mem;
  if (!bo.cpu_ptr) {
    bo.cpu_ptr = mem;
    ctx_.va_mapper.trackManagedCpuRange(mem, bo.size, bo.gem_handle);
  }
  return 0;
}

int BoManager::ensureBoCommittedLocked(AdapterBo &bo) {
  if (!bo.kbase_allocated || !bo.is_growable || bo.committed_pages >= bo.va_pages) {
    return 0;
  }
  struct kbase_ioctl_mem_commit mc{};
  mc.gpu_addr = bo.kbase_gpu_va;
  mc.pages = bo.va_pages;
  int target_fd = (bo.kbase_mali_fd >= 0) ? bo.kbase_mali_fd : ctx_.mali_fd;
  int rc = ctx_.kbaseIoctlOnFd(target_fd, KBASE_IOCTL_MEM_COMMIT, &mc);
  ctx_.mem_commit_calls++;
  if (rc == 0) {
    bo.committed_pages = bo.va_pages;
  }
  return rc;
}

int BoManager::materializeKbaseBoLocked(uint32_t vm_id, AdapterBo &bo, uint64_t panthor_va,
                                        uint32_t bind_flags) {
  if (bo.kbase_allocated) return 0;
  const int target_fd = ctx_.vmMaliFd(vm_id);
  auto vit = ctx_.vms.find(vm_id);
  const bool is_noexec = (bind_flags & DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC) != 0U;
  const bool is_uncached = (bind_flags & DRM_PANTHOR_VM_BIND_OP_MAP_UNCACHED) != 0U;

  uint64_t kflags = BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_CPU_WR | BASE_MEM_PROT_GPU_RD |
                    BASE_MEM_COHERENT_LOCAL;
  if (is_noexec && !(bind_flags & DRM_PANTHOR_VM_BIND_OP_MAP_READONLY)) {
    kflags |= BASE_MEM_PROT_GPU_WR;
  }
  if (is_uncached) kflags |= BASE_MEM_UNCACHED_GPU;

  uint64_t out_va = 0;
  uint64_t zone_va = 0;

  if (!is_noexec) {
    /* V3-07: Collision-free EXEC_FIXED_VA_ZONE [2^47 + 4 GiB, 2^47 + 8 GiB) allocator. */
    kflags |= BASE_MEM_PROT_GPU_EX;
    if (ctx_.cfg.supportsFixedVa()) {
      if (vit != ctx_.vms.end()) {
        zone_va = vit->second.exec_fixed_alloc.allocate(bo.size);
      }
      if (zone_va != 0ULL) {
        union kbase_ioctl_mem_alloc_ex ma{};
        ma.in.va_pages = bo.va_pages;
        ma.in.commit_pages = bo.committed_pages;
        ma.in.flags = kflags | BASE_MEM_FIXED;
        ma.in.fixed_address = zone_va;
        if (ctx_.kbaseIoctlOnFd(target_fd, KBASE_IOCTL_MEM_ALLOC_EX, &ma) == 0) {
          out_va = ma.out.gpu_va;
          bo.is_same_va = false;
          bo.is_exec_fixed = true;
          bo.zone_alloc_va = zone_va;
          ctx_.exec_fixed_bias_count++;
        } else {
          if (vit != ctx_.vms.end()) vit->second.exec_fixed_alloc.release(zone_va, bo.size);
          zone_va = 0ULL;
        }
      }
    }
    if (out_va == 0) {
      union kbase_ioctl_mem_alloc ma{};
      ma.in.va_pages = bo.va_pages;
      ma.in.commit_pages = bo.committed_pages;
      ma.in.flags = kflags;
      if (ctx_.kbaseIoctlOnFd(target_fd, KBASE_IOCTL_MEM_ALLOC, &ma) != 0) return -ENOMEM;
      out_va = ma.out.gpu_va;
      bo.is_same_va = false;
    }
  } else {
    /* V3-01: On UK >= 1.9, route NOEXEC BOs into FIXED_VA_ZONE [2^47 + 8 GiB, 2^48)
     * via MEM_ALLOC_EX(BASE_MEM_FIXED) with ZERO MAP_FIXED calls on /dev/mali0. */
    if (ctx_.cfg.supportsFixedVa() && vit != ctx_.vms.end()) {
      if (panthor_va >= kHuskyFixedVaBase && panthor_va + bo.size <= kHuskyFixedVaEnd &&
          vit->second.fixed_va_alloc.reserveExact(panthor_va, bo.size)) {
        zone_va = panthor_va;
      } else {
        zone_va = vit->second.fixed_va_alloc.allocate(bo.size);
      }
      if (zone_va != 0ULL) {
        union kbase_ioctl_mem_alloc_ex ma{};
        ma.in.va_pages = bo.va_pages;
        ma.in.commit_pages = bo.committed_pages;
        ma.in.flags = kflags | BASE_MEM_FIXED;
        ma.in.fixed_address = zone_va;
        if (ctx_.kbaseIoctlOnFd(target_fd, KBASE_IOCTL_MEM_ALLOC_EX, &ma) == 0) {
          out_va = ma.out.gpu_va;
          bo.is_same_va = false;
          bo.is_fixed_va = true;
          bo.zone_alloc_va = zone_va;
          ctx_.fixed_va_alloc_count++;
        } else {
          vit->second.fixed_va_alloc.release(zone_va, bo.size);
          zone_va = 0ULL;
        }
      }
    }
    if (out_va == 0) {
      union kbase_ioctl_mem_alloc ma{};
      ma.in.va_pages = bo.va_pages;
      ma.in.commit_pages = bo.committed_pages;
      ma.in.flags = kflags | BASE_MEM_SAME_VA;
      if (ctx_.kbaseIoctlOnFd(target_fd, KBASE_IOCTL_MEM_ALLOC, &ma) != 0) return -ENOMEM;
      out_va = ma.out.gpu_va;
      bo.is_same_va = true;
    }
  }

  /* V3-01: Strictly pass addr=nullptr and flags=MAP_SHARED (NEVER MAP_FIXED) to mmap_mali,
   * matching husky mali_kbase_mmap.c:449-450. */
  void *kcpu = ctx_.kbase->mmap_mali(nullptr, bo.size, PROT_READ | PROT_WRITE, MAP_SHARED,
                                     target_fd, static_cast<int64_t>(out_va));
  if (kcpu == MAP_FAILED || !kcpu) {
    /* Clean fallback if an emulator stub cannot mmap BASE_MEM_FIXED cookies directly. */
    if (zone_va != 0ULL && vit != ctx_.vms.end()) {
      if (bo.is_exec_fixed) vit->second.exec_fixed_alloc.release(zone_va, bo.size);
      if (bo.is_fixed_va) vit->second.fixed_va_alloc.release(zone_va, bo.size);
      bo.zone_alloc_va = 0ULL;
      bo.is_exec_fixed = false;
      bo.is_fixed_va = false;
    }
    union kbase_ioctl_mem_alloc ma{};
    ma.in.va_pages = bo.va_pages;
    ma.in.commit_pages = bo.committed_pages;
    ma.in.flags = BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_CPU_WR | BASE_MEM_PROT_GPU_RD |
                  BASE_MEM_PROT_GPU_WR | BASE_MEM_SAME_VA | BASE_MEM_COHERENT_LOCAL;
    if (ctx_.kbaseIoctlOnFd(target_fd, KBASE_IOCTL_MEM_ALLOC, &ma) != 0) return -ENOMEM;
    out_va = ma.out.gpu_va;
    bo.is_same_va = true;
    kcpu = ctx_.kbase->mmap_mali(nullptr, bo.size, PROT_READ | PROT_WRITE, MAP_SHARED, target_fd,
                                 static_cast<int64_t>(out_va));
    if (kcpu == MAP_FAILED || !kcpu) return -ENOMEM;
  }

  bo.owner_vm_id = vm_id;
  bo.kbase_mali_fd = target_fd;
  bo.kbase_cookie_or_va = out_va;
  bo.kbase_gpu_va = (out_va >= 0x10000000ULL) ? out_va : reinterpret_cast<uintptr_t>(kcpu);
  bo.kbase_cpu_ptr = kcpu;
  bo.kbase_allocated = true;
  ctx_.va_mapper.trackManagedCpuRange(kcpu, bo.size, bo.gem_handle);
  if (bo.staging_cpu_ptr) {
    const auto *src = static_cast<const uint8_t *>(bo.staging_cpu_ptr);
    bo.staging_shadow.assign(src, src + bo.size);
    std::memcpy(kcpu, src, bo.size);
  } else {
    bo.cpu_ptr = kcpu;
  }
  return 0;
}

uint64_t BoManager::tryBindCircularAliasLocked(uint32_t vm_id, AdapterBo &bo, uint64_t size) {
  ensureBoCommittedLocked(bo);
  const uint64_t pages = size >> 12;
  if (pages == 0ULL) return 0ULL;
  const int target_fd = ctx_.vmMaliFd(vm_id);
  struct base_mem_aliasing_info ai[2] = {
      {bo.kbase_gpu_va, 0ULL, pages},
      {bo.kbase_gpu_va, 0ULL, pages},
  };
  union kbase_ioctl_mem_alias ma{};
  ma.in.flags = BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_CPU_WR | BASE_MEM_PROT_GPU_RD |
                BASE_MEM_PROT_GPU_WR | BASE_MEM_SAME_VA | BASE_MEM_COHERENT_LOCAL;
  ma.in.stride = pages;
  ma.in.nents = 2ULL;
  ma.in.aliasing_info = reinterpret_cast<uintptr_t>(ai);
  ctx_.mem_alias_calls++;
  if (ctx_.kbaseIoctlOnFd(target_fd, KBASE_IOCTL_MEM_ALIAS, &ma) != 0) {
    return 0ULL;
  }
  /* V3-01: Strictly nullptr + MAP_SHARED (zero MAP_FIXED). */
  void *p = ctx_.kbase->mmap_mali(nullptr, 2ULL * size, PROT_READ | PROT_WRITE, MAP_SHARED,
                                  target_fd, static_cast<int64_t>(ma.out.gpu_va));
  if (p == MAP_FAILED || !p) return 0ULL;
  ctx_.va_mapper.trackManagedCpuRange(p, 2ULL * size, bo.gem_handle);
  return (ma.out.gpu_va >= 0x10000000ULL) ? ma.out.gpu_va : reinterpret_cast<uintptr_t>(p);
}

int BoManager::registerDeferredBo(void *req) {
  auto *bc = static_cast<struct drm_panthor_bo_create *>(req);
  if ((bc->flags & DRM_PANTHOR_BO_NO_MMAP) && (bc->flags & DRM_PANTHOR_BO_WB_MMAP)) {
    return -EINVAL;
  }
  uint64_t aligned = (bc->size + 4095ULL) & ~4095ULL;
  if (aligned == 0) aligned = 4096ULL;

  const uint32_t h = ctx_.next_bo_handle++;
  const uint64_t cookie = ctx_.next_mmap_cookie;
  ctx_.next_mmap_cookie += aligned + 4096ULL;

  AdapterBo bo{};
  bo.gem_handle = h;
  bo.size = aligned;
  bo.flags = bc->flags;
  bo.va_pages = aligned >> 12;
  bo.committed_pages = aligned >> 12;
  bo.mmap_cookie = cookie;
  ctx_.bos[h] = bo;
  ctx_.cookie_to_bo[cookie] = h;
  bc->handle = h;
  bc->size = aligned;
  return 0;
}

int BoManager::ensureBoCommittedIoctl(void *req) {
  auto *mo = static_cast<struct drm_panthor_bo_mmap_offset *>(req);
  auto it = ctx_.bos.find(mo->handle);
  if (it == ctx_.bos.end()) return -ENOENT;
  return ensureBoCommittedLocked(it->second);
}

int BoManager::assignMmapCookie(void *req) {
  auto *mo = static_cast<struct drm_panthor_bo_mmap_offset *>(req);
  auto it = ctx_.bos.find(mo->handle);
  if (it == ctx_.bos.end()) return -ENOENT;
  if (it->second.flags & DRM_PANTHOR_BO_NO_MMAP) {
    return -EPERM;
  }
  mo->offset = it->second.mmap_cookie;
  return 0;
}

int BoManager::vmBind(void *req) {
  auto *vb = static_cast<struct drm_panthor_vm_bind *>(req);
  auto vit = ctx_.vms.find(vb->vm_id);
  if (vit == ctx_.vms.end()) return -EINVAL;
  const bool is_async = (vb->flags & DRM_PANTHOR_VM_BIND_ASYNC) != 0U;
  const auto *ops = reinterpret_cast<const struct drm_panthor_vm_bind_op *>(
      static_cast<uintptr_t>(vb->ops.array));

  for (uint32_t i = 0; i < vb->ops.count; ++i) {
    const uint32_t op_type = ops[i].flags & DRM_PANTHOR_VM_BIND_OP_TYPE_MASK;
    if (!is_async &&
        (ops[i].syncs.count > 0U || op_type == DRM_PANTHOR_VM_BIND_OP_TYPE_SYNC_ONLY)) {
      return -EINVAL;
    }
    if (op_type == DRM_PANTHOR_VM_BIND_OP_TYPE_MAP &&
        (ops[i].flags & DRM_PANTHOR_VM_BIND_OP_MAP_SPARSE)) {
      if (ops[i].bo_handle != 0U || ops[i].bo_offset != 0ULL ||
          !(ops[i].flags & DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC)) {
        return -EINVAL;
      }
    }
  }

  for (uint32_t i = 0; i < vb->ops.count; ++i) {
    const uint32_t op_type = ops[i].flags & DRM_PANTHOR_VM_BIND_OP_TYPE_MASK;

    if (op_type == DRM_PANTHOR_VM_BIND_OP_TYPE_MAP &&
        !(ops[i].flags & DRM_PANTHOR_VM_BIND_OP_MAP_SPARSE) && i + 1U < vb->ops.count) {
      const uint32_t next_type = ops[i + 1U].flags & DRM_PANTHOR_VM_BIND_OP_TYPE_MASK;
      if (next_type == DRM_PANTHOR_VM_BIND_OP_TYPE_MAP &&
          !(ops[i + 1U].flags & DRM_PANTHOR_VM_BIND_OP_MAP_SPARSE) &&
          ops[i].bo_handle != 0U && ops[i].bo_handle == ops[i + 1U].bo_handle &&
          ops[i].bo_offset == 0ULL && ops[i + 1U].bo_offset == 0ULL &&
          ops[i].size == ops[i + 1U].size && ops[i + 1U].va == ops[i].va + ops[i].size) {
        auto bit = ctx_.bos.find(ops[i].bo_handle);
        if (bit != ctx_.bos.end()) {
          int rc = materializeKbaseBoLocked(vb->vm_id, bit->second, ops[i].va, ops[i].flags);
          if (rc != 0) return rc;
          uint64_t alias_va = tryBindCircularAliasLocked(vb->vm_id, bit->second, ops[i].size);
          VaMapping m0{ops[i].va, ops[i].size, ops[i].bo_handle, 0ULL, alias_va, ops[i].flags};
          VaMapping m1{ops[i + 1U].va, ops[i + 1U].size, ops[i + 1U].bo_handle, 0ULL,
                       alias_va ? (alias_va + ops[i].size) : 0ULL, ops[i + 1U].flags};
          ctx_.va_mapper.mapRange(vb->vm_id, m0);
          ctx_.va_mapper.mapRange(vb->vm_id, m1);
          bit->second.vm_bind_count = ctx_.va_mapper.countMappingsForBo(bit->first);
          if (ctx_.trace_rec) {
            uint64_t rec_va = alias_va ? alias_va : bit->second.kbase_gpu_va;
            OutputVaBindingRecord br0{ops[i].bo_handle, rec_va, ops[i].size, ops[i].flags};
            output_trace_record_va_binding(ctx_.trace_rec, &br0);
            OutputVaBindingRecord br1{ops[i].bo_handle,
                                      alias_va ? (alias_va + ops[i].size) : bit->second.kbase_gpu_va,
                                      ops[i + 1U].size, ops[i + 1U].flags};
            output_trace_record_va_binding(ctx_.trace_rec, &br1);
          }
          for (uint32_t pair_idx = i; pair_idx <= i + 1U; ++pair_idx) {
            const auto *sops = reinterpret_cast<const struct drm_panthor_sync_op *>(
                static_cast<uintptr_t>(ops[pair_idx].syncs.array));
            for (uint32_t s = 0; s < ops[pair_idx].syncs.count; ++s) {
              if (sops[s].flags & DRM_PANTHOR_SYNC_OP_SIGNAL) {
                if (auto sit = ctx_.syncobjs.find(sops[s].handle); sit != ctx_.syncobjs.end()) {
                  uint64_t tv = sops[s].timeline_value ? sops[s].timeline_value : 1ULL;
                  sit->second.value = std::max(sit->second.value, tv);
                  sit->second.submitted = std::max(sit->second.submitted, tv);
                }
              }
            }
          }
          ++i;
          continue;
        }
      }
    }

    if (op_type == DRM_PANTHOR_VM_BIND_OP_TYPE_MAP) {
      VaMapping m{ops[i].va, ops[i].size, ops[i].bo_handle, ops[i].bo_offset, 0ULL, ops[i].flags};
      ctx_.va_mapper.mapRange(vb->vm_id, m);
      if (!(ops[i].flags & DRM_PANTHOR_VM_BIND_OP_MAP_SPARSE)) {
        auto it = ctx_.bos.find(ops[i].bo_handle);
        if (it != ctx_.bos.end()) {
          int rc = materializeKbaseBoLocked(vb->vm_id, it->second, ops[i].va, ops[i].flags);
          if (rc != 0) return rc;
          it->second.vm_bind_count = ctx_.va_mapper.countMappingsForBo(it->first);
          if (ctx_.trace_rec) {
            OutputVaBindingRecord br{ops[i].bo_handle, it->second.kbase_gpu_va, ops[i].size,
                                     ops[i].flags};
            output_trace_record_va_binding(ctx_.trace_rec, &br);
          }
        }
      }
    } else if (op_type == DRM_PANTHOR_VM_BIND_OP_TYPE_UNMAP) {
      std::vector<uint32_t> touched_bos;
      ctx_.va_mapper.unmapRange(vb->vm_id, ops[i].va, ops[i].size, &touched_bos);
      for (uint32_t bh : touched_bos) {
        if (auto bit = ctx_.bos.find(bh); bit != ctx_.bos.end()) {
          bit->second.vm_bind_count = ctx_.va_mapper.countMappingsForBo(bh);
        }
      }
    }

    const auto *sops = reinterpret_cast<const struct drm_panthor_sync_op *>(
        static_cast<uintptr_t>(ops[i].syncs.array));
    for (uint32_t s = 0; s < ops[i].syncs.count; ++s) {
      if (sops[s].flags & DRM_PANTHOR_SYNC_OP_SIGNAL) {
        if (auto sit = ctx_.syncobjs.find(sops[s].handle); sit != ctx_.syncobjs.end()) {
          uint64_t tv = sops[s].timeline_value ? sops[s].timeline_value : 1ULL;
          sit->second.value = std::max(sit->second.value, tv);
          sit->second.submitted = std::max(sit->second.submitted, tv);
        }
      }
    }
  }
  ctx_.sync_cv.notify_all();
  return 0;
}

int BoManager::syncBos(void *req) {
  /* V3-04: husky mali_kbase_mem.c:942-968 switch(sset->type) accepts ONLY
   * BASE_SYNCSET_OP_MSYNC (1) and BASE_SYNCSET_OP_CSYNC (2), NEVER 3. */
  auto *bs = static_cast<struct drm_panthor_bo_sync *>(req);
  const auto *ops = reinterpret_cast<const struct drm_panthor_bo_sync_op *>(
      static_cast<uintptr_t>(bs->ops.array));
  for (uint32_t i = 0; i < bs->ops.count; ++i) {
    auto it = ctx_.bos.find(ops[i].handle);
    if (it == ctx_.bos.end()) return -ENOENT;
    auto &bo = it->second;
    if (!bo.kbase_allocated || !bo.kbase_cpu_ptr) continue;
    const int target_fd = (bo.kbase_mali_fd >= 0) ? bo.kbase_mali_fd : ctx_.mali_fd;

    struct kbase_ioctl_mem_sync ms{};
    ms.handle = bo.kbase_gpu_va;
    ms.user_addr = reinterpret_cast<uintptr_t>(bo.kbase_cpu_ptr) + ops[i].offset;
    ms.size = ops[i].size;

    if (ops[i].type == DRM_PANTHOR_BO_SYNC_CPU_CACHE_FLUSH) {
      syncBoStagingToKbase(bo);
      ms.type = 1U; /* BASE_SYNCSET_OP_MSYNC */
      if (ctx_.kbaseIoctlOnFd(target_fd, KBASE_IOCTL_MEM_SYNC, &ms) != 0) {
        return errno ? -errno : -EINVAL;
      }
    } else if (ops[i].type == DRM_PANTHOR_BO_SYNC_CPU_CACHE_FLUSH_AND_INVALIDATE) {
      syncBoStagingToKbase(bo);
      ms.type = 1U; /* BASE_SYNCSET_OP_MSYNC */
      if (ctx_.kbaseIoctlOnFd(target_fd, KBASE_IOCTL_MEM_SYNC, &ms) != 0) {
        return errno ? -errno : -EINVAL;
      }
      ms.type = 2U; /* BASE_SYNCSET_OP_CSYNC */
      if (ctx_.kbaseIoctlOnFd(target_fd, KBASE_IOCTL_MEM_SYNC, &ms) != 0) {
        return errno ? -errno : -EINVAL;
      }
      syncBoKbaseToStaging(bo);
    } else {
      return -EINVAL;
    }
  }
  return 0;
}

int BoManager::primeHandleToFd(void *req) {
  auto *p = static_cast<struct drm_prime_handle *>(req);
  auto it = ctx_.bos.find(p->handle);
  if (it == ctx_.bos.end()) {
    errno = ENOENT;
    return -1;
  }
  if (ensureStagingMapping(it->second) != 0 || it->second.staging_memfd < 0) {
    errno = ENOMEM;
    return -1;
  }
  syncBoKbaseToStaging(it->second);
  int dupfd = ::fcntl(it->second.staging_memfd, F_DUPFD_CLOEXEC, 3);
  if (dupfd < 0) return -1;
  p->fd = dupfd;
  return 0;
}

int BoManager::primeFdToHandle(void *req) {
  auto *p = static_cast<struct drm_prime_handle *>(req);
  struct stat st{};
  if (::fstat(p->fd, &st) != 0) return -1;
  for (const auto &kv : ctx_.bos) {
    if (kv.second.staging_ino != 0 && kv.second.staging_ino == st.st_ino) {
      p->handle = kv.first;
      return 0;
    }
  }

  uint64_t sz = (static_cast<uint64_t>(st.st_size) + 4095ULL) & ~4095ULL;
  if (sz == 0) sz = 4096ULL;

  /* V3-08: Invoke real KBASE_IOCTL_MEM_IMPORT(UMM) for dma-buf FDs first. */
  int import_fd = p->fd;
  union kbase_ioctl_mem_import mi{};
  mi.in.phandle = reinterpret_cast<uintptr_t>(&import_fd);
  mi.in.type = BASE_MEM_IMPORT_TYPE_UMM;
  mi.in.flags = BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_CPU_WR | BASE_MEM_PROT_GPU_RD |
                BASE_MEM_PROT_GPU_WR | BASE_MEM_COHERENT_LOCAL;
  ctx_.mem_import_calls++;
  if (ctx_.kbaseIoctl(KBASE_IOCTL_MEM_IMPORT, &mi) == 0 && mi.out.gpu_va != 0ULL) {
    uint64_t imported_sz = mi.out.va_pages ? (mi.out.va_pages << 12) : sz;
    void *kcpu = ctx_.kbase->mmap_mali(nullptr, imported_sz, PROT_READ | PROT_WRITE, MAP_SHARED,
                                       ctx_.mali_fd, static_cast<int64_t>(mi.out.gpu_va));
    uint32_t h = ctx_.next_bo_handle++;
    uint64_t cookie = ctx_.next_mmap_cookie;
    ctx_.next_mmap_cookie += imported_sz + 4096ULL;
    AdapterBo bo{};
    bo.gem_handle = h;
    bo.size = imported_sz;
    bo.va_pages = imported_sz >> 12;
    bo.committed_pages = imported_sz >> 12;
    bo.mmap_cookie = cookie;
    bo.kbase_mali_fd = ctx_.mali_fd;
    bo.kbase_cookie_or_va = mi.out.gpu_va;
    bo.kbase_gpu_va =
        (mi.out.gpu_va >= 0x10000000ULL) ? mi.out.gpu_va : reinterpret_cast<uintptr_t>(kcpu);
    bo.kbase_cpu_ptr = (kcpu != MAP_FAILED) ? kcpu : nullptr;
    bo.cpu_ptr = bo.kbase_cpu_ptr;
    bo.kbase_allocated = true;
    bo.is_imported = true;
    bo.staging_ino = st.st_ino;
    ctx_.bos[h] = bo;
    ctx_.cookie_to_bo[cookie] = h;
    if (bo.cpu_ptr) ctx_.va_mapper.trackManagedCpuRange(bo.cpu_ptr, imported_sz, h);
    p->handle = h;
    return 0;
  }

  /* Clean fallback for memfd / stub backends when MEM_IMPORT returns -ENOTTY/-EINVAL. */
  int dupfd = ::fcntl(p->fd, F_DUPFD_CLOEXEC, 3);
  if (dupfd < 0) return -1;
  void *mem = ::mmap(nullptr, sz, PROT_READ | PROT_WRITE, MAP_SHARED, dupfd, 0);
  if (mem == MAP_FAILED) {
    ::close(dupfd);
    return -1;
  }
  const uint32_t h = ctx_.next_bo_handle++;
  const uint64_t cookie = ctx_.next_mmap_cookie;
  ctx_.next_mmap_cookie += sz + 4096ULL;
  AdapterBo bo{};
  bo.gem_handle = h;
  bo.size = sz;
  bo.va_pages = sz >> 12;
  bo.committed_pages = sz >> 12;
  bo.mmap_cookie = cookie;
  bo.staging_memfd = dupfd;
  bo.staging_ino = st.st_ino;
  bo.staging_cpu_ptr = mem;
  bo.cpu_ptr = mem;
  ctx_.bos[h] = bo;
  ctx_.cookie_to_bo[cookie] = h;
  ctx_.va_mapper.trackManagedCpuRange(mem, sz, h);
  p->handle = h;
  return 0;
}

int BoManager::gemClose(void *req) {
  auto *gc = static_cast<struct drm_gem_close *>(req);
  auto it = ctx_.bos.find(gc->handle);
  if (it != ctx_.bos.end()) {
    auto &bo = it->second;
    if (bo.zone_alloc_va != 0ULL) {
      if (auto vit = ctx_.vms.find(bo.owner_vm_id); vit != ctx_.vms.end()) {
        if (bo.is_exec_fixed) vit->second.exec_fixed_alloc.release(bo.zone_alloc_va, bo.size);
        if (bo.is_fixed_va) vit->second.fixed_va_alloc.release(bo.zone_alloc_va, bo.size);
      }
    }
    if (bo.kbase_cpu_ptr) {
      ctx_.va_mapper.untrackManagedCpuRange(bo.kbase_cpu_ptr);
      ctx_.kbase->munmap_mali(bo.kbase_cpu_ptr, bo.size);
    }
    if (bo.staging_cpu_ptr) {
      ctx_.va_mapper.untrackManagedCpuRange(bo.staging_cpu_ptr);
      ::munmap(bo.staging_cpu_ptr, bo.size);
    }
    if (bo.staging_memfd >= 0) ::close(bo.staging_memfd);
    if (bo.kbase_allocated) {
      struct kbase_ioctl_mem_free mf{bo.kbase_gpu_va};
      int target_fd = (bo.kbase_mali_fd >= 0) ? bo.kbase_mali_fd : ctx_.mali_fd;
      ctx_.kbaseIoctlOnFd(target_fd, KBASE_IOCTL_MEM_FREE, &mf);
    }
    ctx_.cookie_to_bo.erase(bo.mmap_cookie);
    ctx_.bos.erase(it);
  }
  return 0;
}

void *BoManager::mmapBoOrMmio(size_t len, int64_t off) {
  const uint64_t uoff = static_cast<uint64_t>(off);
  if (uoff == ctx_.user_mmio_offset || uoff == DRM_PANTHOR_USER_MMIO_OFFSET_64BIT ||
      uoff == DRM_PANTHOR_USER_MMIO_OFFSET_32BIT) {
    return ctx_.user_mmio_page ? ctx_.user_mmio_page : MAP_FAILED;
  }
  auto it = ctx_.cookie_to_bo.find(uoff);
  if (it == ctx_.cookie_to_bo.end()) {
    errno = EINVAL;
    return MAP_FAILED;
  }
  auto &bo = ctx_.bos[it->second];
  if (len > bo.size) {
    errno = EINVAL;
    return MAP_FAILED;
  }
  ensureBoCommittedLocked(bo);
  if (!bo.cpu_ptr) {
    if (ensureStagingMapping(bo) != 0) {
      errno = ENOMEM;
      return MAP_FAILED;
    }
  }
  ctx_.va_mapper.trackManagedCpuRange(bo.cpu_ptr, bo.size, bo.gem_handle);
  return bo.cpu_ptr;
}

bool BoManager::tryMunmapManaged(void *addr, int *out_rc) {
  uint32_t bo_handle = 0U;
  if (!ctx_.va_mapper.isManagedCpuAddr(addr, &bo_handle)) {
    return false;
  }
  if (out_rc) *out_rc = 0;
  return true;
}

}  // namespace panthor2kbase
