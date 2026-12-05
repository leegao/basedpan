#include "panthor2kbase/panthor_adapter.h"

#include <drm.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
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

struct AdapterBo {
  uint32_t gem_handle = 0;
  uint64_t size = 0;
  uint64_t va_pages = 0;
  uint64_t committed_pages = 0;
  uint64_t kbase_cookie_or_va = 0;
  uint64_t kbase_gpu_va = 0;
  uint64_t panthor_bound_va = 0;
  uint64_t mmap_cookie = 0;
  void *cpu_ptr = nullptr;
  bool is_same_va = true;
  bool is_growable = false;
  uint32_t vm_bind_count = 0;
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

  std::unordered_map<uint32_t, uint64_t> vms;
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
  }

  ~Impl() override {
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

  void *resolvePanthorVaCpu(uint64_t panthor_va, size_t len) {
    if (AdapterBo *b = findBoByPanthorVa(panthor_va)) {
      uint64_t off = panthor_va - b->panthor_bound_va;
      if (b->cpu_ptr && off + len <= b->size) {
        return static_cast<uint8_t *>(b->cpu_ptr) + off;
      }
    }
    return nullptr;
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
              if (AdapterBo *sb = findBoByPanthorVa(spd_words[0])) {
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
      info.mmu_features = 0x00002830U;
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
      info.timestamp_frequency = 26000000ULL;
      info.current_timestamp = 1000ULL;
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
    uint64_t range = vc->user_va_range ? vc->user_va_range : (1ULL << 46);
    vms[id] = range;
    vc->id = id;
    vc->user_va_range = range;
    return 0;
  }

  int vm_destroy_logical(void *req) override {
    auto *vd = static_cast<struct drm_panthor_vm_destroy *>(req);
    vms.erase(vd->id);
    return 0;
  }

  int vm_get_state(void *req) override {
    auto *vs = static_cast<struct drm_panthor_vm_get_state *>(req);
    vs->state = DRM_PANTHOR_VM_STATE_USABLE;
    return 0;
  }

  int bo_register_handle(void *req, const gen::KbaseCallResult &alloc) override {
    auto *bc = static_cast<struct drm_panthor_bo_create *>(req);
    uint64_t aligned = (bc->size + 4095ULL) & ~4095ULL;
    if (aligned == 0) aligned = 4096ULL;
    void *cpu = kbase->mmap_mali(nullptr, aligned, PROT_READ | PROT_WRITE, MAP_SHARED,
                                 mali_fd, static_cast<int64_t>(alloc.handle_or_va));
    if (cpu == MAP_FAILED || cpu == nullptr) return -ENOMEM;

    uint32_t h = next_bo_handle++;
    uint64_t cookie = next_mmap_cookie;
    next_mmap_cookie += aligned + 4096ULL;

    AdapterBo bo{};
    bo.gem_handle = h;
    bo.size = aligned;
    bo.va_pages = aligned >> 12;
    bo.committed_pages = aligned >> 12;
    bo.kbase_cookie_or_va = alloc.handle_or_va;
    bo.kbase_gpu_va = (alloc.handle_or_va >= 0x10000000ULL) ? alloc.handle_or_va
                                                            : reinterpret_cast<uintptr_t>(cpu);
    bo.mmap_cookie = cookie;
    bo.cpu_ptr = cpu;
    bo.is_same_va = true;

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
    if (it == bos.end()) return -ENOENT;
    mo->offset = it->second.mmap_cookie;
    return 0;
  }

  int vm_bind_fixed_va(void *req) override { return vm_bind_same_va_or_alias(req); }

  int vm_bind_same_va_or_alias(void *req) override {
    auto *vb = static_cast<struct drm_panthor_vm_bind *>(req);
    const auto *ops = reinterpret_cast<const struct drm_panthor_vm_bind_op *>(
        static_cast<uintptr_t>(vb->ops.array));
    for (uint32_t i = 0; i < vb->ops.count; ++i) {
      const uint32_t op_type = ops[i].flags & DRM_PANTHOR_VM_BIND_OP_TYPE_MASK;
      if (op_type == DRM_PANTHOR_VM_BIND_OP_TYPE_MAP) {
        auto it = bos.find(ops[i].bo_handle);
        if (it != bos.end()) {
          it->second.panthor_bound_va = ops[i].va;
          it->second.vm_bind_count++;
          if (trace_rec) {
            OutputVaBindingRecord br{ops[i].bo_handle, it->second.kbase_gpu_va, ops[i].size, ops[i].flags};
            output_trace_record_va_binding(trace_rec, &br);
          }
        }
      } else if (op_type == DRM_PANTHOR_VM_BIND_OP_TYPE_UNMAP) {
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
    auto it = groups.find(gs->group_handle);
    gs->state = (it != groups.end()) ? it->second.fatal_state : 0U;
    gs->fatal_queues = (it != groups.end()) ? it->second.fatal_queues : 0U;
    return 0;
  }

  int submit_prescan_waits(void *req) override { (void)req; return 0; }

  int submit_normalize_streams(void *req, const gen::CsNormPolicy &policy) override {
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
  if (nr == 0x09U) {
    auto *gc = static_cast<struct drm_gem_close *>(arg);
    auto it = impl_->bos.find(gc->handle);
    if (it != impl_->bos.end()) {
      if (it->second.cpu_ptr) impl_->kbase->munmap_mali(it->second.cpu_ptr, it->second.size);
      struct kbase_ioctl_mem_free mf{it->second.kbase_gpu_va};
      impl_->kbaseIoctl(KBASE_IOCTL_MEM_FREE, &mf);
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
  return bo.cpu_ptr;
}

int PanthorToKbaseAdapter::munmapDrm(void *addr, size_t len) {
  (void)addr; (void)len;
  return 0;
}

uint64_t PanthorToKbaseAdapter::totalKbaseIoctls() const { return impl_->total_kbase_ioctls; }
uint64_t PanthorToKbaseAdapter::totalCsfSyncUpgrades() const { return impl_->total_sync_upgrades; }
uint64_t PanthorToKbaseAdapter::totalTilerHeapRewrites() const { return impl_->total_heap_rewrites; }

}  // namespace panthor2kbase
