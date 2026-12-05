#include "panthor2kbase/panthor_adapter.h"

#include <drm.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <map>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "mali_kbase_backend_abi.h"
#include "mali_kbase_uapi.h"
#include "panthor2kbase/csf_normalizer.h"
#include "panthor2kbase/va_mapper.h"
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
constexpr uint64_t kIdentityArenaBase = 0x100000000ULL;       /* 4 GiB */
constexpr uint64_t kIdentityArenaSize = 64ULL << 30;          /* 64 GiB PROT_NONE reservation */
constexpr uint64_t kHuskyExecFixedVaBias = 0x800100000000ULL; /* 2^47 + 4 GiB */

/* Verified Kbase GET_GPUPROPS TLV property IDs (husky mali_kbase_ioctl.h:757-796). */
constexpr uint32_t kKbasePropRawShaderPresent = 25U;
constexpr uint32_t kKbasePropRawGpuId = 55U;
constexpr uint32_t kKbasePropRawCoherencyMode = 60U;
constexpr uint32_t kKbasePropCoherencyFeatures = 63U;

struct AdapterBo {
  uint32_t gem_handle = 0;
  uint64_t size = 0;
  uint32_t flags = 0;
  uint64_t va_pages = 0;
  uint64_t committed_pages = 0;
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
  bool is_exec_fixed = false;
  bool is_growable = false;
  uint32_t vm_bind_count = 0;
};

struct AdapterVm {
  uint32_t id = 0;
  uint64_t user_va_range = 0;
  int vm_mali_fd = -1;
  bool owns_mali_fd = false;
  bool unusable = false;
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

int posixReturn(int rc) {
  if (rc < 0) {
    errno = (rc == -1 && errno != 0) ? errno : -rc;
    return -1;
  }
  return rc;
}

}  // namespace

struct PanthorToKbaseAdapter::Impl : public gen::TranslatorRuntime {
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
  uint64_t exec_fixed_bias_count = 0;
  uint64_t last_user_io_insert_offset = 0;
  uint64_t mem_alias_calls = 0;
  uint64_t mem_commit_calls = 0;
  uint64_t transitive_chunks_normalized = 0;

  /* Hardware properties probed from KBASE_IOCTL_GET_GPUPROPS (Gap E). */
  uint32_t probed_gpu_id = 0xb8020000U;
  uint32_t probed_coherency_features = 0x00000001U;
  uint64_t probed_shader_present = 0x7fULL;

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

  /* Pending cross-subqueue dependency watermark computed during submit_prescan_waits. */
  std::vector<uint64_t> pending_group_dep_seqno;
  uint32_t pending_dep_group_handle = 0;

  VaMapper va_mapper;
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
      va_mapper.trackManagedCpuRange(user_mmio_page, 4096, 0U);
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

  void probeGpuPropsLocked() {
    /* Default coherency from profile quirk when kernel TLV doesn't expose it. */
    probed_coherency_features = cfg.quirks.non_coherent_l2 ? 0x0000001FU : 0x00000001U;

    struct kbase_ioctl_get_gpuprops gp{};
    int sz = kbaseIoctl(KBASE_IOCTL_GET_GPUPROPS, &gp);
    if (sz <= 0 || sz > 65536) return;

    std::vector<uint8_t> buf(static_cast<size_t>(sz), 0U);
    gp.buffer = reinterpret_cast<uintptr_t>(buf.data());
    gp.size = static_cast<uint32_t>(buf.size());
    gp.flags = 0U;
    if (kbaseIoctl(KBASE_IOCTL_GET_GPUPROPS, &gp) < 0) return;

    /* Parse packed Kbase TLV stream: key = (prop_id << 2) | size_code (0=1B,1=2B,2=4B,3=8B). */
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
        probed_gpu_id = static_cast<uint32_t>(val);
      } else if (prop_id == kKbasePropCoherencyFeatures) {
        probed_coherency_features = static_cast<uint32_t>(val);
      } else if (prop_id == kKbasePropRawCoherencyMode && val == 31ULL) {
        /* COHERENCY_NONE (31): non-coherent L2 SoC (e.g., MT6878). */
        probed_coherency_features = 0U;
      } else if (prop_id == kKbasePropRawShaderPresent && val != 0ULL) {
        probed_shader_present = val;
      }
    }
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

    probeGpuPropsLocked();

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

  uint64_t translatePanthorVaToKbaseVa(uint32_t vm_id, uint64_t panthor_va) const {
    if (const VaMapping *m = va_mapper.findMapping(vm_id, panthor_va)) {
      const uint64_t within = panthor_va - m->va;
      if (m->kbase_va_override != 0ULL) {
        return m->kbase_va_override + within;
      }
      if (auto bit = bos.find(m->bo_handle); bit != bos.end() && bit->second.kbase_allocated) {
        return bit->second.kbase_gpu_va + m->bo_offset + within;
      }
    }
    return panthor_va;
  }

  void syncAllStagingToKbase() {
    /* Propagate only CPU-modified 8-byte words from staging_cpu_ptr into kbase_cpu_ptr
     * using staging_shadow so GPU-written sync words (SYNC_ADD64) and adapter-patched
     * descriptors (subq_ctx, SPD) in kbase_cpu_ptr are never clobbered on subsequent submits. */
    for (auto &kv : bos) {
      auto &b = kv.second;
      if (!b.staging_cpu_ptr || !b.kbase_cpu_ptr || b.staging_cpu_ptr == b.kbase_cpu_ptr) continue;
      const auto *src = static_cast<const uint8_t *>(b.staging_cpu_ptr);
      auto *dst = static_cast<uint8_t *>(b.kbase_cpu_ptr);
      if (b.staging_shadow.size() != b.size) {
        b.staging_shadow.assign(src, src + b.size);
        std::memcpy(dst, src, b.size);
        continue;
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
  }

  void *resolvePanthorVaCpu(uint32_t vm_id, uint64_t panthor_va, size_t len) {
    if (const VaMapping *m = va_mapper.findMapping(vm_id, panthor_va)) {
      auto bit = bos.find(m->bo_handle);
      if (bit != bos.end()) {
        const uint64_t off = m->bo_offset + (panthor_va - m->va);
        void *base = bit->second.kbase_cpu_ptr ? bit->second.kbase_cpu_ptr : bit->second.cpu_ptr;
        if (base && off + len <= bit->second.size) {
          return static_cast<uint8_t *>(base) + off;
        }
      }
    }
    return nullptr;
  }

  void drainKbaseNotifications(uint32_t vm_id) {
    /* G-14: Non-blocking /dev/mali0 read() fault loop for real kernel FDs. */
    int fd = vmMaliFd(vm_id);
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

  void alphaRenameSpdAtPanthorVa(uint32_t vm_id, uint64_t spd_panthor_va) {
    if (auto *spd_words = static_cast<uint64_t *>(resolvePanthorVaCpu(vm_id, spd_panthor_va, 64))) {
      /* Real 32B Valhall SPD (v11.xml:1775, G-10): Type==8 in bits[3:0], Binary at +8 (word 1). */
      if ((spd_words[0] & 0xFULL) == 8ULL) {
        if (spd_words[1] != 0ULL) {
          uint64_t kva = translatePanthorVaToKbaseVa(vm_id, spd_words[1]);
          if (kva != spd_words[1]) spd_words[1] = kva;
        }
      } else if (spd_words[0] != 0ULL) {
        uint64_t kva = translatePanthorVaToKbaseVa(vm_id, spd_words[0]);
        if (kva != spd_words[0]) spd_words[0] = kva;
      }
    }
  }

  void alphaRenameStreamVas(uint32_t vm_id, uint64_t *stream, size_t size_bytes) {
    const size_t count = size_bytes / sizeof(uint64_t);
    for (size_t i = 0; i < count; ++i) {
      const uint64_t insn = stream[i];
      const uint8_t op = static_cast<uint8_t>((insn >> 56) & 0xffU);
      if (op == 0x01U) {
        const uint64_t imm48 = insn & 0xffffffffffffULL;
        if (va_mapper.findMapping(vm_id, imm48) != nullptr) {
          const uint64_t kva = translatePanthorVaToKbaseVa(vm_id, imm48);
          stream[i] = (insn & 0xffff000000000000ULL) | (kva & 0xffffffffffffULL);
          const uint8_t dst = static_cast<uint8_t>((insn >> 48) & 0xffU);
          /* Patch embedded Binary VA inside Valhall SPD loaded into SPD_0..SPD_3 (r16,18,20,22). */
          if (dst == 16U || dst == 18U || dst == 20U || dst == 22U) {
            alphaRenameSpdAtPanthorVa(vm_id, imm48);
          }
        }
      }
    }
  }

  void redirectSubqCtxSyncobjsLocked(uint32_t vm_id, uint32_t group_handle, AdapterSubqueue &sq,
                                     uint64_t subq_ctx_panthor_va) {
    if (sq.syncobjs_redirected || subq_ctx_panthor_va == 0ULL) {
      return;
    }
    auto *ctx_words = static_cast<uint64_t *>(resolvePanthorVaCpu(vm_id, subq_ctx_panthor_va, 128));
    if (!ctx_words) return;

    if (!cfg.effectiveSingleCsg() && event_bo_cpu) {
      /* Split-CSG: all subqueues in the same group share ONE 64-byte-isolated slice in
       * event_bo (BASE_MEM_CSF_EVENT) so cross-CSG System-scope syncs wake sibling subqueues
       * cleanly without 0x88 shareability faults. */
      const size_t slice_off = 32768U + (group_handle - 1U) * 256U;
      if (slice_off + 256U <= 16U * 4096U) {
        uint64_t old_syncobjs_va = ctx_words[0];
        if (old_syncobjs_va != 0ULL && va_mapper.findMapping(vm_id, old_syncobjs_va) != nullptr) {
          if (void *old_cpu = resolvePanthorVaCpu(vm_id, old_syncobjs_va, 64)) {
            std::memcpy(event_bo_cpu + slice_off, old_cpu, 64);
          }
          ctx_words[0] = event_bo_va + slice_off;
        }
      }
    }

    /* Alpha-rename any remaining Panthor VA pointers inside subq_ctx (syncobjs, ringbuf, etc.)
     * so LOAD_MULTIPLE [r90 + off] loads valid Kbase GPU VAs under non-identity stub VAs. */
    for (size_t w = 0; w < 16U; ++w) {
      if (ctx_words[w] != 0ULL && va_mapper.findMapping(vm_id, ctx_words[w]) != nullptr) {
        ctx_words[w] = translatePanthorVaToKbaseVa(vm_id, ctx_words[w]);
      }
    }
    sq.syncobjs_redirected = true;
  }

  int emitKbaseChain(std::initializer_list<gen::KbaseOpId> chain, void *req,
                     gen::KbaseCallResult *out) override {
    for (gen::KbaseOpId op : chain) {
      switch (op) {
        case gen::KbaseOpId::kMEM_ALLOC_EX:
        case gen::KbaseOpId::kMEM_ALLOC: {
          auto *bc = static_cast<struct drm_panthor_bo_create *>(req);
          const int target_fd = vmMaliFd(bc->exclusive_vm_id);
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
            if (kbaseIoctlOnFd(target_fd, KBASE_IOCTL_MEM_ALLOC_EX, &ma) == 0) {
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
            if (kbaseIoctlOnFd(target_fd, KBASE_IOCTL_MEM_ALLOC, &ma) == 0) {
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
          const int target_fd = vmMaliFd(hc->vm_id);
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
            if (kbaseIoctlOnFd(target_fd, KBASE_IOCTL_CS_TILER_HEAP_INIT, &hi) == 0) {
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
            if (kbaseIoctlOnFd(target_fd, KBASE_IOCTL_CS_TILER_HEAP_INIT_1_13, &hi) == 0) {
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
            kbaseIoctlOnFd(it->second.vm_mali_fd, KBASE_IOCTL_CS_TILER_HEAP_TERM, &ht);
          }
          return 0;
        }
        case gen::KbaseOpId::kCS_QUEUE_GROUP_CREATE_1_18:
        case gen::KbaseOpId::kCS_QUEUE_GROUP_CREATE_64:
        case gen::KbaseOpId::kCS_QUEUE_GROUP_CREATE_112:
        case gen::KbaseOpId::kCS_QUEUE_GROUP_CREATE_1_6: {
          auto *gc = static_cast<struct drm_panthor_group_create *>(req);
          const int target_fd = vmMaliFd(gc->vm_id);
          uint64_t tmask = gc->tiler_core_mask ? gc->tiler_core_mask : 1ULL;
          uint64_t fmask = gc->fragment_core_mask ? gc->fragment_core_mask : 0x7fULL;
          uint64_t cmask = gc->compute_core_mask ? gc->compute_core_mask : 0x7fULL;
          uint8_t cs_min = static_cast<uint8_t>(gc->queues.count ? gc->queues.count : 1U);
          if (op == gen::KbaseOpId::kCS_QUEUE_GROUP_CREATE_112) {
            union kbase_ioctl_cs_queue_group_create_112 c{};
            c.in.tiler_mask = tmask;
            c.in.fragment_mask = fmask;
            c.in.compute_mask = cmask;
            c.in.cs_min = cs_min;
            c.in.priority = 1;
            c.in.tiler_max = 1;
            c.in.fragment_max = 7;
            c.in.compute_max = 7;
            c.in.csi_handlers = 1;
            if (kbaseIoctlOnFd(target_fd, KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_112, &c) == 0) {
              out->group_handle = c.out.group_handle;
              out->selected_layout_bytes = 112;
              return 0;
            }
          } else if (op == gen::KbaseOpId::kCS_QUEUE_GROUP_CREATE_1_18) {
            union kbase_ioctl_cs_queue_group_create_1_18 c{};
            c.in.tiler_mask = tmask;
            c.in.fragment_mask = fmask;
            c.in.compute_mask = cmask;
            c.in.cs_min = cs_min;
            c.in.priority = 1;
            c.in.tiler_max = 1;
            c.in.fragment_max = 7;
            c.in.compute_max = 7;
            c.in.csi_handlers = 1;
            if (kbaseIoctlOnFd(target_fd, KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_1_18, &c) == 0) {
              out->group_handle = c.out.group_handle;
              out->selected_layout_bytes = 40;
              return 0;
            }
          } else if (op == gen::KbaseOpId::kCS_QUEUE_GROUP_CREATE_64) {
            union kbase_ioctl_cs_queue_group_create_64 c{};
            c.in.tiler_mask = tmask;
            c.in.fragment_mask = fmask;
            c.in.compute_mask = cmask;
            c.in.cs_min = cs_min;
            c.in.priority = 1;
            c.in.tiler_max = 1;
            c.in.fragment_max = 7;
            c.in.compute_max = 7;
            c.in.csi_handlers = 1;
            if (kbaseIoctlOnFd(target_fd, KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_64, &c) == 0) {
              out->group_handle = c.out.group_handle;
              out->selected_layout_bytes = 64;
              return 0;
            }
          } else if (op == gen::KbaseOpId::kCS_QUEUE_GROUP_CREATE_1_6) {
            union kbase_ioctl_cs_queue_group_create_1_6 c{};
            c.in.tiler_mask = tmask;
            c.in.fragment_mask = fmask;
            c.in.compute_mask = cmask;
            c.in.cs_min = cs_min;
            c.in.priority = 1;
            c.in.tiler_max = 1;
            c.in.fragment_max = 7;
            c.in.compute_max = 7;
            if (kbaseIoctlOnFd(target_fd, KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_1_6, &c) == 0) {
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
            if (it != bos.end() && it->second.cpu_ptr && it->second.kbase_allocated) {
              struct kbase_ioctl_mem_sync ms{};
              ms.handle = it->second.kbase_gpu_va;
              ms.user_addr = reinterpret_cast<uintptr_t>(it->second.cpu_ptr) + ops[i].offset;
              ms.size = ops[i].size;
              ms.type = (ops[i].type == DRM_PANTHOR_BO_SYNC_CPU_CACHE_FLUSH) ? 1U : 3U;
              kbaseIoctlOnFd(it->second.kbase_mali_fd >= 0 ? it->second.kbase_mali_fd : mali_fd,
                             KBASE_IOCTL_MEM_SYNC, &ms);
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
      info.gpu_id = probed_gpu_id;
      info.csf_id = (1U << 24) | (3U << 16) | (8U << 8) | 8U;
      info.l2_features = 0x07130206U;
      info.tiler_features = 0x00000809U;
      info.mem_features = 0x00000001U;
      info.mmu_features = 0x0000282AU; /* 42-bit VA for Hybrid SAME_VA arena (G-01) */
      info.thread_features = 0x0a040400U;
      info.max_threads = 2048U;
      info.thread_max_workgroup_size = 1024U;
      info.thread_max_barrier_size = 1024U;
      info.coherency_features = probed_coherency_features;
      info.texture_features[0] = 0xc1fe001eU;
      info.texture_features[1] = 0x00000003U;
      info.as_present = 0xffU;
      info.shader_present = probed_shader_present;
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
      if (!q->pointer)
        q->size = sizeof(info);
      else
        std::memcpy(reinterpret_cast<void *>(static_cast<uintptr_t>(q->pointer)), &info,
                    std::min<size_t>(q->size, sizeof(info)));
    } else if (q->type == DRM_PANTHOR_DEV_QUERY_TIMESTAMP_INFO) {
      struct drm_panthor_timestamp_info info{};
      struct timespec ts{};
      clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
      uint64_t ns =
          static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
      info.timestamp_frequency = 26000000ULL;
      info.current_timestamp = (ns / 1000ULL) * 26ULL;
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

  int vm_create_logical(void *req) override {
    auto *vc = static_cast<struct drm_panthor_vm_create *>(req);
    uint32_t id = next_vm_id++;
    /* Gap B: align default/clamped user_va_range with the reserved PROT_NONE arena
     * [4 GiB, 68 GiB) so every NOEXEC VA falls inside the identity arena. */
    const uint64_t max_arena_va =
        identity_arena_ptr ? (kIdentityArenaBase + kIdentityArenaSize) : (1ULL << 41);
    uint64_t range = vc->user_va_range ? std::min<uint64_t>(vc->user_va_range, max_arena_va)
                                       : max_arena_va;
    AdapterVm vm{};
    vm.id = id;
    vm.user_va_range = range;
    /* G-04 + Gap A: Multi-VM isolation (Phi_vm: VmId -> Fd_K). VM 1 reuses primary mali_fd;
     * additional VMs open a dedicated /dev/mali0 FD and all subsequent allocations/CSGs
     * for that VM route through vm.vm_mali_fd. */
    if (id == 1U || !kbase || !kbase->open_mali) {
      vm.vm_mali_fd = mali_fd;
      vm.owns_mali_fd = false;
    } else {
      int extra_fd = kbase->open_mali("/dev/mali0", 2, 0);
      if (extra_fd >= 0) {
        struct kbase_ioctl_version_check vchk{cfg.version.major, cfg.version.minor};
        kbaseIoctlOnFd(extra_fd, KBASE_IOCTL_VERSION_CHECK, &vchk);
        struct kbase_ioctl_set_flags sf{0U};
        kbaseIoctlOnFd(extra_fd, KBASE_IOCTL_SET_FLAGS, &sf);
        vm.vm_mali_fd = extra_fd;
        vm.owns_mali_fd = true;
      } else {
        vm.vm_mali_fd = mali_fd;
        vm.owns_mali_fd = false;
      }
    }
    vms[id] = std::move(vm);
    va_mapper.createVm(id);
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
      va_mapper.destroyVm(vd->id);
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
      va_mapper.trackManagedCpuRange(mem, bo.size, bo.gem_handle);
    }
    return 0;
  }

  int bo_register_deferred(void *req) override {
    auto *bc = static_cast<struct drm_panthor_bo_create *>(req);
    /* G-16: panthor_drv.c:1054 rejects NO_MMAP | WB_MMAP with -EINVAL */
    if ((bc->flags & DRM_PANTHOR_BO_NO_MMAP) && (bc->flags & DRM_PANTHOR_BO_WB_MMAP)) {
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

  int ensureBoCommittedLocked(AdapterBo &bo) {
    if (!bo.kbase_allocated || !bo.is_growable || bo.committed_pages >= bo.va_pages) {
      return 0;
    }
    struct kbase_ioctl_mem_commit mc{};
    mc.gpu_addr = bo.kbase_gpu_va;
    mc.pages = bo.va_pages;
    int target_fd = (bo.kbase_mali_fd >= 0) ? bo.kbase_mali_fd : mali_fd;
    int rc = kbaseIoctlOnFd(target_fd, KBASE_IOCTL_MEM_COMMIT, &mc);
    mem_commit_calls++;
    if (rc == 0) {
      bo.committed_pages = bo.va_pages;
    }
    return rc;
  }

  int bo_ensure_committed(void *req) override {
    auto *mo = static_cast<struct drm_panthor_bo_mmap_offset *>(req);
    auto it = bos.find(mo->handle);
    if (it == bos.end()) return -ENOENT;
    return ensureBoCommittedLocked(it->second);
  }

  int bo_assign_mmap_cookie(void *req) override {
    auto *mo = static_cast<struct drm_panthor_bo_mmap_offset *>(req);
    auto it = bos.find(mo->handle);
    if (it == bos.end()) return -ENOENT;
    /* G-15: panthor_drv.c:1095 returns -EPERM on DRM_PANTHOR_BO_NO_MMAP */
    if (it->second.flags & DRM_PANTHOR_BO_NO_MMAP) {
      return -EPERM;
    }
    mo->offset = it->second.mmap_cookie;
    return 0;
  }

  int materializeKbaseBoLocked(uint32_t vm_id, AdapterBo &bo, uint64_t panthor_va,
                               uint32_t bind_flags) {
    if (bo.kbase_allocated) return 0;
    const int target_fd = vmMaliFd(vm_id);
    const bool is_noexec = (bind_flags & DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC) != 0U;
    const bool is_uncached = (bind_flags & DRM_PANTHOR_VM_BIND_OP_MAP_UNCACHED) != 0U;
    uint64_t kflags = BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_CPU_WR | BASE_MEM_PROT_GPU_RD |
                      BASE_MEM_COHERENT_LOCAL;
    /* Enforce Mali W^X: GPU_WR is only valid on NOEXEC mappings, never with PROT_GPU_EX. */
    if (is_noexec && !(bind_flags & DRM_PANTHOR_VM_BIND_OP_MAP_READONLY)) {
      kflags |= BASE_MEM_PROT_GPU_WR;
    }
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
        if (kbaseIoctlOnFd(target_fd, KBASE_IOCTL_MEM_ALLOC_EX, &ma) == 0) {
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
        if (kbaseIoctlOnFd(target_fd, KBASE_IOCTL_MEM_ALLOC, &ma) != 0) return -ENOMEM;
        out_va = ma.out.gpu_va;
        bo.is_same_va = false;
      }
    } else {
      /* NOEXEC: Hybrid SAME_VA inside pre-reserved identity arena [4 GiB, 68 GiB) */
      kflags |= BASE_MEM_SAME_VA;
      if (cfg.supportsMemAllocEx()) {
        union kbase_ioctl_mem_alloc_ex ma{};
        ma.in.va_pages = bo.va_pages;
        ma.in.commit_pages = bo.committed_pages;
        ma.in.flags = kflags;
        if (kbaseIoctlOnFd(target_fd, KBASE_IOCTL_MEM_ALLOC_EX, &ma) == 0) out_va = ma.out.gpu_va;
      }
      if (out_va == 0) {
        union kbase_ioctl_mem_alloc ma{};
        ma.in.va_pages = bo.va_pages;
        ma.in.commit_pages = bo.committed_pages;
        ma.in.flags = kflags;
        if (kbaseIoctlOnFd(target_fd, KBASE_IOCTL_MEM_ALLOC, &ma) != 0) return -ENOMEM;
        out_va = ma.out.gpu_va;
      }
      bo.is_same_va = true;
    }

    /* Gap B: for SAME_VA BOs inside the pre-reserved PROT_NONE identity arena, request
     * MAP_FIXED at panthor_va so real mali_kbase.ko establishes identity BDA pointers;
     * fall back cleanly to nullptr + MAP_SHARED if the emulator/stub rejects MAP_FIXED. */
    void *kcpu = MAP_FAILED;
    const bool in_identity_arena =
        bo.is_same_va && identity_arena_ptr != nullptr && panthor_va >= kIdentityArenaBase &&
        panthor_va + bo.size <= kIdentityArenaBase + kIdentityArenaSize;
    if (in_identity_arena) {
      kcpu = kbase->mmap_mali(reinterpret_cast<void *>(static_cast<uintptr_t>(panthor_va)),
                              bo.size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, target_fd,
                              static_cast<int64_t>(out_va));
    }
    if (kcpu == MAP_FAILED || !kcpu) {
      kcpu = kbase->mmap_mali(nullptr, bo.size, PROT_READ | PROT_WRITE, MAP_SHARED, target_fd,
                              static_cast<int64_t>(out_va));
    }
    if (kcpu == MAP_FAILED || !kcpu) {
      /* In-process kbase_emu_stub may not back EXEC_FIXED_VA with mmap_mali; fall back cleanly. */
      union kbase_ioctl_mem_alloc ma{};
      ma.in.va_pages = bo.va_pages;
      ma.in.commit_pages = bo.committed_pages;
      ma.in.flags = BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_CPU_WR | BASE_MEM_PROT_GPU_RD |
                    BASE_MEM_PROT_GPU_WR | BASE_MEM_SAME_VA | BASE_MEM_COHERENT_LOCAL;
      if (kbaseIoctlOnFd(target_fd, KBASE_IOCTL_MEM_ALLOC, &ma) != 0) return -ENOMEM;
      out_va = ma.out.gpu_va;
      kcpu = kbase->mmap_mali(nullptr, bo.size, PROT_READ | PROT_WRITE, MAP_SHARED, target_fd,
                              static_cast<int64_t>(out_va));
      if (kcpu == MAP_FAILED || !kcpu) return -ENOMEM;
    }

    bo.kbase_mali_fd = target_fd;
    bo.kbase_cookie_or_va = out_va;
    bo.kbase_gpu_va = (out_va >= 0x10000000ULL) ? out_va : reinterpret_cast<uintptr_t>(kcpu);
    bo.kbase_cpu_ptr = kcpu;
    bo.kbase_allocated = true;
    va_mapper.trackManagedCpuRange(kcpu, bo.size, bo.gem_handle);
    if (bo.staging_cpu_ptr) {
      const auto *src = static_cast<const uint8_t *>(bo.staging_cpu_ptr);
      bo.staging_shadow.assign(src, src + bo.size);
      std::memcpy(kcpu, src, bo.size);
    } else {
      bo.cpu_ptr = kcpu;
    }
    return 0;
  }

  /* Gap C: Detect and execute KBASE_IOCTL_MEM_ALIAS for PanVK's 2x circular ringbuffer. */
  uint64_t tryBindCircularAliasLocked(uint32_t vm_id, AdapterBo &bo, uint64_t va0, uint64_t size) {
    ensureBoCommittedLocked(bo);
    const uint64_t pages = size >> 12;
    if (pages == 0ULL) return 0ULL;
    const int target_fd = vmMaliFd(vm_id);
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
    mem_alias_calls++;
    if (kbaseIoctlOnFd(target_fd, KBASE_IOCTL_MEM_ALIAS, &ma) != 0) {
      return 0ULL;
    }
    /* Retry up to 16 times if mmap straddles a 4 GiB boundary (Hazard 3). */
    void *alias_hint =
        (identity_arena_ptr && va0 >= kIdentityArenaBase &&
         va0 + 2ULL * size <= kIdentityArenaBase + kIdentityArenaSize)
            ? reinterpret_cast<void *>(static_cast<uintptr_t>(va0))
            : nullptr;
    int mflags = alias_hint ? (MAP_SHARED | MAP_FIXED) : MAP_SHARED;
    void *p = kbase->mmap_mali(alias_hint, 2ULL * size, PROT_READ | PROT_WRITE, mflags, target_fd,
                               static_cast<int64_t>(ma.out.gpu_va));
    if (p == MAP_FAILED || !p) {
      p = kbase->mmap_mali(nullptr, 2ULL * size, PROT_READ | PROT_WRITE, MAP_SHARED, target_fd,
                           static_cast<int64_t>(ma.out.gpu_va));
    }
    if (p == MAP_FAILED || !p) return 0ULL;
    va_mapper.trackManagedCpuRange(p, 2ULL * size, bo.gem_handle);
    uint64_t alias_va = (ma.out.gpu_va >= 0x10000000ULL) ? ma.out.gpu_va
                                                         : reinterpret_cast<uintptr_t>(p);
    return alias_va;
  }

  int vm_bind_fixed_va(void *req) override { return vm_bind_same_va_or_alias(req); }

  int vm_bind_same_va_or_alias(void *req) override {
    auto *vb = static_cast<struct drm_panthor_vm_bind *>(req);
    auto vit = vms.find(vb->vm_id);
    if (vit == vms.end()) return -EINVAL;
    const bool is_async = (vb->flags & DRM_PANTHOR_VM_BIND_ASYNC) != 0U;
    const auto *ops = reinterpret_cast<const struct drm_panthor_vm_bind_op *>(
        static_cast<uintptr_t>(vb->ops.array));
    /* G-11 & G-13: Validate VM_BIND_ASYNC sync constraints and OP_MAP_SPARSE */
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

      /* Gap C: Detect contiguous 2x circular ringbuffer alias pattern. */
      if (op_type == DRM_PANTHOR_VM_BIND_OP_TYPE_MAP &&
          !(ops[i].flags & DRM_PANTHOR_VM_BIND_OP_MAP_SPARSE) && i + 1U < vb->ops.count) {
        const uint32_t next_type = ops[i + 1U].flags & DRM_PANTHOR_VM_BIND_OP_TYPE_MASK;
        if (next_type == DRM_PANTHOR_VM_BIND_OP_TYPE_MAP &&
            !(ops[i + 1U].flags & DRM_PANTHOR_VM_BIND_OP_MAP_SPARSE) &&
            ops[i].bo_handle != 0U && ops[i].bo_handle == ops[i + 1U].bo_handle &&
            ops[i].bo_offset == 0ULL && ops[i + 1U].bo_offset == 0ULL &&
            ops[i].size == ops[i + 1U].size && ops[i + 1U].va == ops[i].va + ops[i].size) {
          auto bit = bos.find(ops[i].bo_handle);
          if (bit != bos.end()) {
            int rc = materializeKbaseBoLocked(vb->vm_id, bit->second, ops[i].va, ops[i].flags);
            if (rc != 0) return rc;
            uint64_t alias_va =
                tryBindCircularAliasLocked(vb->vm_id, bit->second, ops[i].va, ops[i].size);
            VaMapping m0{ops[i].va, ops[i].size, ops[i].bo_handle, 0ULL, alias_va, ops[i].flags};
            VaMapping m1{ops[i + 1U].va, ops[i + 1U].size, ops[i + 1U].bo_handle, 0ULL,
                         alias_va ? (alias_va + ops[i].size) : 0ULL, ops[i + 1U].flags};
            va_mapper.mapRange(vb->vm_id, m0);
            va_mapper.mapRange(vb->vm_id, m1);
            bit->second.vm_bind_count = va_mapper.countMappingsForBo(bit->first);
            if (trace_rec) {
              uint64_t rec_va = alias_va ? alias_va : bit->second.kbase_gpu_va;
              OutputVaBindingRecord br{ops[i].bo_handle, rec_va, ops[i].size, ops[i].flags};
              output_trace_record_va_binding(trace_rec, &br);
            }
            /* Signal any syncops attached to either op in the pair. */
            for (uint32_t pair_idx = i; pair_idx <= i + 1U; ++pair_idx) {
              const auto *sops = reinterpret_cast<const struct drm_panthor_sync_op *>(
                  static_cast<uintptr_t>(ops[pair_idx].syncs.array));
              for (uint32_t s = 0; s < ops[pair_idx].syncs.count; ++s) {
                if (sops[s].flags & DRM_PANTHOR_SYNC_OP_SIGNAL) {
                  if (auto sit = syncobjs.find(sops[s].handle); sit != syncobjs.end()) {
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
        VaMapping m{ops[i].va, ops[i].size, ops[i].bo_handle, ops[i].bo_offset, 0ULL,
                    ops[i].flags};
        va_mapper.mapRange(vb->vm_id, m);
        if (!(ops[i].flags & DRM_PANTHOR_VM_BIND_OP_MAP_SPARSE)) {
          auto it = bos.find(ops[i].bo_handle);
          if (it != bos.end()) {
            int rc = materializeKbaseBoLocked(vb->vm_id, it->second, ops[i].va, ops[i].flags);
            if (rc != 0) return rc;
            it->second.vm_bind_count = va_mapper.countMappingsForBo(it->first);
            if (trace_rec) {
              OutputVaBindingRecord br{ops[i].bo_handle, it->second.kbase_gpu_va, ops[i].size,
                                       ops[i].flags};
              output_trace_record_va_binding(trace_rec, &br);
            }
          }
        }
      } else if (op_type == DRM_PANTHOR_VM_BIND_OP_TYPE_UNMAP) {
        std::vector<uint32_t> touched_bos;
        va_mapper.unmapRange(vb->vm_id, ops[i].va, ops[i].size, &touched_bos);
        for (uint32_t bh : touched_bos) {
          if (auto bit = bos.find(bh); bit != bos.end()) {
            bit->second.vm_bind_count = va_mapper.countMappingsForBo(bh);
          }
        }
      }

      const auto *sops = reinterpret_cast<const struct drm_panthor_sync_op *>(
          static_cast<uintptr_t>(ops[i].syncs.array));
      for (uint32_t s = 0; s < ops[i].syncs.count; ++s) {
        if (sops[s].flags & DRM_PANTHOR_SYNC_OP_SIGNAL) {
          if (auto sit = syncobjs.find(sops[s].handle); sit != syncobjs.end()) {
            uint64_t tv = sops[s].timeline_value ? sops[s].timeline_value : 1ULL;
            sit->second.value = std::max(sit->second.value, tv);
            sit->second.submitted = std::max(sit->second.submitted, tv);
          }
        }
      }
    }
    sync_cv.notify_all();
    return 0;
  }

  int tiler_heap_register(void *req, const gen::KbaseCallResult &init) override {
    auto *hc = static_cast<struct drm_panthor_tiler_heap_create *>(req);
    uint32_t h = next_heap_handle++;
    heaps[h] = AdapterHeap{h, hc->vm_id, vmMaliFd(hc->vm_id), init.handle_or_va, init.aux_va};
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
    const int target_fd = vmMaliFd(gc->vm_id);
    uint32_t gh = next_group_handle++;
    AdapterGroup grp{};
    grp.group_handle = gh;
    grp.primary_kbase_group = csg.group_handle;
    grp.vm_id = gc->vm_id;
    grp.vm_mali_fd = target_fd;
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
      if (kbaseIoctlOnFd(target_fd, KBASE_IOCTL_MEM_ALLOC, &ma) != 0) return -ENOMEM;
      void *rcpu = kbase->mmap_mali(nullptr, kRingBufSize + 4096U, PROT_READ | PROT_WRITE,
                                    MAP_SHARED, target_fd, static_cast<int64_t>(ma.out.gpu_va));
      if (rcpu == MAP_FAILED || !rcpu) return -ENOMEM;
      std::memset(rcpu, 0, kRingBufSize + 4096U);
      sq.ring_cpu_ptr = static_cast<uint64_t *>(rcpu);
      sq.ring_gpu_va = (ma.out.gpu_va >= 0x10000000ULL) ? ma.out.gpu_va
                                                        : reinterpret_cast<uintptr_t>(rcpu);

      struct kbase_ioctl_cs_queue_register qreg{};
      qreg.buffer_gpu_addr = sq.ring_gpu_va;
      qreg.buffer_size = kRingBufSize;
      qreg.priority = 1;
      if (kbaseIoctlOnFd(target_fd, KBASE_IOCTL_CS_QUEUE_REGISTER, &qreg) != 0) return -EIO;

      uint8_t target_csg = csg.group_handle;
      uint8_t target_csi = static_cast<uint8_t>(q);
      if (!shared_csg && q > 0) {
        gen::KbaseCallResult extra_csg{};
        if (emitKbaseChain({gen::KbaseOpId::kCS_QUEUE_GROUP_CREATE_1_18,
                            gen::KbaseOpId::kCS_QUEUE_GROUP_CREATE_64,
                            gen::KbaseOpId::kCS_QUEUE_GROUP_CREATE_112,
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
      if (kbaseIoctlOnFd(target_fd, KBASE_IOCTL_CS_QUEUE_BIND, &qbind) != 0) return -EIO;

      void *uio = kbase->mmap_mali(nullptr, 3 * 4096, PROT_READ | PROT_WRITE, MAP_SHARED,
                                   target_fd, static_cast<int64_t>(qbind.out.mmap_handle));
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
    const int target_fd = (it->second.vm_mali_fd >= 0) ? it->second.vm_mali_fd : mali_fd;
    for (auto &sq : it->second.subqueues) {
      if (sq.user_io_ptr) kbase->munmap_mali(sq.user_io_ptr, 3 * 4096);
      struct kbase_ioctl_cs_queue_terminate qt{};
      qt.buffer_gpu_addr = sq.ring_gpu_va;
      kbaseIoctlOnFd(target_fd, KBASE_IOCTL_CS_QUEUE_TERMINATE, &qt);
      if (sq.ring_cpu_ptr) kbase->munmap_mali(sq.ring_cpu_ptr, kRingBufSize + 4096U);
      if (sq.kbase_group_handle != it->second.primary_kbase_group) {
        struct kbase_ioctl_cs_queue_group_term gt{};
        gt.group_handle = sq.kbase_group_handle;
        kbaseIoctlOnFd(target_fd, KBASE_IOCTL_CS_QUEUE_GROUP_TERMINATE, &gt);
      }
    }
    struct kbase_ioctl_cs_queue_group_term gt{};
    gt.group_handle = it->second.primary_kbase_group;
    kbaseIoctlOnFd(target_fd, KBASE_IOCTL_CS_QUEUE_GROUP_TERMINATE, &gt);
    groups.erase(it);
    return 0;
  }

  int group_get_state(void *req) override {
    auto *gs = static_cast<struct drm_panthor_group_get_state *>(req);
    if (auto git0 = groups.find(gs->group_handle); git0 != groups.end()) {
      drainKbaseNotifications(git0->second.vm_id);
    }
    auto it = groups.find(gs->group_handle);
    gs->state = (it != groups.end()) ? it->second.fatal_state : 0U;
    gs->fatal_queues = (it != groups.end()) ? it->second.fatal_queues : 0U;
    return 0;
  }

  int submit_prescan_waits(void *req) override {
    /* Pass 1 of two-pass cross-subqueue dependency propagation (Hazard 9). */
    auto *gs = static_cast<struct drm_panthor_group_submit *>(req);
    auto git = groups.find(gs->group_handle);
    if (git == groups.end()) return -EINVAL;
    pending_dep_group_handle = gs->group_handle;
    pending_group_dep_seqno.assign(git->second.subqueues.size(), 0ULL);
    for (size_t q = 0; q < git->second.subqueues.size(); ++q) {
      pending_group_dep_seqno[q] = git->second.subqueues[q].emitted_jobs;
    }
    const auto *qsubs = reinterpret_cast<const struct drm_panthor_queue_submit *>(
        static_cast<uintptr_t>(gs->queue_submits.array));
    for (uint32_t i = 0; i < gs->queue_submits.count; ++i) {
      const auto *sops = reinterpret_cast<const struct drm_panthor_sync_op *>(
          static_cast<uintptr_t>(qsubs[i].syncs.array));
      for (uint32_t s = 0; s < qsubs[i].syncs.count; ++s) {
        if ((sops[s].flags & DRM_PANTHOR_SYNC_OP_SIGNAL) == 0U) {
          if (auto sit = syncobjs.find(sops[s].handle);
              sit != syncobjs.end() && sit->second.dep_group == gs->group_handle) {
            for (size_t q = 0; q < std::min(pending_group_dep_seqno.size(),
                                            sit->second.dep_subq_seqno.size());
                 ++q) {
              pending_group_dep_seqno[q] =
                  std::max(pending_group_dep_seqno[q], sit->second.dep_subq_seqno[q]);
            }
          }
        }
      }
    }
    return 0;
  }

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

    struct WorklistCtx {
      Impl *self;
      uint32_t vm_id;
    };
    WorklistCtx wctx{this, git->second.vm_id};

    auto resolveCb = [](uint64_t pva, size_t len, void *ud) -> void * {
      auto *c = static_cast<WorklistCtx *>(ud);
      return c->self->resolvePanthorVaCpu(c->vm_id, pva, len);
    };
    auto postVisitCb = [](uint64_t /*pva*/, uint64_t *chunk_cpu, size_t len, uint32_t /*depth*/,
                          void *ud) {
      auto *c = static_cast<WorklistCtx *>(ud);
      c->self->alphaRenameStreamVas(c->vm_id, chunk_cpu, len);
    };

    for (uint32_t i = 0; i < gs->queue_submits.count; ++i) {
      const auto &qs = qsubs[i];
      if (qs.queue_index >= git->second.subqueues.size()) continue;
      if (qs.stream_addr == 0ULL || qs.stream_size < sizeof(uint64_t)) continue;
      auto &sq = git->second.subqueues[qs.queue_index];
      CsNormStats st{};
      bool is_initial = (sq.emitted_jobs == 0);
      normalizeCsStreamWorklist(qs.stream_addr, qs.stream_size, is_initial, opts, resolveCb, &wctx,
                                postVisitCb, &wctx, &st);
      total_sync_upgrades += st.sync_scope_upgrades;
      total_heap_rewrites += st.heap_op_rewrites + st.finish_frag_clears;
      transitive_chunks_normalized += st.chunks_visited;
      if (st.extracted_subq_ctx_reg == 90U && st.extracted_subq_ctx_va != 0ULL) {
        redirectSubqCtxSyncobjsLocked(git->second.vm_id, git->second.group_handle, sq,
                                      st.extracted_subq_ctx_va);
        sq.cached_subq_ctx_va =
            translatePanthorVaToKbaseVa(git->second.vm_id, st.extracted_subq_ctx_va);
      }
    }
    return 0;
  }

  int submit_stage_ring_and_kick(void *req) override {
    auto *gs = static_cast<struct drm_panthor_group_submit *>(req);
    auto git = groups.find(gs->group_handle);
    if (git == groups.end()) return -EINVAL;
    const int target_fd = (git->second.vm_mali_fd >= 0) ? git->second.vm_mali_fd : mali_fd;
    const auto *qsubs = reinterpret_cast<const struct drm_panthor_queue_submit *>(
        static_cast<uintptr_t>(gs->queue_submits.array));

    for (uint32_t i = 0; i < gs->queue_submits.count; ++i) {
      const auto &qs = qsubs[i];
      if (qs.queue_index >= git->second.subqueues.size()) continue;
      if (qs.stream_addr == 0ULL || qs.stream_size < sizeof(uint64_t)) continue;
      auto &sq = git->second.subqueues[qs.queue_index];

      uint64_t kbase_stream_va = translatePanthorVaToKbaseVa(git->second.vm_id, qs.stream_addr);
      uint64_t staged[32] = {0};
      size_t slot_bytes = emitKbaseRingSlot(staged, 32, sq.cached_subq_ctx_va,
                                            git->second.active_tiler_heap_va, kbase_stream_va,
                                            qs.stream_size, sq.seqno_gpu_va, 0x00ffU,
                                            !cfg.effectiveSingleCsg());
      uint32_t ring_off = static_cast<uint32_t>(sq.insert_offset % kRingBufSize);
      if (ring_off + slot_bytes > kRingBufSize) {
        std::memset(reinterpret_cast<uint8_t *>(sq.ring_cpu_ptr) + ring_off, 0,
                    kRingBufSize - ring_off);
        sq.insert_offset += (kRingBufSize - ring_off);
        ring_off = 0;
      }
      std::memcpy(reinterpret_cast<uint8_t *>(sq.ring_cpu_ptr) + ring_off, staged, slot_bytes);
      sq.insert_offset += slot_bytes;
      sq.emitted_jobs++;
      if (qs.queue_index < pending_group_dep_seqno.size()) {
        pending_group_dep_seqno[qs.queue_index] =
            std::max(pending_group_dep_seqno[qs.queue_index], sq.emitted_jobs);
      }

      if (sq.user_io_ptr) {
        size_t stride_off = cfg.supportsCsgUserIo135()
                                ? (static_cast<size_t>(sq.csi_index) * cfg.user_io_csi_stride)
                                : 0U;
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
      if (kbaseIoctlOnFd(target_fd, KBASE_IOCTL_CS_QUEUE_KICK, &kick) != 0) return -EIO;
    }
    return 0;
  }

  int submit_propagate_signals(void *req) override {
    /* Pass 2 of two-pass cross-subqueue dependency propagation (Hazard 9). */
    auto *gs = static_cast<struct drm_panthor_group_submit *>(req);
    const auto *qsubs = reinterpret_cast<const struct drm_panthor_queue_submit *>(
        static_cast<uintptr_t>(gs->queue_submits.array));
    for (uint32_t i = 0; i < gs->queue_submits.count; ++i) {
      const auto *sops = reinterpret_cast<const struct drm_panthor_sync_op *>(
          static_cast<uintptr_t>(qsubs[i].syncs.array));
      for (uint32_t s = 0; s < qsubs[i].syncs.count; ++s) {
        if (sops[s].flags & DRM_PANTHOR_SYNC_OP_SIGNAL) {
          if (auto sit = syncobjs.find(sops[s].handle); sit != syncobjs.end()) {
            uint64_t tv = sops[s].timeline_value ? sops[s].timeline_value : 1ULL;
            sit->second.value = std::max(sit->second.value, tv);
            sit->second.submitted = std::max(sit->second.submitted, tv);
            sit->second.dep_group = pending_dep_group_handle;
            sit->second.dep_subq_seqno = pending_group_dep_seqno;
          }
        }
      }
    }
    sync_cv.notify_all();
    return 0;
  }

  bool isSyncobjReadyLocked(const AdapterSyncobj &so, uint64_t needed_point) const {
    if (so.value < needed_point) return false;
    if (so.dep_group != 0U && !so.dep_subq_seqno.empty()) {
      auto git = groups.find(so.dep_group);
      if (git != groups.end()) {
        for (size_t q = 0; q < std::min(so.dep_subq_seqno.size(), git->second.subqueues.size());
             ++q) {
          const auto &sq = git->second.subqueues[q];
          if (sq.seqno_cpu_ptr && so.dep_subq_seqno[q] > 0ULL) {
            /* In synchronous in-process kbase_emu_stub, CS_QUEUE_KICK drains immediately;
             * on real hardware / async kernels, poll event_bo seqno until retired. */
            if (*sq.seqno_cpu_ptr < so.dep_subq_seqno[q] && sq.emitted_jobs < so.dep_subq_seqno[q]) {
              return false;
            }
          }
        }
      }
    }
    return true;
  }

  int bo_set_label(void *req) override {
    (void)req;
    return 0;
  }

  int set_user_mmio_offset(void *req) override {
    auto *mo = static_cast<struct drm_panthor_set_user_mmio_offset *>(req);
    if (mo->offset != DRM_PANTHOR_USER_MMIO_OFFSET_32BIT &&
        mo->offset != DRM_PANTHOR_USER_MMIO_OFFSET_64BIT) {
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
  (void)path;
  (void)flags;
  (void)mode;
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
  if (!impl_->virtual_fds.erase(fd)) {
    errno = EBADF;
    return -1;
  }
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
  std::unique_lock<std::mutex> lk(impl_->mu);
  if (!impl_->virtual_fds.count(fd)) {
    errno = EBADF;
    return -1;
  }
  const unsigned int nr = _IOC_NR(req);
  if (nr == 0xbfU) { /* DRM_IOCTL_SYNCOBJ_CREATE */
    auto *sc = static_cast<struct drm_syncobj_create *>(arg);
    uint32_t h = impl_->next_syncobj_handle++;
    uint64_t init_v = (sc->flags & DRM_SYNCOBJ_CREATE_SIGNALED) ? 1ULL : 0ULL;
    impl_->syncobjs[h] = AdapterSyncobj{h, init_v, init_v, 0U, {}};
    sc->handle = h;
    return 0;
  }
  if (nr == 0xc0U) { /* DRM_IOCTL_SYNCOBJ_DESTROY */
    auto *sd = static_cast<struct drm_syncobj_destroy *>(arg);
    impl_->syncobjs.erase(sd->handle);
    return 0;
  }
  if (nr == 0xc1U) { /* DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD */
    auto *sa = static_cast<struct drm_syncobj_handle *>(arg);
    auto sit = impl_->syncobjs.find(sa->handle);
    unsigned int init_cnt = (sit != impl_->syncobjs.end() && sit->second.value > 0ULL) ? 1U : 0U;
    sa->fd = ::eventfd(init_cnt, EFD_NONBLOCK | EFD_CLOEXEC);
    return (sa->fd >= 0) ? 0 : -1;
  }
  if (nr == 0xc2U) { /* DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE */
    auto *sa = static_cast<struct drm_syncobj_handle *>(arg);
    if (auto sit = impl_->syncobjs.find(sa->handle); sit != impl_->syncobjs.end()) {
      sit->second.value = std::max<uint64_t>(sit->second.value, 1ULL);
      sit->second.submitted = std::max<uint64_t>(sit->second.submitted, 1ULL);
      impl_->sync_cv.notify_all();
    }
    return 0;
  }
  if (nr == 0xc3U || nr == 0xcaU) { /* SYNCOBJ_WAIT / TIMELINE_WAIT (Gap E) */
    const bool is_timeline = (nr == 0xcaU);
    uint32_t count = 0;
    uint32_t flags = 0;
    int64_t timeout_nsec = 0;
    const uint32_t *handles = nullptr;
    const uint64_t *points = nullptr;
    uint32_t *first_signaled_out = nullptr;
    if (is_timeline) {
      auto *tw = static_cast<struct drm_syncobj_timeline_wait *>(arg);
      count = tw->count_handles;
      flags = tw->flags;
      timeout_nsec = tw->timeout_nsec;
      handles = reinterpret_cast<const uint32_t *>(static_cast<uintptr_t>(tw->handles));
      points = reinterpret_cast<const uint64_t *>(static_cast<uintptr_t>(tw->points));
      first_signaled_out = &tw->first_signaled;
    } else {
      auto *sw = static_cast<struct drm_syncobj_wait *>(arg);
      count = sw->count_handles;
      flags = sw->flags;
      timeout_nsec = sw->timeout_nsec;
      handles = reinterpret_cast<const uint32_t *>(static_cast<uintptr_t>(sw->handles));
      first_signaled_out = &sw->first_signaled;
    }
    const bool wait_all = (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) != 0U;
    uint32_t first_idx = 0U;
    auto checkReady = [&]() -> bool {
      if (count == 0U) return true;
      for (uint32_t i = 0; i < count; ++i) {
        auto sit = impl_->syncobjs.find(handles[i]);
        const uint64_t need = (is_timeline && points && points[i]) ? points[i] : 1ULL;
        const bool ok =
            (sit != impl_->syncobjs.end() && impl_->isSyncobjReadyLocked(sit->second, need));
        if (wait_all && !ok) return false;
        if (!wait_all && ok) {
          first_idx = i;
          return true;
        }
      }
      return wait_all;
    };
    if (!checkReady()) {
      if (timeout_nsec <= 0) {
        errno = ETIME;
        return -1;
      }
      auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
      if (!impl_->sync_cv.wait_until(lk, deadline, checkReady)) {
        errno = ETIME;
        return -1;
      }
    }
    if (first_signaled_out) *first_signaled_out = first_idx;
    return 0;
  }
  if (nr == 0xc4U) { /* DRM_IOCTL_SYNCOBJ_RESET */
    auto *sa = static_cast<struct drm_syncobj_array *>(arg);
    const auto *handles = reinterpret_cast<const uint32_t *>(static_cast<uintptr_t>(sa->handles));
    for (uint32_t i = 0; i < sa->count_handles; ++i) {
      if (auto sit = impl_->syncobjs.find(handles[i]); sit != impl_->syncobjs.end()) {
        sit->second.value = 0ULL;
        sit->second.submitted = 0ULL;
        sit->second.dep_subq_seqno.clear();
      }
    }
    return 0;
  }
  if (nr == 0xc5U) { /* DRM_IOCTL_SYNCOBJ_SIGNAL */
    auto *sa = static_cast<struct drm_syncobj_array *>(arg);
    const auto *handles = reinterpret_cast<const uint32_t *>(static_cast<uintptr_t>(sa->handles));
    for (uint32_t i = 0; i < sa->count_handles; ++i) {
      if (auto sit = impl_->syncobjs.find(handles[i]); sit != impl_->syncobjs.end()) {
        sit->second.value = 1ULL;
        sit->second.submitted = 1ULL;
      }
    }
    impl_->sync_cv.notify_all();
    return 0;
  }
  if (nr == 0xcbU) { /* DRM_IOCTL_SYNCOBJ_QUERY */
    auto *ta = static_cast<struct drm_syncobj_timeline_array *>(arg);
    const auto *handles = reinterpret_cast<const uint32_t *>(static_cast<uintptr_t>(ta->handles));
    auto *points = reinterpret_cast<uint64_t *>(static_cast<uintptr_t>(ta->points));
    const bool last_sub = (ta->flags & DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED) != 0U;
    for (uint32_t i = 0; i < ta->count_handles; ++i) {
      auto it = impl_->syncobjs.find(handles[i]);
      if (it == impl_->syncobjs.end())
        points[i] = 0ULL;
      else
        points[i] = last_sub ? it->second.submitted : it->second.value;
    }
    return 0;
  }
  if (nr == 0xccU) { /* DRM_IOCTL_SYNCOBJ_TRANSFER */
    auto *tr = static_cast<struct drm_syncobj_transfer *>(arg);
    auto sit = impl_->syncobjs.find(tr->src_handle);
    auto dit = impl_->syncobjs.find(tr->dst_handle);
    if (dit != impl_->syncobjs.end()) {
      uint64_t v = tr->dst_point
                       ? tr->dst_point
                       : ((sit != impl_->syncobjs.end()) ? sit->second.value : 0ULL);
      dit->second.value = std::max(dit->second.value, v);
      dit->second.submitted = std::max(dit->second.submitted, v);
      if (sit != impl_->syncobjs.end()) {
        dit->second.dep_group = sit->second.dep_group;
        dit->second.dep_subq_seqno = sit->second.dep_subq_seqno;
      }
      impl_->sync_cv.notify_all();
    }
    return 0;
  }
  if (nr == 0xcdU) { /* DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL */
    auto *ta = static_cast<struct drm_syncobj_timeline_array *>(arg);
    const auto *handles = reinterpret_cast<const uint32_t *>(static_cast<uintptr_t>(ta->handles));
    const auto *points = reinterpret_cast<const uint64_t *>(static_cast<uintptr_t>(ta->points));
    for (uint32_t i = 0; i < ta->count_handles; ++i) {
      if (auto sit = impl_->syncobjs.find(handles[i]); sit != impl_->syncobjs.end()) {
        sit->second.value = std::max(sit->second.value, points[i]);
        sit->second.submitted = std::max(sit->second.submitted, points[i]);
      }
    }
    impl_->sync_cv.notify_all();
    return 0;
  }
  if (nr == 0x2dU) { /* DRM_IOCTL_PRIME_HANDLE_TO_FD (G-05: memfd/dma_heap backing) */
    auto *p = static_cast<struct drm_prime_handle *>(arg);
    auto it = impl_->bos.find(p->handle);
    if (it == impl_->bos.end()) {
      errno = ENOENT;
      return -1;
    }
    if (impl_->ensureStagingMapping(it->second) != 0 || it->second.staging_memfd < 0) {
      errno = ENOMEM;
      return -1;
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
    if (mem == MAP_FAILED) {
      ::close(dupfd);
      return -1;
    }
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
    impl_->va_mapper.trackManagedCpuRange(mem, sz, h);
    p->handle = h;
    return 0;
  }
  if (nr == 0x09U) { /* DRM_IOCTL_GEM_CLOSE */
    auto *gc = static_cast<struct drm_gem_close *>(arg);
    auto it = impl_->bos.find(gc->handle);
    if (it != impl_->bos.end()) {
      if (it->second.kbase_cpu_ptr) {
        impl_->va_mapper.untrackManagedCpuRange(it->second.kbase_cpu_ptr);
        impl_->kbase->munmap_mali(it->second.kbase_cpu_ptr, it->second.size);
      }
      if (it->second.staging_cpu_ptr) {
        impl_->va_mapper.untrackManagedCpuRange(it->second.staging_cpu_ptr);
        ::munmap(it->second.staging_cpu_ptr, it->second.size);
      }
      if (it->second.staging_memfd >= 0) ::close(it->second.staging_memfd);
      if (it->second.kbase_allocated) {
        struct kbase_ioctl_mem_free mf{it->second.kbase_gpu_va};
        int target_fd = (it->second.kbase_mali_fd >= 0) ? it->second.kbase_mali_fd : impl_->mali_fd;
        impl_->kbaseIoctlOnFd(target_fd, KBASE_IOCTL_MEM_FREE, &mf);
      }
      impl_->cookie_to_bo.erase(it->second.mmap_cookie);
      impl_->bos.erase(it);
    }
    return 0;
  }
  if (nr < DRM_COMMAND_BASE) return 0;
  /* Gap D: Convert internal -errno returns to strict POSIX -1 + errno. */
  return posixReturn(gen::translatePanthorIoctl(nr - DRM_COMMAND_BASE, arg, impl_->cfg, *impl_));
}

void *PanthorToKbaseAdapter::mmapDrm(void *addr, size_t len, int prot, int flags, int fd,
                                     int64_t off) {
  (void)addr;
  (void)prot;
  (void)flags;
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
  impl_->ensureBoCommittedLocked(bo);
  if (!bo.cpu_ptr) {
    if (impl_->ensureStagingMapping(bo) != 0) {
      errno = ENOMEM;
      return MAP_FAILED;
    }
  }
  impl_->va_mapper.trackManagedCpuRange(bo.cpu_ptr, bo.size, bo.gem_handle);
  return bo.cpu_ptr;
}

bool PanthorToKbaseAdapter::tryMunmapDrm(void *addr, size_t len, int *out_rc) {
  (void)len;
  std::lock_guard<std::mutex> lk(impl_->mu);
  uint32_t bo_handle = 0U;
  if (!impl_->va_mapper.isManagedCpuAddr(addr, &bo_handle)) {
    return false;
  }
  /* Guard USER_MMIO page and active SAME_VA BOs from munmap GPU-VA destruction (Hazard 2). */
  if (out_rc) *out_rc = 0;
  return true;
}

int PanthorToKbaseAdapter::munmapDrm(void *addr, size_t len) {
  int rc = 0;
  if (tryMunmapDrm(addr, len, &rc)) return rc;
  return ::munmap(addr, len);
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
uint64_t PanthorToKbaseAdapter::memAliasCalls() const { return impl_->mem_alias_calls; }
uint64_t PanthorToKbaseAdapter::memCommitCalls() const { return impl_->mem_commit_calls; }
uint64_t PanthorToKbaseAdapter::probedCoherencyFeatures() const {
  return impl_->probed_coherency_features;
}
uint64_t PanthorToKbaseAdapter::transitiveChunksNormalized() const {
  return impl_->transitive_chunks_normalized;
}
uint32_t PanthorToKbaseAdapter::openVirtualFdCount() const {
  std::lock_guard<std::mutex> lk(impl_->mu);
  return static_cast<uint32_t>(impl_->virtual_fds.size());
}

}  // namespace panthor2kbase
