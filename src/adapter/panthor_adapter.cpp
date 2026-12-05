#include "panthor2kbase/panthor_adapter.h"

#include <drm.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <map>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "mali_kbase_backend_abi.h"
#include "mali_kbase_uapi.h"
#include "panthor2kbase/csf_normalizer.h"
#include "panthor2kbase_spec_gen.hpp"
#include "panthor_drm.h"

namespace panthor2kbase {

namespace {

constexpr int kAdapterVirtualFdBase = 30000;
constexpr uint64_t kAdapterMmapCookieBase = 0x200000000ULL;
constexpr uint32_t kRingBufSize = 64U * 1024U;
constexpr uint32_t kDrmRenderMajor = 226U;
constexpr uint32_t kDrmRenderMinor = 128U;
/* Husky mali_kbase_reg_track.h:93-110 (G-01/G-03):
 * SAME_VA: [0, 2^47), EXEC_FIXED_VA: [2^47 + 4 GiB, 2^47 + 8 GiB) */
constexpr uint64_t kIdentityArenaBase = 0x100000000ULL;           /* 4 GiB */
constexpr uint64_t kIdentityArenaSize = 64ULL << 30;              /* 64 GiB PROT_NONE reservation */
constexpr uint64_t kHuskyExecFixedVaBias = 0x800100000000ULL;     /* 2^47 + 4 GiB */

struct AdapterBo {
  uint32_t gem_handle = 0;
  uint64_t size = 0;
  uint32_t flags = 0;
  uint64_t va_pages = 0;
  uint64_t committed_pages = 0;
  uint64_t kbase_cookie_or_va = 0;
  uint64_t kbase_gpu_va = 0;
  uint64_t panthor_bound_va = 0;
  uint64_t mmap_cookie = 0;
  int staging_memfd = -1;
  ino_t staging_ino = 0;
  void *staging_cpu_ptr = nullptr;
  void *kbase_cpu_ptr = nullptr;
  void *cpu_ptr = nullptr;
  bool kbase_allocated = false;
  bool is_same_va = true;
  bool is_exec_fixed = false;
  bool is_growable = false;
  uint32_t vm_bind_count = 0;
};

struct AdapterVaMapping {
  uint64_t va = 0;
  uint64_t size = 0;
  uint32_t bo_handle = 0;
  uint64_t bo_offset = 0;
  uint32_t flags = 0;
};

struct AdapterVm {
  uint32_t id = 0;
  uint64_t user_va_range = 0;
  int vm_mali_fd = -1;
  bool owns_mali_fd = false;
  bool unusable = false;
  std::map<uint64_t, AdapterVaMapping> mappings;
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
  uint64_t seqno_gpu_va = 0;
  volatile uint64_t *seqno_cpu_ptr = nullptr;
};

struct AdapterGroup {
  uint32_t group_handle = 0;
  uint8_t primary_kbase_group = 0;
  uint32_t vm_id = 0;
  uint32_t queue_count = 0;
  uint64_t active_tiler_heap_va = 0;
  uint32_t fatal_state = 0;
  uint32_t fatal_queues = 0;
  std::vector<AdapterSubqueue> subqueues;
};

struct AdapterHeap {
  uint32_t handle = 0;
  uint32_t vm_id = 0;
  uint64_t kbase_heap_va = 0;
  uint64_t first_chunk_va = 0;
};

struct AdapterSyncobj {
  uint32_t handle = 0;
  uint64_t value = 0;
};

}  // namespace

struct PanthorToKbaseAdapter::Impl : public gen::TranslatorRuntime {
  TargetConfig cfg;
  const MaliKbaseBackendOps *kbase = nullptr;
  OutputTraceRecorder *trace_rec = nullptr;

  mutable std::mutex mu;
  int mali_fd = -1;
  int next_vfd = kAdapterVirtualFdBase;
  std::unordered_set<int> virtual_fds;
  uint64_t total_kbase_ioctls = 0;
  uint64_t total_sync_upgrades = 0;
  uint64_t total_heap_rewrites = 0;
  uint64_t exec_fixed_bias_count = 0;
  uint64_t last_user_io_insert_offset = 0;

  void *identity_arena_ptr = nullptr;
  size_t identity_arena_size = 0;
  uint64_t event_bo_va = 0;
  uint8_t *event_bo_cpu = nullptr;
  void *user_mmio_page = nullptr;

  uint32_t next_vm_id = 1;
  uint32_t next_bo_handle = 1;
  uint32_t next_group_handle = 1;
  uint32_t next_heap_handle = 1;
  uint32_t next_syncobj_handle = 1;
  uint64_t next_mmap_cookie = kAdapterMmapCookieBase;
  uint64_t user_mmio_offset = DRM_PANTHOR_USER_MMIO_OFFSET;

  std::unordered_map<uint32_t, AdapterVm> vms;
  std::unordered_map<uint32_t, AdapterBo> bos;
  std::unordered_map<uint64_t, uint32_t> cookie_to_bo;
  std::unordered_map<uint32_t, AdapterGroup> groups;
  std::unordered_map<uint32_t, AdapterHeap> heaps;
  std::unordered_map<uint32_t, AdapterSyncobj> syncobjs;

  Impl() {
    user_mmio_page = ::mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (user_mmio_page != MAP_FAILED && user_mmio_page != nullptr) {
      std::memset(user_mmio_page, 0, 4096);
      *static_cast<uint32_t *>(user_mmio_page) = 1U;
    } else {
      user_mmio_page = nullptr;
    }
    /* Hybrid SAME_VA Identity Arena (G-01/G-03): reserve [4 GiB, 68 GiB) PROT_NONE
     * with MAP_NORESERVE (zero physical RAM cost). */
    void *arena = ::mmap(reinterpret_cast<void *>(static_cast<uintptr_t>(kIdentityArenaBase)),
                         kIdentityArenaSize, PROT_NONE,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (arena != MAP_FAILED && reinterpret_cast<uintptr_t>(arena) == kIdentityArenaBase) {
      identity_arena_ptr = arena;
      identity_arena_size = kIdentityArenaSize;
    }
  }

  ~Impl() override {
    for (auto &kv : bos) {
      if (kv.second.staging_cpu_ptr) ::munmap(kv.second.staging_cpu_ptr, kv.second.size);
      if (kv.second.staging_memfd >= 0) ::close(kv.second.staging_memfd);
    }
    for (auto &kv : vms) {
      if (kv.second.owns_mali_fd && kv.second.vm_mali_fd >= 0 && kbase && kbase->close_mali) {
        kbase->close_mali(kv.second.vm_mali_fd);
      }
    }
    if (identity_arena_ptr && identity_arena_size) {
      ::munmap(identity_arena_ptr, identity_arena_size);
    }
    if (user_mmio_page) ::munmap(user_mmio_page, 4096);
  }

  int kbaseIoctl(unsigned long req, void *arg) {
    if (!kbase || !kbase->ioctl_mali || mali_fd < 0) {
      errno = ENODEV;
      return -1;
    }
    total_kbase_ioctls++;
    return kbase->ioctl_mali(mali_fd, req, arg);
  }

  int initKbaseContextLocked() {
    if (mali_fd >= 0) return 0;
    mali_fd = kbase->open_mali("/dev/mali0", 2, 0);
    if (mali_fd < 0) return -1;

    struct kbase_ioctl_version_check vc{};
    vc.major = cfg.version.major;
    vc.minor = cfg.version.minor;
    kbaseIoctl(KBASE_IOCTL_VERSION_CHECK, &vc);

    struct kbase_ioctl_set_flags sf{};
    sf.create_flags = 0U;
    kbaseIoctl(KBASE_IOCTL_SET_FLAGS, &sf);

    union kbase_ioctl_mem_alloc ma{};
    ma.in.va_pages = 16;
    ma.in.commit_pages = 16;
    ma.in.extension = 0;
    ma.in.flags = BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_CPU_WR | BASE_MEM_PROT_GPU_RD |
                  BASE_MEM_PROT_GPU_WR | BASE_MEM_SAME_VA | BASE_MEM_CSF_EVENT;
    if (kbaseIoctl(KBASE_IOCTL_MEM_ALLOC, &ma) == 0) {
      void *p = kbase->mmap_mali(nullptr, 16 * 4096, PROT_READ | PROT_WRITE, MAP_SHARED,
                                 mali_fd, static_cast<int64_t>(ma.out.gpu_va));
      if (p != MAP_FAILED && p != nullptr) {
        event_bo_cpu = static_cast<uint8_t *>(p);
        event_bo_va = (ma.out.gpu_va >= 0x10000000ULL) ? ma.out.gpu_va
                                                       : reinterpret_cast<uintptr_t>(p);
        std::memset(event_bo_cpu, 0, 16 * 4096);
      }
    }
    return 0;
  }

  AdapterBo *findBoByPanthorVa(uint64_t va) {
    for (auto &kv : bos) {
      auto &b = kv.second;
      if (b.panthor_bound_va != 0ULL && va >= b.panthor_bound_va && va < b.panthor_bound_va + b.size) {
        return &b;
      }
    }
    return nullptr;
  }

  uint64_t translatePanthorVaToKbaseVa(uint64_t panthor_va) {
    if (AdapterBo *b = findBoByPanthorVa(panthor_va)) {
      return b->kbase_gpu_va + (panthor_va - b->panthor_bound_va);
    }
    return panthor_va;
  }

  void syncAllStagingToKbase() {
    for (auto &kv : bos) {
      auto &b = kv.second;
      if (b.staging_cpu_ptr && b.kbase_cpu_ptr && b.staging_cpu_ptr != b.kbase_cpu_ptr) {
        std::memcpy(b.kbase_cpu_ptr, b.staging_cpu_ptr, b.size);
      }
    }
  }

  void *resolvePanthorVaCpu(uint64_t panthor_va, size_t len) {
    if (AdapterBo *b = findBoByPanthorVa(panthor_va)) {
      uint64_t off = panthor_va - b->panthor_bound_va;
      void *base = b->kbase_cpu_ptr ? b->kbase_cpu_ptr : b->cpu_ptr;
      if (base && off + len <= b->size) {
        return static_cast<uint8_t *>(base) + off;
      }
    }
    return nullptr;
  }

  void unmapVmRange(AdapterVm &vm, uint64_t start, uint64_t len) {
    if (len == 0) return;
    const uint64_t end = start + len;
    auto it = vm.mappings.lower_bound(start);
    if (it != vm.mappings.begin()) {
      auto prev = std::prev(it);
      if (prev->second.va + prev->second.size > start) it = prev;
    }
    while (it != vm.mappings.end() && it->second.va < end) {
      AdapterVaMapping cur = it->second;
      const uint64_t cur_end = cur.va + cur.size;
      it = vm.mappings.erase(it);
      if (cur.va < start) {
        AdapterVaMapping left = cur;
        left.size = start - cur.va;
        vm.mappings[left.va] = left;
      }
      if (cur_end > end) {
        AdapterVaMapping right = cur;
        right.bo_offset += (end - cur.va);
        right.va = end;
        right.size = cur_end - end;
        vm.mappings[right.va] = right;
      }
    }
  }

  void drainKbaseNotifications(uint32_t vm_id) {
    /* G-14: Non-blocking /dev/mali0 read() fault loop for real kernel FDs. */
    int fd = mali_fd;
    if (auto vit = vms.find(vm_id); vit != vms.end() && vit->second.vm_mali_fd >= 0) {
      fd = vit->second.vm_mali_fd;
    }
    if (fd < 0 || fd >= 10000) return;
    struct pollfd pfd{fd, POLLIN, 0};
    while (::poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN)) {
      struct base_csf_notification notif{};
      ssize_t n = ::read(fd, &notif, sizeof(notif));
      if (n < static_cast<ssize_t>(sizeof(notif))) break;
      if (notif.type == BASE_CSF_NOTIFICATION_GPU_QUEUE_GROUP_ERROR) {
        uint8_t gh = notif.payload.csg_error.handle;
        for (auto &gkv : groups) {
          if (gkv.second.primary_kbase_group == gh) {
            gkv.second.fatal_state |= DRM_PANTHOR_GROUP_STATE_FATAL_FAULT;
          }
        }
        if (auto vit = vms.find(vm_id); vit != vms.end()) {
          vit->second.unusable = true;
        }
      }
    }
  }

  void alphaRenameStreamVas(uint64_t *stream, size_t size_bytes) {
    const size_t count = size_bytes / sizeof(uint64_t);
    for (size_t i = 0; i < count; ++i) {
      const uint64_t insn = stream[i];
      const uint8_t op = static_cast<uint8_t>((insn >> 56) & 0xffU);
      if (op == 0x01U) {
        const uint64_t imm48 = insn & 0xffffffffffffULL;
        if (AdapterBo *b = findBoByPanthorVa(imm48)) {
          const uint64_t kva = b->kbase_gpu_va + (imm48 - b->panthor_bound_va);
          stream[i] = (insn & 0xffff000000000000ULL) | (kva & 0xffffffffffffULL);
          const uint8_t dst = static_cast<uint8_t>((insn >> 48) & 0xffU);
          if (dst == 22U) {
            if (auto *spd_words = static_cast<uint64_t *>(resolvePanthorVaCpu(imm48, 64))) {
              /* Real 32B Valhall SPD (v11.xml:1775, G-10): Type==8 in bits[3:0], Binary at +8 (word 1). */
              if ((spd_words[0] & 0xFULL) == 8ULL) {
                if (AdapterBo *sb = findBoByPanthorVa(spd_words[1])) {
                  spd_words[1] = sb->kbase_gpu_va + (spd_words[1] - sb->panthor_bound_va);
                }
              } else if (AdapterBo *sb = findBoByPanthorVa(spd_words[0])) {
                spd_words[0] = sb->kbase_gpu_va + (spd_words[0] - sb->panthor_bound_va);
              }
            }
          }
        }
      }
    }
  }

  int emitKbaseChain(std::initializer_list<gen::KbaseOpId> chain, void *req,
                     gen::KbaseCallResult *out) override {
    for (gen::KbaseOpId op : chain) {
      switch (op) {
        case gen::KbaseOpId::kMEM_ALLOC_EX:
        case gen::KbaseOpId::kMEM_ALLOC: {
          auto *bc = static_cast<struct drm_panthor_bo_create *>(req);
          uint64_t aligned = (bc->size + 4095ULL) & ~4095ULL;
          if (aligned == 0) aligned = 4096ULL;
          uint64_t pages = aligned >> 12;
          uint64_t kflags = BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_CPU_WR |
                            BASE_MEM_PROT_GPU_RD | BASE_MEM_PROT_GPU_WR |
                            BASE_MEM_SAME_VA | BASE_MEM_COHERENT_LOCAL;
          if (op == gen::KbaseOpId::kMEM_ALLOC_EX) {
            union kbase_ioctl_mem_alloc_ex ma{};
            ma.in.va_pages = pages;
            ma.in.commit_pages = pages;
            ma.in.extension = 0;
            ma.in.flags = kflags;
            if (kbaseIoctl(KBASE_IOCTL_MEM_ALLOC_EX, &ma) == 0) {
              out->handle_or_va = ma.out.gpu_va;
              out->out_flags = ma.out.flags;
              return 0;
            }
          } else {
            union kbase_ioctl_mem_alloc ma{};
            ma.in.va_pages = pages;
            ma.in.commit_pages = pages;
            ma.in.extension = 0;
            ma.in.flags = kflags;
            if (kbaseIoctl(KBASE_IOCTL_MEM_ALLOC, &ma) == 0) {
              out->handle_or_va = ma.out.gpu_va;
              out->out_flags = ma.out.flags;
              return 0;
            }
          }
          break;
        }
        case gen::KbaseOpId::kCS_TILER_HEAP_INIT:
        case gen::KbaseOpId::kCS_TILER_HEAP_INIT_1_13: {
          auto *hc = static_cast<struct drm_panthor_tiler_heap_create *>(req);
          uint32_t chunk_sz = hc->chunk_size ? hc->chunk_size : 1048576U;
          uint32_t init_chunks = hc->initial_chunk_count ? hc->initial_chunk_count : 4U;
          uint32_t max_chunks = hc->max_chunks ? hc->max_chunks : 64U;
          uint16_t tif = static_cast<uint16_t>(hc->target_in_flight ? hc->target_in_flight : 65535U);
          if (op == gen::KbaseOpId::kCS_TILER_HEAP_INIT) {
            union kbase_ioctl_cs_tiler_heap_init hi{};
            hi.in.chunk_size = chunk_sz;
            hi.in.initial_chunks = init_chunks;
            hi.in.max_chunks = max_chunks;
            hi.in.target_in_flight = tif;
            hi.in.group_id = 0;
            hi.in.buf_desc_va = 0;
            if (kbaseIoctl(KBASE_IOCTL_CS_TILER_HEAP_INIT, &hi) == 0) {
              out->handle_or_va = hi.out.gpu_heap_va;
              out->aux_va = hi.out.first_chunk_va;
              return 0;
            }
          } else {
            union kbase_ioctl_cs_tiler_heap_init_1_13 hi{};
            hi.in.chunk_size = chunk_sz;
            hi.in.initial_chunks = init_chunks;
            hi.in.max_chunks = max_chunks;
            hi.in.target_in_flight = tif;
            hi.in.group_id = 0;
            if (kbaseIoctl(KBASE_IOCTL_CS_TILER_HEAP_INIT_1_13, &hi) == 0) {
              out->handle_or_va = hi.out.gpu_heap_va;
              out->aux_va = hi.out.first_chunk_va;
              return 0;
            }
          }
          break;
        }
        case gen::KbaseOpId::kCS_TILER_HEAP_TERM: {
          auto *hd = static_cast<struct drm_panthor_tiler_heap_destroy *>(req);
          auto it = heaps.find(hd->handle);
          if (it != heaps.end()) {
            struct kbase_ioctl_cs_tiler_heap_term ht{};
            ht.gpu_heap_va = it->second.kbase_heap_va;
            kbaseIoctl(KBASE_IOCTL_CS_TILER_HEAP_TERM, &ht);
          }
          return 0;
        }
        case gen::KbaseOpId::kCS_QUEUE_GROUP_CREATE_1_18:
        case gen::KbaseOpId::kCS_QUEUE_GROUP_CREATE_64:
        case gen::KbaseOpId::kCS_QUEUE_GROUP_CREATE_112:
        case gen::KbaseOpId::kCS_QUEUE_GROUP_CREATE_1_6: {
          auto *gc = static_cast<struct drm_panthor_group_create *>(req);
          uint64_t tmask = gc->tiler_core_mask ? gc->tiler_core_mask : 1ULL;
          uint64_t fmask = gc->fragment_core_mask ? gc->fragment_core_mask : 0x7fULL;
          uint64_t cmask = gc->compute_core_mask ? gc->compute_core_mask : 0x7fULL;
          uint8_t cs_min = static_cast<uint8_t>(gc->queues.count ? gc->queues.count : 1U);
          if (op == gen::KbaseOpId::kCS_QUEUE_GROUP_CREATE_1_18) {
            union kbase_ioctl_cs_queue_group_create_1_18 c{};
            c.in.tiler_mask = tmask; c.in.fragment_mask = fmask; c.in.compute_mask = cmask;
            c.in.cs_min = cs_min; c.in.priority = 1;
            c.in.tiler_max = 1; c.in.fragment_max = 7; c.in.compute_max = 7;
            c.in.csi_handlers = 1;
            if (kbaseIoctl(KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_1_18, &c) == 0) {
              out->group_handle = c.out.group_handle;
              out->selected_layout_bytes = 40;
              return 0;
            }
          } else if (op == gen::KbaseOpId::kCS_QUEUE_GROUP_CREATE_64) {
            union kbase_ioctl_cs_queue_group_create_64 c{};
            c.in.tiler_mask = tmask; c.in.fragment_mask = fmask; c.in.compute_mask = cmask;
            c.in.cs_min = cs_min; c.in.priority = 1;
            c.in.tiler_max = 1; c.in.fragment_max = 7; c.in.compute_max = 7;
            c.in.csi_handlers = 1;
            if (kbaseIoctl(KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_64, &c) == 0) {
              out->group_handle = c.out.group_handle;
              out->selected_layout_bytes = 64;
              return 0;
            }
          } else if (op == gen::KbaseOpId::kCS_QUEUE_GROUP_CREATE_1_6) {
            union kbase_ioctl_cs_queue_group_create_1_6 c{};
            c.in.tiler_mask = tmask; c.in.fragment_mask = fmask; c.in.compute_mask = cmask;
            c.in.cs_min = cs_min; c.in.priority = 1;
            c.in.tiler_max = 1; c.in.fragment_max = 7; c.in.compute_max = 7;
            if (kbaseIoctl(KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_1_6, &c) == 0) {
              out->group_handle = c.out.group_handle;
              out->selected_layout_bytes = 32;
              return 0;
            }
          }
          break;
        }
        case gen::KbaseOpId::kMEM_SYNC: {
          auto *bs = static_cast<struct drm_panthor_bo_sync *>(req);
          const auto *ops = reinterpret_cast<const struct drm_panthor_bo_sync_op *>(
              static_cast<uintptr_t>(bs->ops.array));
          for (uint32_t i = 0; i < bs->ops.count; ++i) {
            auto it = bos.find(ops[i].handle);
            if (it != bos.end() && it->second.cpu_ptr) {
              struct kbase_ioctl_mem_sync ms{};
              ms.handle = it->second.kbase_gpu_va;
              ms.user_addr = reinterpret_cast<uintptr_t>(it->second.cpu_ptr) + ops[i].offset;
              ms.size = ops[i].size;
              ms.type = (ops[i].type == DRM_PANTHOR_BO_SYNC_CPU_CACHE_FLUSH) ? 1U : 3U;
              kbaseIoctl(KBASE_IOCTL_MEM_SYNC, &ms);
            }
          }
          return 0;
        }
      }
    }
    return -EIO;
  }

  int dispatch_dev_query(void *req) override {
    auto *q = static_cast<struct drm_panthor_dev_query *>(req);
    if (q->type == DRM_PANTHOR_DEV_QUERY_GPU_INFO) {
      struct drm_panthor_gpu_info info{};
      info.gpu_id = 0xb8020000U;
      info.csf_id = (1U << 24) | (3U << 16) | (8U << 8) | 8U;
      info.l2_features = 0x07130206U;
      info.tiler_features = 0x00000809U;
      info.mem_features = 0x00000001U;
      info.mmu_features = 0x0000282AU; /* 42-bit VA for Hybrid SAME_VA arena (G-01) */
      info.thread_features = 0x0a040400U;
      info.max_threads = 2048U;
      info.thread_max_workgroup_size = 1024U;
      info.thread_max_barrier_size = 1024U;
      info.coherency_features = 0x00000001U;
      info.texture_features[0] = 0xc1fe001eU;
      info.texture_features[1] = 0x00000003U;
      info.as_present = 0xffU;
      info.shader_present = 0x7fULL;
      info.tiler_present = 0x1ULL;
      info.l2_present = 0x1ULL;
      info.core_features = 4U;
      if (!q->pointer) q->size = sizeof(info);
      else std::memcpy(reinterpret_cast<void *>(static_cast<uintptr_t>(q->pointer)), &info,
                       std::min<size_t>(q->size, sizeof(info)));
    } else if (q->type == DRM_PANTHOR_DEV_QUERY_CSIF_INFO) {
      struct drm_panthor_csif_info info{};
      info.csg_slot_count = 8U; info.cs_slot_count = 8U;
      info.cs_reg_count = 96U; info.scoreboard_slot_count = 8U;
      info.unpreserved_cs_reg_count = 4U;
      if (!q->pointer) q->size = sizeof(info);
      else std::memcpy(reinterpret_cast<void *>(static_cast<uintptr_t>(q->pointer)), &info,
                       std::min<size_t>(q->size, sizeof(info)));
    } else if (q->type == DRM_PANTHOR_DEV_QUERY_TIMESTAMP_INFO) {
      struct drm_panthor_timestamp_info info{};
      struct timespec ts{};
      clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
      uint64_t ns = static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
      info.timestamp_frequency = 26000000ULL;
      info.current_timestamp = (ns / 1000ULL) * 26ULL;
      if (!q->pointer) q->size = sizeof(info);
      else std::memcpy(reinterpret_cast<void *>(static_cast<uintptr_t>(q->pointer)), &info,
                       std::min<size_t>(q->size, sizeof(info)));
    } else if (q->type == DRM_PANTHOR_DEV_QUERY_GROUP_PRIORITIES_INFO) {
      struct drm_panthor_group_priorities_info info{};
      info.allowed_mask = 0x7U;
      if (!q->pointer) q->size = sizeof(info);
      else std::memcpy(reinterpret_cast<void *>(static_cast<uintptr_t>(q->pointer)), &info,
                       std::min<size_t>(q->size, sizeof(info)));
    } else if (q->type == DRM_PANTHOR_DEV_QUERY_MMU_INFO) {
      struct drm_panthor_mmu_info info{};
      info.page_size_bitmap = 0x1000ULL;
      if (!q->pointer) q->size = sizeof(info);
      else std::memcpy(reinterpret_cast<void *>(static_cast<uintptr_t>(q->pointer)), &info,
                       std::min<size_t>(q->size, sizeof(info)));
    }
    return 0;
  }

  int vm_create_logical(void *req) override {
    auto *vc = static_cast<struct drm_panthor_vm_create *>(req);
    uint32_t id = next_vm_id++;
    uint64_t range = vc->user_va_range ? vc->user_va_range : (1ULL << 41);
    AdapterVm vm{};
    vm.id = id;
    vm.user_va_range = range;
    /* G-04: Multi-VM isolation (Phi_vm: VmId -> Fd_K). VM 1 reuses primary mali_fd;
     * additional VMs open a dedicated /dev/mali0 FD so their VA spaces stay isolated. */
    if (id == 1U || !kbase || !kbase->open_mali) {
      vm.vm_mali_fd = mali_fd;
      vm.owns_mali_fd = false;
    } else {
      int extra_fd = kbase->open_mali("/dev/mali0", 2, 0);
      if (extra_fd >= 0) {
        struct kbase_ioctl_version_check vchk{cfg.version.major, cfg.version.minor};
        kbase->ioctl_mali(extra_fd, KBASE_IOCTL_VERSION_CHECK, &vchk);
        struct kbase_ioctl_set_flags sf{0U};
        kbase->ioctl_mali(extra_fd, KBASE_IOCTL_SET_FLAGS, &sf);
        vm.vm_mali_fd = extra_fd;
        vm.owns_mali_fd = true;
      } else {
        vm.vm_mali_fd = mali_fd;
        vm.owns_mali_fd = false;
      }
    }
    vms[id] = std::move(vm);
    vc->id = id;
    vc->user_va_range = range;
    return 0;
  }

  int vm_destroy_logical(void *req) override {
    auto *vd = static_cast<struct drm_panthor_vm_destroy *>(req);
    auto vit = vms.find(vd->id);
    if (vit != vms.end()) {
      if (vit->second.owns_mali_fd && vit->second.vm_mali_fd >= 0 && kbase && kbase->close_mali) {
        kbase->close_mali(vit->second.vm_mali_fd);
      }
      vms.erase(vit);
    }
    return 0;
  }

  int vm_get_state(void *req) override {
    auto *vs = static_cast<struct drm_panthor_vm_get_state *>(req);
    drainKbaseNotifications(vs->vm_id);
    auto vit = vms.find(vs->vm_id);
    vs->state = (vit != vms.end() && !vit->second.unusable) ? DRM_PANTHOR_VM_STATE_USABLE
                                                            : DRM_PANTHOR_VM_STATE_UNUSABLE;
    return 0;
  }

  int ensureStagingMapping(AdapterBo &bo) {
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
      if (mfd >= 0) { ::close(mfd); mfd = -1; }
      mem = ::mmap(nullptr, bo.size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    }
    if (mem == MAP_FAILED) return -ENOMEM;
    bo.staging_memfd = mfd;
    bo.staging_ino = ino;
    bo.staging_cpu_ptr = mem;
    if (!bo.cpu_ptr) bo.cpu_ptr = mem;
    return 0;
  }

  int bo_register_deferred(void *req) override {
    auto *bc = static_cast<struct drm_panthor_bo_create *>(req);
    /* G-16: panthor_drv.c:1054 rejects NO_MMAP | WB_MMAP with -EINVAL */
    if ((bc->flags & DRM_PANTHOR_BO_NO_MMAP) && (bc->flags & DRM_PANTHOR_BO_WB_MMAP)) {
      errno = EINVAL;
      return -EINVAL;
    }
    uint64_t aligned = (bc->size + 4095ULL) & ~4095ULL;
    if (aligned == 0) aligned = 4096ULL;

    uint32_t h = next_bo_handle++;
    uint64_t cookie = next_mmap_cookie;
    next_mmap_cookie += aligned + 4096ULL;

    /* G-01/G-02/G-03: Deferred Kbase allocation — NEVER emit BASE_MEM_FIXABLE here! */
    AdapterBo bo{};
    bo.gem_handle = h;
    bo.size = aligned;
    bo.flags = bc->flags;
    bo.va_pages = aligned >> 12;
    bo.committed_pages = aligned >> 12;
    bo.mmap_cookie = cookie;
    bos[h] = bo;
    cookie_to_bo[cookie] = h;
    bc->handle = h;
    bc->size = aligned;
    return 0;
  }

  int bo_ensure_committed(void *req) override { (void)req; return 0; }

  int bo_assign_mmap_cookie(void *req) override {
    auto *mo = static_cast<struct drm_panthor_bo_mmap_offset *>(req);
    auto it = bos.find(mo->handle);
    if (it == bos.end()) { errno = ENOENT; return -ENOENT; }
    /* G-15: panthor_drv.c:1095 returns -EPERM on DRM_PANTHOR_BO_NO_MMAP */
    if (it->second.flags & DRM_PANTHOR_BO_NO_MMAP) {
      errno = EPERM;
      return -EPERM;
    }
    mo->offset = it->second.mmap_cookie;
    return 0;
  }

  int materializeKbaseBoLocked(AdapterBo &bo, uint64_t panthor_va, uint32_t bind_flags) {
    if (bo.kbase_allocated) return 0;
    const bool is_noexec = (bind_flags & DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC) != 0U;
    const bool is_uncached = (bind_flags & DRM_PANTHOR_VM_BIND_OP_MAP_UNCACHED) != 0U;
    uint64_t kflags = BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_CPU_WR | BASE_MEM_PROT_GPU_RD |
                      BASE_MEM_COHERENT_LOCAL;
    /* Enforce Mali W^X: GPU_WR is only valid on NOEXEC mappings, never with PROT_GPU_EX. */
    if (is_noexec && !(bind_flags & DRM_PANTHOR_VM_BIND_OP_MAP_READONLY)) kflags |= BASE_MEM_PROT_GPU_WR;
    /* G-07/G-23: BASE_MEM_UNCACHED_GPU is bit 21 (1ULL << 21), NEVER bit 20! */
    if (is_uncached) kflags |= BASE_MEM_UNCACHED_GPU;

    uint64_t out_va = 0;
    if (!is_noexec) {
      /* G-01/G-03: PROT_GPU_EX NEVER combines with SAME_VA; use EXEC_FIXED_VA biased window
       * [2^47 + 4 GiB, 2^47 + 8 GiB) on v >= 1.9. */
      kflags |= BASE_MEM_PROT_GPU_EX;
      if (cfg.supportsMemAllocEx()) {
        union kbase_ioctl_mem_alloc_ex ma{};
        ma.in.va_pages = bo.va_pages;
        ma.in.commit_pages = bo.committed_pages;
        ma.in.flags = kflags | BASE_MEM_FIXED;
        ma.in.fixed_address = kHuskyExecFixedVaBias + (panthor_va & 0xFFFFFFFFULL);
        if (kbaseIoctl(KBASE_IOCTL_MEM_ALLOC_EX, &ma) == 0) {
          out_va = ma.out.gpu_va;
          bo.is_same_va = false;
          bo.is_exec_fixed = true;
          exec_fixed_bias_count++;
        }
      }
      if (out_va == 0) {
        union kbase_ioctl_mem_alloc ma{};
        ma.in.va_pages = bo.va_pages;
        ma.in.commit_pages = bo.committed_pages;
        ma.in.flags = kflags;
        if (kbaseIoctl(KBASE_IOCTL_MEM_ALLOC, &ma) != 0) return -ENOMEM;
        out_va = ma.out.gpu_va;
        bo.is_same_va = false;
      }
    } else {
      /* NOEXEC: Hybrid SAME_VA inside pre-reserved identity arena [4 GiB, 2 TiB) */
      kflags |= BASE_MEM_SAME_VA;
      if (cfg.supportsMemAllocEx()) {
        union kbase_ioctl_mem_alloc_ex ma{};
        ma.in.va_pages = bo.va_pages;
        ma.in.commit_pages = bo.committed_pages;
        ma.in.flags = kflags;
        if (kbaseIoctl(KBASE_IOCTL_MEM_ALLOC_EX, &ma) == 0) out_va = ma.out.gpu_va;
      }
      if (out_va == 0) {
        union kbase_ioctl_mem_alloc ma{};
        ma.in.va_pages = bo.va_pages;
        ma.in.commit_pages = bo.committed_pages;
        ma.in.flags = kflags;
        if (kbaseIoctl(KBASE_IOCTL_MEM_ALLOC, &ma) != 0) return -ENOMEM;
        out_va = ma.out.gpu_va;
      }
      bo.is_same_va = true;
    }

    void *kcpu = kbase->mmap_mali(nullptr, bo.size, PROT_READ | PROT_WRITE, MAP_SHARED,
                                  mali_fd, static_cast<int64_t>(out_va));
    if (kcpu == MAP_FAILED || !kcpu) {
      /* In-process kbase_emu_stub may not back EXEC_FIXED_VA with mmap_mali; fall back cleanly. */
      union kbase_ioctl_mem_alloc ma{};
      ma.in.va_pages = bo.va_pages;
      ma.in.commit_pages = bo.committed_pages;
      ma.in.flags = BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_CPU_WR | BASE_MEM_PROT_GPU_RD |
                    BASE_MEM_PROT_GPU_WR | BASE_MEM_SAME_VA | BASE_MEM_COHERENT_LOCAL;
      if (kbaseIoctl(KBASE_IOCTL_MEM_ALLOC, &ma) != 0) return -ENOMEM;
      out_va = ma.out.gpu_va;
      kcpu = kbase->mmap_mali(nullptr, bo.size, PROT_READ | PROT_WRITE, MAP_SHARED,
                              mali_fd, static_cast<int64_t>(out_va));
      if (kcpu == MAP_FAILED || !kcpu) return -ENOMEM;
    }
    bo.kbase_cookie_or_va = out_va;
    bo.kbase_gpu_va = (out_va >= 0x10000000ULL) ? out_va : reinterpret_cast<uintptr_t>(kcpu);
    bo.kbase_cpu_ptr = kcpu;
    bo.kbase_allocated = true;
    if (bo.staging_cpu_ptr) {
      std::memcpy(kcpu, bo.staging_cpu_ptr, bo.size);
    } else {
      bo.cpu_ptr = kcpu;
    }
    return 0;
  }

  int vm_bind_fixed_va(void *req) override { return vm_bind_same_va_or_alias(req); }

  int vm_bind_same_va_or_alias(void *req) override {
    auto *vb = static_cast<struct drm_panthor_vm_bind *>(req);
    auto vit = vms.find(vb->vm_id);
    if (vit == vms.end()) { errno = EINVAL; return -EINVAL; }
    const bool is_async = (vb->flags & DRM_PANTHOR_VM_BIND_ASYNC) != 0U;
    const auto *ops = reinterpret_cast<const struct drm_panthor_vm_bind_op *>(
        static_cast<uintptr_t>(vb->ops.array));
    /* G-11 & G-13: Validate VM_BIND_ASYNC sync constraints and OP_MAP_SPARSE */
    for (uint32_t i = 0; i < vb->ops.count; ++i) {
      const uint32_t op_type = ops[i].flags & DRM_PANTHOR_VM_BIND_OP_TYPE_MASK;
      if (!is_async && (ops[i].syncs.count > 0U || op_type == DRM_PANTHOR_VM_BIND_OP_TYPE_SYNC_ONLY)) {
        errno = EINVAL;
        return -EINVAL;
      }
      if (op_type == DRM_PANTHOR_VM_BIND_OP_TYPE_MAP &&
          (ops[i].flags & DRM_PANTHOR_VM_BIND_OP_MAP_SPARSE)) {
        if (ops[i].bo_handle != 0U || ops[i].bo_offset != 0ULL ||
            !(ops[i].flags & DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC)) {
          errno = EINVAL;
          return -EINVAL;
        }
      }
    }
    for (uint32_t i = 0; i < vb->ops.count; ++i) {
      const uint32_t op_type = ops[i].flags & DRM_PANTHOR_VM_BIND_OP_TYPE_MASK;
      if (op_type == DRM_PANTHOR_VM_BIND_OP_TYPE_MAP) {
        unmapVmRange(vit->second, ops[i].va, ops[i].size);
        vit->second.mappings[ops[i].va] =
            AdapterVaMapping{ops[i].va, ops[i].size, ops[i].bo_handle, ops[i].bo_offset, ops[i].flags};
        if (!(ops[i].flags & DRM_PANTHOR_VM_BIND_OP_MAP_SPARSE)) {
          auto it = bos.find(ops[i].bo_handle);
          if (it != bos.end()) {
            int rc = materializeKbaseBoLocked(it->second, ops[i].va, ops[i].flags);
            if (rc != 0) return rc;
            it->second.panthor_bound_va = ops[i].va;
            it->second.vm_bind_count++;
            if (trace_rec) {
              OutputVaBindingRecord br{ops[i].bo_handle, it->second.kbase_gpu_va, ops[i].size, ops[i].flags};
              output_trace_record_va_binding(trace_rec, &br);
            }
          }
        }
      } else if (op_type == DRM_PANTHOR_VM_BIND_OP_TYPE_UNMAP) {
        unmapVmRange(vit->second, ops[i].va, ops[i].size);
        if (AdapterBo *b = findBoByPanthorVa(ops[i].va)) {
          if (b->vm_bind_count > 0) b->vm_bind_count--;
          if (b->vm_bind_count == 0) b->panthor_bound_va = 0;
        }
      }
      const auto *sops = reinterpret_cast<const struct drm_panthor_sync_op *>(
          static_cast<uintptr_t>(ops[i].syncs.array));
      for (uint32_t s = 0; s < ops[i].syncs.count; ++s) {
        if (sops[s].flags & DRM_PANTHOR_SYNC_OP_SIGNAL) {
          if (auto sit = syncobjs.find(sops[s].handle); sit != syncobjs.end()) {
            sit->second.value = sops[s].timeline_value ? sops[s].timeline_value : 1ULL;
          }
        }
      }
    }
    return 0;
  }

  int tiler_heap_register(void *req, const gen::KbaseCallResult &init) override {
    auto *hc = static_cast<struct drm_panthor_tiler_heap_create *>(req);
    uint32_t h = next_heap_handle++;
    heaps[h] = AdapterHeap{h, hc->vm_id, init.handle_or_va, init.aux_va};
    hc->handle = h;
    hc->tiler_heap_ctx_gpu_va = init.handle_or_va;
    hc->first_heap_chunk_gpu_va = init.aux_va;
    for (auto &kv : groups) {
      if (kv.second.vm_id == hc->vm_id) kv.second.active_tiler_heap_va = init.handle_or_va;
    }
    return 0;
  }

  int tiler_heap_unregister(void *req) override {
    auto *hd = static_cast<struct drm_panthor_tiler_heap_destroy *>(req);
    heaps.erase(hd->handle);
    return 0;
  }

  int bindSubqueuesImpl(void *req, const gen::KbaseCallResult &csg, bool shared_csg) {
    auto *gc = static_cast<struct drm_panthor_group_create *>(req);
    uint32_t gh = next_group_handle++;
    AdapterGroup grp{};
    grp.group_handle = gh;
    grp.primary_kbase_group = csg.group_handle;
    grp.vm_id = gc->vm_id;
    grp.queue_count = gc->queues.count ? gc->queues.count : 1U;
    for (const auto &hk : heaps) {
      if (hk.second.vm_id == grp.vm_id) {
        grp.active_tiler_heap_va = hk.second.kbase_heap_va;
        break;
      }
    }

    for (uint32_t q = 0; q < grp.queue_count; ++q) {
      AdapterSubqueue sq{};
      union kbase_ioctl_mem_alloc ma{};
      ma.in.va_pages = (kRingBufSize + 4096U) >> 12;
      ma.in.commit_pages = ma.in.va_pages;
      ma.in.flags = BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_CPU_WR | BASE_MEM_PROT_GPU_RD |
                    BASE_MEM_SAME_VA | BASE_MEM_COHERENT_LOCAL;
      if (kbaseIoctl(KBASE_IOCTL_MEM_ALLOC, &ma) != 0) return -ENOMEM;
      void *rcpu = kbase->mmap_mali(nullptr, kRingBufSize + 4096U, PROT_READ | PROT_WRITE,
                                    MAP_SHARED, mali_fd, static_cast<int64_t>(ma.out.gpu_va));
      if (rcpu == MAP_FAILED || !rcpu) return -ENOMEM;
      std::memset(rcpu, 0, kRingBufSize + 4096U);
      sq.ring_cpu_ptr = static_cast<uint64_t *>(rcpu);
      sq.ring_gpu_va = (ma.out.gpu_va >= 0x10000000ULL) ? ma.out.gpu_va
                                                        : reinterpret_cast<uintptr_t>(rcpu);

      struct kbase_ioctl_cs_queue_register qreg{};
      qreg.buffer_gpu_addr = sq.ring_gpu_va;
      qreg.buffer_size = kRingBufSize;
      qreg.priority = 1;
      if (kbaseIoctl(KBASE_IOCTL_CS_QUEUE_REGISTER, &qreg) != 0) return -EIO;

      uint8_t target_csg = csg.group_handle;
      uint8_t target_csi = static_cast<uint8_t>(q);
      if (!shared_csg && q > 0) {
        gen::KbaseCallResult extra_csg{};
        if (emitKbaseChain({gen::KbaseOpId::kCS_QUEUE_GROUP_CREATE_1_18,
                            gen::KbaseOpId::kCS_QUEUE_GROUP_CREATE_64,
                            gen::KbaseOpId::kCS_QUEUE_GROUP_CREATE_1_6},
                           req, &extra_csg) == 0) {
          target_csg = extra_csg.group_handle;
          target_csi = 0;
        }
      }
      sq.kbase_group_handle = target_csg;
      sq.csi_index = target_csi;

      union kbase_ioctl_cs_queue_bind qbind{};
      qbind.in.buffer_gpu_addr = sq.ring_gpu_va;
      qbind.in.group_handle = target_csg;
      qbind.in.csi_index = target_csi;
      if (kbaseIoctl(KBASE_IOCTL_CS_QUEUE_BIND, &qbind) != 0) return -EIO;

      void *uio = kbase->mmap_mali(nullptr, 3 * 4096, PROT_READ | PROT_WRITE, MAP_SHARED,
                                   mali_fd, static_cast<int64_t>(qbind.out.mmap_handle));
      if (uio == MAP_FAILED || !uio) return -ENOMEM;
      sq.user_io_ptr = uio;

      if (event_bo_cpu) {
        size_t off = ((gh - 1U) * 4U + q) * 64U;
        sq.seqno_gpu_va = event_bo_va + off;
        sq.seqno_cpu_ptr = reinterpret_cast<volatile uint64_t *>(event_bo_cpu + off);
      }
      grp.subqueues.push_back(sq);
    }

    groups[gh] = std::move(grp);
    gc->group_handle = gh;
    return 0;
  }

  int group_bind_subqueues_shared_csg(void *req, const gen::KbaseCallResult &csg) override {
    return bindSubqueuesImpl(req, csg, true);
  }

  int group_bind_subqueues_split_csg(void *req, const gen::KbaseCallResult &csg) override {
    return bindSubqueuesImpl(req, csg, false);
  }

  int group_teardown_queues_and_csgs(void *req) override {
    auto *gd = static_cast<struct drm_panthor_group_destroy *>(req);
    auto it = groups.find(gd->group_handle);
    if (it == groups.end()) return 0;
    for (auto &sq : it->second.subqueues) {
      if (sq.user_io_ptr) kbase->munmap_mali(sq.user_io_ptr, 3 * 4096);
      struct kbase_ioctl_cs_queue_terminate qt{};
      qt.buffer_gpu_addr = sq.ring_gpu_va;
      kbaseIoctl(KBASE_IOCTL_CS_QUEUE_TERMINATE, &qt);
      if (sq.ring_cpu_ptr) kbase->munmap_mali(sq.ring_cpu_ptr, kRingBufSize + 4096U);
      if (sq.kbase_group_handle != it->second.primary_kbase_group) {
        struct kbase_ioctl_cs_queue_group_term gt{};
        gt.group_handle = sq.kbase_group_handle;
        kbaseIoctl(KBASE_IOCTL_CS_QUEUE_GROUP_TERMINATE, &gt);
      }
    }
    struct kbase_ioctl_cs_queue_group_term gt{};
    gt.group_handle = it->second.primary_kbase_group;
    kbaseIoctl(KBASE_IOCTL_CS_QUEUE_GROUP_TERMINATE, &gt);
    groups.erase(it);
    return 0;
  }

  int group_get_state(void *req) override {
    auto *gs = static_cast<struct drm_panthor_group_get_state *>(req);
    if (auto git0 = groups.find(gs->group_handle); git0 != groups.end()) drainKbaseNotifications(git0->second.vm_id);
    auto it = groups.find(gs->group_handle);
    gs->state = (it != groups.end()) ? it->second.fatal_state : 0U;
    gs->fatal_queues = (it != groups.end()) ? it->second.fatal_queues : 0U;
    return 0;
  }

  int submit_prescan_waits(void *req) override { (void)req; return 0; }

  int submit_normalize_streams(void *req, const gen::CsNormPolicy &policy) override {
    syncAllStagingToKbase();
    auto *gs = static_cast<struct drm_panthor_group_submit *>(req);
    auto git = groups.find(gs->group_handle);
    if (git == groups.end()) return -EINVAL;
    const auto *qsubs = reinterpret_cast<const struct drm_panthor_queue_submit *>(
        static_cast<uintptr_t>(gs->queue_submits.array));

    CsNormOptions opts{};
    opts.upgrade_sync_scope_to_system = policy.upgrade_sync_scope_to_system;
    opts.drain_deferred_sync_slot = policy.drain_deferred_sync_slot;
    opts.rewrite_tiler_heap_ops = policy.rewrite_tiler_heap_ops;
    opts.clear_finish_fragment_inc = policy.clear_finish_fragment_inc;
    opts.fix_flush_cache2_move32 = policy.fix_flush_cache2_move32;
    opts.elide_finish_cs_syncobj_load = policy.elide_finish_cs_syncobj_load;

    for (uint32_t i = 0; i < gs->queue_submits.count; ++i) {
      const auto &qs = qsubs[i];
      if (qs.queue_index >= git->second.subqueues.size()) continue;
      if (qs.stream_addr == 0ULL || qs.stream_size < sizeof(uint64_t)) continue;
      if (auto *stream_cpu = static_cast<uint64_t *>(resolvePanthorVaCpu(qs.stream_addr, qs.stream_size))) {
        CsNormStats st{};
        bool is_initial = (git->second.subqueues[qs.queue_index].emitted_jobs == 0);
        normalizeCsStream(stream_cpu, qs.stream_size, is_initial, opts, &st);
        total_sync_upgrades += st.sync_scope_upgrades;
        total_heap_rewrites += st.heap_op_rewrites + st.finish_frag_clears;
        if (is_initial && st.extracted_subq_ctx_va != 0ULL) {
          git->second.subqueues[qs.queue_index].cached_subq_ctx_va =
              translatePanthorVaToKbaseVa(st.extracted_subq_ctx_va);
        }
        alphaRenameStreamVas(stream_cpu, qs.stream_size);
      }
    }
    return 0;
  }

  int submit_stage_ring_and_kick(void *req) override {
    auto *gs = static_cast<struct drm_panthor_group_submit *>(req);
    auto git = groups.find(gs->group_handle);
    if (git == groups.end()) return -EINVAL;
    const auto *qsubs = reinterpret_cast<const struct drm_panthor_queue_submit *>(
        static_cast<uintptr_t>(gs->queue_submits.array));

    for (uint32_t i = 0; i < gs->queue_submits.count; ++i) {
      const auto &qs = qsubs[i];
      if (qs.queue_index >= git->second.subqueues.size()) continue;
      if (qs.stream_addr == 0ULL || qs.stream_size < sizeof(uint64_t)) continue;
      auto &sq = git->second.subqueues[qs.queue_index];

      uint64_t kbase_stream_va = translatePanthorVaToKbaseVa(qs.stream_addr);
      uint64_t staged[32] = {0};
      size_t slot_bytes = emitKbaseRingSlot(staged, 32, sq.cached_subq_ctx_va,
                                            git->second.active_tiler_heap_va, kbase_stream_va,
                                            qs.stream_size, sq.seqno_gpu_va, 0x00ffU,
                                            !cfg.effectiveSingleCsg());
      uint32_t ring_off = static_cast<uint32_t>(sq.insert_offset % kRingBufSize);
      if (ring_off + slot_bytes > kRingBufSize) {
        std::memset(reinterpret_cast<uint8_t *>(sq.ring_cpu_ptr) + ring_off, 0, kRingBufSize - ring_off);
        sq.insert_offset += (kRingBufSize - ring_off);
        ring_off = 0;
      }
      std::memcpy(reinterpret_cast<uint8_t *>(sq.ring_cpu_ptr) + ring_off, staged, slot_bytes);
      sq.insert_offset += slot_bytes;
      sq.emitted_jobs++;

      if (sq.user_io_ptr) {
        size_t stride_off = cfg.supportsCsgUserIo135() ? (static_cast<size_t>(sq.csi_index) * cfg.user_io_csi_stride) : 0U;
        last_user_io_insert_offset = 4096ULL + stride_off;
        auto *cs_insert = reinterpret_cast<volatile uint64_t *>(
            static_cast<uint8_t *>(sq.user_io_ptr) + 4096U);
        *cs_insert = sq.insert_offset;
        if (stride_off != 0U && stride_off < 4096U - 8U) {
          auto *cs_insert_135 = reinterpret_cast<volatile uint64_t *>(
              static_cast<uint8_t *>(sq.user_io_ptr) + 4096U + stride_off);
          *cs_insert_135 = sq.insert_offset;
        }
      }

      struct kbase_ioctl_cs_queue_kick kick{};
      kick.buffer_gpu_addr = sq.ring_gpu_va;
      if (kbaseIoctl(KBASE_IOCTL_CS_QUEUE_KICK, &kick) != 0) return -EIO;
    }
    return 0;
  }

  int submit_propagate_signals(void *req) override {
    auto *gs = static_cast<struct drm_panthor_group_submit *>(req);
    const auto *qsubs = reinterpret_cast<const struct drm_panthor_queue_submit *>(
        static_cast<uintptr_t>(gs->queue_submits.array));
    for (uint32_t i = 0; i < gs->queue_submits.count; ++i) {
      const auto *sops = reinterpret_cast<const struct drm_panthor_sync_op *>(
          static_cast<uintptr_t>(qsubs[i].syncs.array));
      for (uint32_t s = 0; s < qsubs[i].syncs.count; ++s) {
        if (sops[s].flags & DRM_PANTHOR_SYNC_OP_SIGNAL) {
          if (auto sit = syncobjs.find(sops[s].handle); sit != syncobjs.end()) {
            sit->second.value = sops[s].timeline_value ? sops[s].timeline_value : 1ULL;
          }
        }
      }
    }
    return 0;
  }

  int bo_set_label(void *req) override { (void)req; return 0; }
  int set_user_mmio_offset(void *req) override {
    auto *mo = static_cast<struct drm_panthor_set_user_mmio_offset *>(req);
    if (mo->offset != DRM_PANTHOR_USER_MMIO_OFFSET_32BIT &&
        mo->offset != DRM_PANTHOR_USER_MMIO_OFFSET_64BIT) {
      errno = EINVAL;
      return -EINVAL;
    }
    user_mmio_offset = mo->offset;
    return 0;
  }
  int bo_query_info(void *req) override {
    auto *qi = static_cast<struct drm_panthor_bo_query_info *>(req);
    qi->extra_flags = 0U;
    return 0;
  }
};

PanthorToKbaseAdapter::PanthorToKbaseAdapter(const TargetConfig &cfg,
                                             const MaliKbaseBackendOps *kbase_ops,
                                             OutputTraceRecorder *trace_rec)
    : cfg_(cfg), impl_(new Impl()) {
  impl_->cfg = cfg;
  impl_->kbase = kbase_ops;
  impl_->trace_rec = trace_rec;
}

PanthorToKbaseAdapter::~PanthorToKbaseAdapter() {
  if (impl_->mali_fd >= 0 && impl_->kbase && impl_->kbase->close_mali) {
    impl_->kbase->close_mali(impl_->mali_fd);
  }
  delete impl_;
}

int PanthorToKbaseAdapter::openDrm(const char *path, int flags, unsigned int mode) {
  (void)path; (void)flags; (void)mode;
  std::lock_guard<std::mutex> lk(impl_->mu);
  if (impl_->initKbaseContextLocked() != 0) return -1;
  int fd = impl_->next_vfd++;
  impl_->virtual_fds.insert(fd);
  return fd;
}

int PanthorToKbaseAdapter::dupDrm(int fd) {
  std::lock_guard<std::mutex> lk(impl_->mu);
  if (!impl_->virtual_fds.count(fd)) {
    errno = EBADF;
    return -1;
  }
  int new_fd = impl_->next_vfd++;
  impl_->virtual_fds.insert(new_fd);
  return new_fd;
}

int PanthorToKbaseAdapter::closeDrm(int fd) {
  std::lock_guard<std::mutex> lk(impl_->mu);
  if (!impl_->virtual_fds.erase(fd)) return -1;
  return 0;
}

bool PanthorToKbaseAdapter::isVirtualFd(int fd) const {
  std::lock_guard<std::mutex> lk(impl_->mu);
  return impl_->virtual_fds.count(fd) > 0;
}

int PanthorToKbaseAdapter::fstatDrm(int fd, void *statbuf) const {
  std::lock_guard<std::mutex> lk(impl_->mu);
  if (!impl_->virtual_fds.count(fd) || !statbuf) {
    errno = EBADF;
    return -1;
  }
  auto *st = static_cast<struct stat *>(statbuf);
  std::memset(st, 0, sizeof(*st));
  st->st_mode = S_IFCHR | 0666;
  st->st_rdev = makedev(kDrmRenderMajor, kDrmRenderMinor);
  st->st_nlink = 1;
  return 0;
}

int PanthorToKbaseAdapter::ioctlDrm(int fd, unsigned long req, void *arg) {
  std::lock_guard<std::mutex> lk(impl_->mu);
  if (!impl_->virtual_fds.count(fd)) {
    errno = EBADF;
    return -1;
  }
  const unsigned int nr = _IOC_NR(req);
  if (nr == 0xbfU) {
    auto *sc = static_cast<struct drm_syncobj_create *>(arg);
    uint32_t h = impl_->next_syncobj_handle++;
    impl_->syncobjs[h] = AdapterSyncobj{h, (sc->flags & DRM_SYNCOBJ_CREATE_SIGNALED) ? 1ULL : 0ULL};
    sc->handle = h;
    return 0;
  }
  if (nr == 0xc0U) {
    auto *sd = static_cast<struct drm_syncobj_destroy *>(arg);
    impl_->syncobjs.erase(sd->handle);
    return 0;
  }
  if (nr == 0xc1U) {
    auto *sa = static_cast<struct drm_syncobj_handle *>(arg);
    sa->fd = ::eventfd(1, EFD_NONBLOCK | EFD_CLOEXEC);
    return (sa->fd >= 0) ? 0 : -1;
  }
  if (nr == 0xc2U || nr == 0xc3U || nr == 0xc4U || nr == 0xc5U ||
      nr == 0xcaU || nr == 0xccU || nr == 0xcdU) {
    return 0;
  }
  if (nr == 0xcbU) {
    auto *ta = static_cast<struct drm_syncobj_timeline_array *>(arg);
    const auto *handles = reinterpret_cast<const uint32_t *>(static_cast<uintptr_t>(ta->handles));
    auto *points = reinterpret_cast<uint64_t *>(static_cast<uintptr_t>(ta->points));
    for (uint32_t i = 0; i < ta->count_handles; ++i) {
      auto it = impl_->syncobjs.find(handles[i]);
      points[i] = (it != impl_->syncobjs.end()) ? it->second.value : 0ULL;
    }
    return 0;
  }
  if (nr == 0x2dU) { /* DRM_IOCTL_PRIME_HANDLE_TO_FD (G-05: memfd/dma_heap backing) */
    auto *p = static_cast<struct drm_prime_handle *>(arg);
    auto it = impl_->bos.find(p->handle);
    if (it == impl_->bos.end()) { errno = ENOENT; return -1; }
    if (impl_->ensureStagingMapping(it->second) != 0 || it->second.staging_memfd < 0) {
      errno = ENOMEM; return -1;
    }
    int dupfd = ::fcntl(it->second.staging_memfd, F_DUPFD_CLOEXEC, 3);
    if (dupfd < 0) return -1;
    p->fd = dupfd;
    return 0;
  }
  if (nr == 0x2eU) { /* DRM_IOCTL_PRIME_FD_TO_HANDLE (G-05) */
    auto *p = static_cast<struct drm_prime_handle *>(arg);
    struct stat st{};
    if (::fstat(p->fd, &st) != 0) return -1;
    for (const auto &kv : impl_->bos) {
      if (kv.second.staging_ino != 0 && kv.second.staging_ino == st.st_ino) {
        p->handle = kv.first;
        return 0;
      }
    }
    int dupfd = ::fcntl(p->fd, F_DUPFD_CLOEXEC, 3);
    if (dupfd < 0) return -1;
    uint64_t sz = (static_cast<uint64_t>(st.st_size) + 4095ULL) & ~4095ULL;
    if (sz == 0) sz = 4096ULL;
    void *mem = ::mmap(nullptr, sz, PROT_READ | PROT_WRITE, MAP_SHARED, dupfd, 0);
    if (mem == MAP_FAILED) { ::close(dupfd); return -1; }
    uint32_t h = impl_->next_bo_handle++;
    uint64_t cookie = impl_->next_mmap_cookie;
    impl_->next_mmap_cookie += sz + 4096ULL;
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
    impl_->bos[h] = bo;
    impl_->cookie_to_bo[cookie] = h;
    p->handle = h;
    return 0;
  }
  if (nr == 0x09U) {
    auto *gc = static_cast<struct drm_gem_close *>(arg);
    auto it = impl_->bos.find(gc->handle);
    if (it != impl_->bos.end()) {
      if (it->second.kbase_cpu_ptr) impl_->kbase->munmap_mali(it->second.kbase_cpu_ptr, it->second.size);
      if (it->second.staging_cpu_ptr) ::munmap(it->second.staging_cpu_ptr, it->second.size);
      if (it->second.staging_memfd >= 0) ::close(it->second.staging_memfd);
      if (it->second.kbase_allocated) {
        struct kbase_ioctl_mem_free mf{it->second.kbase_gpu_va};
        impl_->kbaseIoctl(KBASE_IOCTL_MEM_FREE, &mf);
      }
      impl_->cookie_to_bo.erase(it->second.mmap_cookie);
      impl_->bos.erase(it);
    }
    return 0;
  }
  if (nr < DRM_COMMAND_BASE) return 0;
  return gen::translatePanthorIoctl(nr - DRM_COMMAND_BASE, arg, impl_->cfg, *impl_);
}

void *PanthorToKbaseAdapter::mmapDrm(void *addr, size_t len, int prot, int flags, int fd, int64_t off) {
  (void)addr; (void)prot; (void)flags;
  std::lock_guard<std::mutex> lk(impl_->mu);
  if (!impl_->virtual_fds.count(fd)) {
    errno = EBADF;
    return MAP_FAILED;
  }
  const uint64_t uoff = static_cast<uint64_t>(off);
  if (uoff == impl_->user_mmio_offset || uoff == DRM_PANTHOR_USER_MMIO_OFFSET_64BIT ||
      uoff == DRM_PANTHOR_USER_MMIO_OFFSET_32BIT) {
    return impl_->user_mmio_page ? impl_->user_mmio_page : MAP_FAILED;
  }
  auto it = impl_->cookie_to_bo.find(uoff);
  if (it == impl_->cookie_to_bo.end()) {
    errno = EINVAL;
    return MAP_FAILED;
  }
  auto &bo = impl_->bos[it->second];
  if (len > bo.size) {
    errno = EINVAL;
    return MAP_FAILED;
  }
  if (!bo.cpu_ptr) {
    if (impl_->ensureStagingMapping(bo) != 0) {
      errno = ENOMEM;
      return MAP_FAILED;
    }
  }
  return bo.cpu_ptr;
}

int PanthorToKbaseAdapter::munmapDrm(void *addr, size_t len) {
  (void)addr; (void)len;
  return 0;
}

uint64_t PanthorToKbaseAdapter::totalKbaseIoctls() const { return impl_->total_kbase_ioctls; }
uint64_t PanthorToKbaseAdapter::totalCsfSyncUpgrades() const { return impl_->total_sync_upgrades; }
uint64_t PanthorToKbaseAdapter::totalTilerHeapRewrites() const { return impl_->total_heap_rewrites; }
uint64_t PanthorToKbaseAdapter::identityArenaBase() const {
  return reinterpret_cast<uintptr_t>(impl_->identity_arena_ptr);
}
uint64_t PanthorToKbaseAdapter::execFixedBiasCount() const { return impl_->exec_fixed_bias_count; }
uint32_t PanthorToKbaseAdapter::distinctVmMaliFdCount() const {
  std::unordered_set<int> fds;
  if (impl_->mali_fd >= 0) fds.insert(impl_->mali_fd);
  for (const auto &kv : impl_->vms) {
    if (kv.second.vm_mali_fd >= 0) fds.insert(kv.second.vm_mali_fd);
  }
  return static_cast<uint32_t>(fds.size());
}
uint64_t PanthorToKbaseAdapter::lastUserIoInsertOffset() const {
  return impl_->last_user_io_insert_offset;
}

}  // namespace panthor2kbase
