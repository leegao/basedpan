#include "vm_manager.h"

#include <poll.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <vector>

namespace panthor2kbase {

void VmManager::probeGpuPropsLocked() {
  ctx_.probed_coherency_features = ctx_.cfg.quirks.non_coherent_l2 ? 0x0000001FU : 0x00000001U;

  struct kbase_ioctl_get_gpuprops gp{};
  int sz = ctx_.kbaseIoctl(KBASE_IOCTL_GET_GPUPROPS, &gp);
  if (sz <= 0 || sz > 65536) return;

  std::vector<uint8_t> buf(static_cast<size_t>(sz), 0U);
  gp.buffer = reinterpret_cast<uintptr_t>(buf.data());
  gp.size = static_cast<uint32_t>(buf.size());
  gp.flags = 0U;
  if (ctx_.kbaseIoctl(KBASE_IOCTL_GET_GPUPROPS, &gp) < 0) return;

  size_t pos = 0;
  while (pos + 4U <= buf.size()) {
    uint32_t key = 0;
    std::memcpy(&key, buf.data() + pos, 4U);
    pos += 4U;
    const uint32_t prop_id = key >> 2;
    const size_t val_sz = size_t{1U} << (key & 3U);
    if (pos + val_sz > buf.size()) break;
    uint64_t val = 0;
    std::memcpy(&val, buf.data() + pos, val_sz);
    pos += val_sz;
    if (prop_id == kKbasePropRawGpuId && ((val >> 28) & 0xFULL) >= 10ULL) {
      ctx_.probed_gpu_id = static_cast<uint32_t>(val);
    } else if (prop_id == kKbasePropCoherencyFeatures) {
      ctx_.probed_coherency_features = static_cast<uint32_t>(val);
    } else if (prop_id == kKbasePropRawCoherencyMode && val == 31ULL) {
      ctx_.probed_coherency_features = 0U;
    } else if (prop_id == kKbasePropRawShaderPresent && val != 0ULL) {
      ctx_.probed_shader_present = val;
    }
  }
}

bool VmManager::allocEventBoForFdLocked(int fd, uint64_t *out_va, uint8_t **out_cpu) {
  if (fd < 0 || !ctx_.kbase || !ctx_.kbase->mmap_mali) return false;
  union kbase_ioctl_mem_alloc ma{};
  ma.in.va_pages = kEventBoPages;
  ma.in.commit_pages = kEventBoPages;
  ma.in.extension = 0;
  ma.in.flags = BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_CPU_WR | BASE_MEM_PROT_GPU_RD |
                BASE_MEM_PROT_GPU_WR | BASE_MEM_SAME_VA | BASE_MEM_CSF_EVENT;
  if (ctx_.kbaseIoctlOnFd(fd, KBASE_IOCTL_MEM_ALLOC, &ma) != 0) {
    return false;
  }
  void *p = ctx_.kbase->mmap_mali(nullptr, kEventBoBytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
                                  static_cast<int64_t>(ma.out.gpu_va));
  if (p == MAP_FAILED || !p) {
    struct kbase_ioctl_mem_free mf{ma.out.gpu_va};
    ctx_.kbaseIoctlOnFd(fd, KBASE_IOCTL_MEM_FREE, &mf);
    return false;
  }
  std::memset(p, 0, kEventBoBytes);
  *out_cpu = static_cast<uint8_t *>(p);
  *out_va =
      (ma.out.gpu_va >= 0x10000000ULL) ? ma.out.gpu_va : reinterpret_cast<uintptr_t>(p);
  return true;
}

void VmManager::freeEventBoLocked(int fd, uint64_t va, uint8_t *cpu) {
  if (cpu && ctx_.kbase && ctx_.kbase->munmap_mali) {
    ctx_.kbase->munmap_mali(cpu, kEventBoBytes);
  }
  if (va != 0ULL && fd >= 0) {
    struct kbase_ioctl_mem_free mf{va};
    ctx_.kbaseIoctlOnFd(fd, KBASE_IOCTL_MEM_FREE, &mf);
  }
}

int VmManager::initPrimaryContextLocked() {
  if (ctx_.mali_fd >= 0) return 0;
  ctx_.mali_fd = ctx_.kbase->open_mali("/dev/mali0", 2, 0);
  if (ctx_.mali_fd < 0) return -1;

  struct kbase_ioctl_version_check vc{};
  vc.major = ctx_.cfg.version.major;
  vc.minor = ctx_.cfg.version.minor;
  ctx_.kbaseIoctl(KBASE_IOCTL_VERSION_CHECK, &vc);

  struct kbase_ioctl_set_flags sf{};
  sf.create_flags = 0U;
  ctx_.kbaseIoctl(KBASE_IOCTL_SET_FLAGS, &sf);

  probeGpuPropsLocked();
  return 0;
}

void VmManager::drainKbaseNotificationsLocked(uint32_t vm_id) {
  int fd = ctx_.vmMaliFd(vm_id);
  if (fd < 0 || fd >= 10000) return;
  struct pollfd pfd{fd, POLLIN, 0};
  while (::poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN)) {
    struct base_csf_notification notif{};
    ssize_t n = ::read(fd, &notif, sizeof(notif));
    if (n < static_cast<ssize_t>(sizeof(notif))) break;
    if (notif.type == BASE_CSF_NOTIFICATION_GPU_QUEUE_GROUP_ERROR) {
      uint8_t gh = notif.payload.csg_error.handle;
      for (auto &gkv : ctx_.groups) {
        if (gkv.second.primary_kbase_group == gh) {
          gkv.second.fatal_state |= DRM_PANTHOR_GROUP_STATE_FATAL_FAULT;
        }
      }
      if (auto vit = ctx_.vms.find(vm_id); vit != ctx_.vms.end()) {
        vit->second.unusable = true;
      }
    }
  }
}

void VmManager::cleanupAllVmsLocked() {
  for (auto &kv : ctx_.vms) {
    freeEventBoLocked(kv.second.vm_mali_fd, kv.second.event_bo_va, kv.second.event_bo_cpu);
    kv.second.event_bo_va = 0;
    kv.second.event_bo_cpu = nullptr;
    if (kv.second.owns_mali_fd && kv.second.vm_mali_fd >= 0 && ctx_.kbase &&
        ctx_.kbase->close_mali) {
      ctx_.kbase->close_mali(kv.second.vm_mali_fd);
      kv.second.vm_mali_fd = -1;
    }
  }
  ctx_.vms.clear();
}

int VmManager::dispatchDevQuery(void *req) {
  auto *q = static_cast<struct drm_panthor_dev_query *>(req);
  if (q->type == DRM_PANTHOR_DEV_QUERY_GPU_INFO) {
    struct drm_panthor_gpu_info info{};
    info.gpu_id = ctx_.probed_gpu_id;
    info.csf_id = (1U << 24) | (3U << 16) | (8U << 8) | 8U;
    info.l2_features = 0x07130206U;
    info.tiler_features = 0x00000809U;
    info.mem_features = 0x00000001U;
    /* UK >= 1.9 uses FIXED_VA_ZONE [2^47 + 8 GiB, 2^48) -> report full 48-bit VA. */
    info.mmu_features = ctx_.cfg.supportsFixedVa() ? 0x00002830U : 0x0000282AU;
    info.thread_features = 0x0a040400U;
    info.max_threads = 2048U;
    info.thread_max_workgroup_size = 1024U;
    info.thread_max_barrier_size = 1024U;
    info.coherency_features = ctx_.probed_coherency_features;
    info.texture_features[0] = 0xc1fe001eU;
    info.texture_features[1] = 0x00000003U;
    info.as_present = 0xffU;
    info.shader_present = ctx_.probed_shader_present;
    info.tiler_present = 0x1ULL;
    info.l2_present = 0x1ULL;
    info.core_features = 4U;
    if (!q->pointer)
      q->size = sizeof(info);
    else
      std::memcpy(reinterpret_cast<void *>(static_cast<uintptr_t>(q->pointer)), &info,
                  std::min<size_t>(q->size, sizeof(info)));
  } else if (q->type == DRM_PANTHOR_DEV_QUERY_CSIF_INFO) {
    struct drm_panthor_csif_info info{};
    info.csg_slot_count = 8U;
    info.cs_slot_count = 8U;
    info.cs_reg_count = 96U;
    info.scoreboard_slot_count = 8U;
    info.unpreserved_cs_reg_count = 4U;

    /* Probe live firmware geometry via KBASE_IOCTL_CS_GET_GLB_IFACE (V3-09). */
    union kbase_ioctl_cs_get_glb_iface gi{};
    gi.in.max_group_num = 0U;
    gi.in.max_total_stream_num = 0U;
    ctx_.glb_iface_probed_count++;
    if (ctx_.kbaseIoctl(KBASE_IOCTL_CS_GET_GLB_IFACE, &gi) == 0 && gi.out.group_num > 0U) {
      info.csg_slot_count = gi.out.group_num;
      if (gi.out.total_stream_num >= gi.out.group_num) {
        info.cs_slot_count = gi.out.total_stream_num / gi.out.group_num;
      }
    }

    if (!q->pointer)
      q->size = sizeof(info);
    else
      std::memcpy(reinterpret_cast<void *>(static_cast<uintptr_t>(q->pointer)), &info,
                  std::min<size_t>(q->size, sizeof(info)));
  } else if (q->type == DRM_PANTHOR_DEV_QUERY_TIMESTAMP_INFO) {
    struct drm_panthor_timestamp_info info{};
    info.timestamp_frequency = 26000000ULL;

    /* Probe live GPU/CPU timestamp correlation via KBASE_IOCTL_GET_CPU_GPU_TIMEINFO (V3-09). */
    union kbase_ioctl_get_cpu_gpu_timeinfo ti{};
    ti.in.request_flags = 0x7U;
    ctx_.timeinfo_probed_count++;
    if (ctx_.kbaseIoctl(KBASE_IOCTL_GET_CPU_GPU_TIMEINFO, &ti) == 0 && ti.out.timestamp != 0ULL) {
      info.current_timestamp = ti.out.timestamp;
    } else {
      struct timespec ts{};
      clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
      uint64_t ns =
          static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
      info.current_timestamp = (ns / 1000ULL) * 26ULL;
    }

    if (!q->pointer)
      q->size = sizeof(info);
    else
      std::memcpy(reinterpret_cast<void *>(static_cast<uintptr_t>(q->pointer)), &info,
                  std::min<size_t>(q->size, sizeof(info)));
  } else if (q->type == DRM_PANTHOR_DEV_QUERY_GROUP_PRIORITIES_INFO) {
    struct drm_panthor_group_priorities_info info{};
    info.allowed_mask = 0x7U;
    if (!q->pointer)
      q->size = sizeof(info);
    else
      std::memcpy(reinterpret_cast<void *>(static_cast<uintptr_t>(q->pointer)), &info,
                  std::min<size_t>(q->size, sizeof(info)));
  } else if (q->type == DRM_PANTHOR_DEV_QUERY_MMU_INFO) {
    struct drm_panthor_mmu_info info{};
    info.page_size_bitmap = 0x1000ULL;
    if (!q->pointer)
      q->size = sizeof(info);
    else
      std::memcpy(reinterpret_cast<void *>(static_cast<uintptr_t>(q->pointer)), &info,
                  std::min<size_t>(q->size, sizeof(info)));
  } else {
    return -EINVAL;
  }
  return 0;
}

int VmManager::createVm(void *req) {
  auto *vc = static_cast<struct drm_panthor_vm_create *>(req);
  const uint32_t id = ctx_.next_vm_id++;
  const uint64_t max_va = ctx_.cfg.supportsFixedVa() ? kHuskyFixedVaEnd : (1ULL << 41);
  const uint64_t range =
      vc->user_va_range ? std::min<uint64_t>(vc->user_va_range, max_va) : max_va;

  AdapterVm vm{};
  vm.id = id;
  vm.user_va_range = range;
  if (id == 1U || !ctx_.kbase || !ctx_.kbase->open_mali) {
    vm.vm_mali_fd = ctx_.mali_fd;
    vm.owns_mali_fd = false;
  } else {
    int extra_fd = ctx_.kbase->open_mali("/dev/mali0", 2, 0);
    if (extra_fd >= 0) {
      struct kbase_ioctl_version_check vchk{ctx_.cfg.version.major, ctx_.cfg.version.minor};
      ctx_.kbaseIoctlOnFd(extra_fd, KBASE_IOCTL_VERSION_CHECK, &vchk);
      struct kbase_ioctl_set_flags sf{0U};
      ctx_.kbaseIoctlOnFd(extra_fd, KBASE_IOCTL_SET_FLAGS, &sf);
      vm.vm_mali_fd = extra_fd;
      vm.owns_mali_fd = true;
    } else {
      vm.vm_mali_fd = ctx_.mali_fd;
      vm.owns_mali_fd = false;
    }
  }

  /* V3-03: Allocate a dedicated event_bo on THIS VM's /dev/mali0 FD so multi-VM
   * SYNC_ADD64 retirement addresses are always mapped in the executing VM's page tables. */
  allocEventBoForFdLocked(vm.vm_mali_fd, &vm.event_bo_va, &vm.event_bo_cpu);

  ctx_.vms[id] = std::move(vm);
  ctx_.va_mapper.createVm(id);
  vc->id = id;
  vc->user_va_range = range;
  return 0;
}

int VmManager::destroyVm(void *req) {
  auto *vd = static_cast<struct drm_panthor_vm_destroy *>(req);
  auto vit = ctx_.vms.find(vd->id);
  if (vit != ctx_.vms.end()) {
    freeEventBoLocked(vit->second.vm_mali_fd, vit->second.event_bo_va, vit->second.event_bo_cpu);
    if (vit->second.owns_mali_fd && vit->second.vm_mali_fd >= 0 && ctx_.kbase &&
        ctx_.kbase->close_mali) {
      ctx_.kbase->close_mali(vit->second.vm_mali_fd);
    }
    ctx_.vms.erase(vit);
    ctx_.va_mapper.destroyVm(vd->id);
  }
  return 0;
}

int VmManager::getVmState(void *req) {
  auto *vs = static_cast<struct drm_panthor_vm_get_state *>(req);
  drainKbaseNotificationsLocked(vs->vm_id);
  auto vit = ctx_.vms.find(vs->vm_id);
  vs->state = (vit != ctx_.vms.end() && !vit->second.unusable) ? DRM_PANTHOR_VM_STATE_USABLE
                                                               : DRM_PANTHOR_VM_STATE_UNUSABLE;
  return 0;
}

}  // namespace panthor2kbase
