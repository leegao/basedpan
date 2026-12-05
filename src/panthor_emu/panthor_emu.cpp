#include "panthor2kbase/panthor_backend_abi.h"

#include <drm.h>
#include <fcntl.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "lifted_csffw.h"
#include "panthor_drm.h"

namespace {

constexpr int kPanthorVirtualFdBase = 20000;
constexpr uint64_t kMmapCookieBase = 0x100000000ULL;
constexpr uint64_t kTilerHeapVaBase = 0x7000000000ULL;
constexpr uint32_t kDrmRenderMajor = 226U;
constexpr uint32_t kDrmRenderMinor = 128U;

/** Simplified 64-byte Valhall Shader Program Descriptor (matches mali_kbase_emu.h). */
struct ValhallSpd {
  uint64_t shader_va;
  uint32_t shader_size;
  uint32_t nr_registers;
  uint64_t fau_va;
  uint64_t resources_va;
  uint64_t output_va;
  uint32_t workgroup_x;
  uint32_t workgroup_y;
  uint32_t workgroup_z;
  uint32_t flags;
};

struct EmuBo {
  uint32_t handle = 0;
  uint64_t size = 0;
  uint32_t flags = 0;
  uint64_t mmap_offset = 0;
  int memfd = -1;
  ino_t memfd_ino = 0;
  void *host_mem = nullptr;
  std::string label;
};

struct EmuVaMapping {
  uint64_t va = 0;
  uint64_t size = 0;
  uint32_t bo_handle = 0;
  uint64_t bo_offset = 0;
  uint32_t flags = 0;
};

struct EmuVm {
  uint32_t id = 0;
  uint64_t user_va_range = 0;
  bool usable = true;
  std::map<uint64_t, EmuVaMapping> mappings;
};

struct PendingStreamSlice {
  uint64_t va = 0;
  uint32_t size = 0;
};

struct EmuSubqueue {
  uint32_t index = 0;
  struct csffw_emu_state csffw{};
  bool csffw_inited = false;
  bool blocked_sync_wait = false;
  uint64_t active_end_va = 0;
  std::deque<PendingStreamSlice> pending;
};

struct EmuGroup {
  uint32_t handle = 0;
  uint32_t vm_id = 0;
  uint32_t queue_count = 0;
  uint32_t state = 0;
  uint32_t fatal_queues = 0;
  std::vector<EmuSubqueue> subqueues;
};

struct EmuHeap {
  uint32_t handle = 0;
  uint32_t vm_id = 0;
  uint64_t ctx_va = 0;
  uint64_t first_chunk_va = 0;
  uint32_t chunk_size = 0;
};

struct EmuSyncobj {
  uint32_t handle = 0;
  uint64_t signaled_point = 0;
  uint64_t submitted_point = 0;
};

struct PanthorFileCtx {
  uint64_t user_mmio_offset = DRM_PANTHOR_USER_MMIO_OFFSET;
  void *user_mmio_page = nullptr;

  uint32_t next_vm_id = 1;
  uint32_t next_bo_handle = 1;
  uint32_t next_group_handle = 1;
  uint32_t next_heap_handle = 1;
  uint32_t next_syncobj_handle = 1;
  uint64_t next_mmap_cookie = kMmapCookieBase;
  uint64_t next_heap_va = kTilerHeapVaBase;

  std::unordered_map<uint32_t, EmuVm> vms;
  std::unordered_map<uint32_t, EmuBo> bos;
  std::unordered_map<uint64_t, uint32_t> cookie_to_bo;
  std::unordered_map<uint32_t, EmuGroup> groups;
  std::unordered_map<uint32_t, EmuHeap> heaps;
  std::unordered_map<uint32_t, EmuSyncobj> syncobjs;

  PanthorFileCtx() {
    user_mmio_page = ::mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (user_mmio_page != MAP_FAILED && user_mmio_page != nullptr) {
      std::memset(user_mmio_page, 0, 4096);
      *static_cast<uint32_t *>(user_mmio_page) = 1U;
    } else {
      user_mmio_page = nullptr;
    }
  }

  ~PanthorFileCtx() {
    for (auto &kv : bos) {
      if (kv.second.host_mem && kv.second.host_mem != MAP_FAILED) {
        ::munmap(kv.second.host_mem, kv.second.size);
      }
      if (kv.second.memfd >= 0) ::close(kv.second.memfd);
    }
    if (user_mmio_page) ::munmap(user_mmio_page, 4096);
  }

  void bumpLatestFlush() {
    if (user_mmio_page) {
      __atomic_fetch_add(static_cast<uint32_t *>(user_mmio_page), 1U, __ATOMIC_RELEASE);
    }
  }

  void unmapRange(EmuVm &vm, uint64_t start, uint64_t len) {
    if (len == 0) return;
    const uint64_t end = start + len;
    auto it = vm.mappings.lower_bound(start);
    if (it != vm.mappings.begin()) {
      auto prev = std::prev(it);
      if (prev->second.va + prev->second.size > start) it = prev;
    }
    while (it != vm.mappings.end() && it->second.va < end) {
      EmuVaMapping cur = it->second;
      const uint64_t cur_end = cur.va + cur.size;
      it = vm.mappings.erase(it);
      if (cur.va < start) {
        EmuVaMapping left = cur;
        left.size = start - cur.va;
        vm.mappings[left.va] = left;
      }
      if (cur_end > end) {
        EmuVaMapping right = cur;
        right.bo_offset += (end - cur.va);
        right.va = end;
        right.size = cur_end - end;
        vm.mappings[right.va] = right;
      }
    }
  }

  void *translateVa(uint32_t vm_id, uint64_t gpu_va, size_t len) const {
    if (gpu_va == 0 || len == 0 || gpu_va + len < gpu_va) return nullptr;
    auto vit = vms.find(vm_id);
    if (vit == vms.end()) return nullptr;
    const auto &maps = vit->second.mappings;
    auto it = maps.upper_bound(gpu_va);
    if (it == maps.begin()) return nullptr;
    --it;
    const auto &m = it->second;
    if (gpu_va >= m.va && (gpu_va - m.va) + len <= m.size) {
      auto bit = bos.find(m.bo_handle);
      if (bit == bos.end() || !bit->second.host_mem) return nullptr;
      uint64_t off = m.bo_offset + (gpu_va - m.va);
      if (off + len > bit->second.size) return nullptr;
      return static_cast<uint8_t *>(bit->second.host_mem) + off;
    }
    return nullptr;
  }

  bool readGpuMem(uint32_t vm_id, uint64_t gpu_va, void *dst, size_t len) const {
    if (len == 0) return true;
    auto vit = vms.find(vm_id);
    if (vit == vms.end()) return false;
    auto *out = static_cast<uint8_t *>(dst);
    uint64_t cur = gpu_va;
    size_t rem = len;
    while (rem > 0) {
      const auto &maps = vit->second.mappings;
      auto it = maps.upper_bound(cur);
      if (it == maps.begin()) return false;
      --it;
      const auto &m = it->second;
      if (cur < m.va || cur >= m.va + m.size) return false;
      const uint64_t within = cur - m.va;
      const size_t chunk = static_cast<size_t>(std::min<uint64_t>(rem, m.size - within));
      if (m.flags & DRM_PANTHOR_VM_BIND_OP_MAP_SPARSE) {
        std::memset(out, 0, chunk);
      } else {
        auto bit = bos.find(m.bo_handle);
        if (bit == bos.end() || !bit->second.host_mem) return false;
        const uint64_t bo_off = m.bo_offset + within;
        if (bo_off + chunk > bit->second.size) return false;
        std::memcpy(out, static_cast<const uint8_t *>(bit->second.host_mem) + bo_off, chunk);
      }
      out += chunk;
      cur += chunk;
      rem -= chunk;
    }
    return true;
  }
};

struct VaTranslateCtx {
  PanthorFileCtx *fctx = nullptr;
  uint32_t vm_id = 0;
};

struct HookDispatchCtx {
  PanthorFileCtx *fctx = nullptr;
  uint32_t vm_id = 0;
  uint32_t group_id = 0;
  uint32_t queue_index = 0;
};

struct PanthorEmuState {
  std::mutex mu;
  std::condition_variable sync_cv;
  PanthorEmuStats stats{};
  PanthorEmuGpuRunHookFn run_hook = nullptr;
  void *run_hook_ud = nullptr;
  OutputTraceRecorder *trace_rec = nullptr;

  int next_fd = kPanthorVirtualFdBase;
  uint64_t dispatch_seq = 0;
  std::unordered_map<int, std::shared_ptr<PanthorFileCtx>> open_fds;
};

PanthorEmuState &state() {
  static PanthorEmuState s;
  return s;
}

void *csffwTranslatePanthorVa(uint64_t gpu_va, size_t len, void *ud) {
  auto *vctx = static_cast<VaTranslateCtx *>(ud);
  if (!vctx || !vctx->fctx) return nullptr;
  return vctx->fctx->translateVa(vctx->vm_id, gpu_va, len);
}

void csffwPanthorGpuRunHook(struct csffw_emu_state *st, const MaliCsfGpuRunInfo *info, void *ud) {
  (void)st;
  auto *hctx = static_cast<HookDispatchCtx *>(ud);
  if (!hctx || !hctx->fctx || !info) return;

  auto &gs = state();
  OutputShaderDispatchRecord rec{};
  rec.seq_id = ++gs.dispatch_seq;
  rec.group_id = hctx->group_id;
  rec.queue_index = hctx->queue_index;
  rec.opcode = info->opcode;
  rec.raw_insn = info->insn;
  rec.wg_x = info->wg_x ? info->wg_x : 1U;
  rec.wg_y = info->wg_y ? info->wg_y : 1U;
  rec.wg_z = info->wg_z ? info->wg_z : 1U;
  rec.task_axis_or_cfg = info->r33_task_axis_or_cfg;
  rec.srdt_va = info->srdt_va;
  rec.spd_va = info->spd_va;
  rec.fbd_va = info->fbd_va;

  /* v11.xml:566: RUN_COMPUTE=0x04, RUN_COMPUTE_INDIRECT=0x2C (44).
   * 0x29 is PROT_REGION and 0x05 does not exist in v11.xml (G-09). */
  if (info->opcode == 0x04 || info->opcode == 0x2C) {
    gs.stats.run_compute_dispatches++;
  } else if (info->opcode == 0x06) {
    gs.stats.run_idvs_dispatches++;
  } else if (info->opcode == 0x07 || info->opcode == 0x08) {
    gs.stats.run_fragment_dispatches++;
  }

  std::strcpy(rec.shader_isa_sha256,
              "0000000000000000000000000000000000000000000000000000000000000000");
  if (rec.spd_va != 0ULL) {
    /* First inspect real 32-byte Valhall Shader Program Descriptor (v11.xml:1775-1788, G-10):
     * word 0 bits [3:0] == 8 (Shader), word 2:0 (byte offset +8) == 64-bit Binary VA. */
    uint8_t raw_spd[64]{};
    const bool read32 = hctx->fctx->readGpuMem(hctx->vm_id, rec.spd_va, raw_spd, 32);
    uint32_t word0 = 0;
    if (read32) std::memcpy(&word0, raw_spd, sizeof(word0));
    if (read32 && (word0 & 0xFU) == 8U) {
      uint64_t binary_va = 0;
      std::memcpy(&binary_va, raw_spd + 8, sizeof(binary_va));
      rec.shader_va = binary_va;
      if (binary_va != 0ULL) {
        /* Hardware SPDs have no shader_size field: scan 64-bit Valhall instructions
         * until terminal END flow-control (bits [62:59] == 0x8) or 64 KiB cap. */
        std::vector<uint8_t> isa;
        constexpr size_t kMaxScanBytes = 64U * 1024U;
        for (size_t off = 0; off < kMaxScanBytes; off += 8U) {
          uint64_t instr = 0;
          if (!hctx->fctx->readGpuMem(hctx->vm_id, binary_va + off, &instr, sizeof(instr))) break;
          const auto *p = reinterpret_cast<const uint8_t *>(&instr);
          isa.insert(isa.end(), p, p + 8U);
          if (((instr >> 59) & 0xFU) == 0x8U) break;
        }
        rec.shader_size_bytes = static_cast<uint32_t>(isa.size());
        if (!isa.empty()) {
          output_trace_sha256_hex(isa.data(), isa.size(), rec.shader_isa_sha256);
        }
      }
    } else if (hctx->fctx->readGpuMem(hctx->vm_id, rec.spd_va, raw_spd, sizeof(ValhallSpd))) {
      /* Legacy synthetic 64-byte test SPD fallback */
      ValhallSpd spd{};
      std::memcpy(&spd, raw_spd, sizeof(spd));
      rec.shader_va = spd.shader_va;
      rec.shader_size_bytes = spd.shader_size;
      if (spd.workgroup_x) rec.wg_x = spd.workgroup_x;
      if (spd.workgroup_y) rec.wg_y = spd.workgroup_y;
      if (spd.workgroup_z) rec.wg_z = spd.workgroup_z;
      if (spd.shader_va != 0ULL && spd.shader_size > 0U && spd.shader_size <= (4U << 20)) {
        std::vector<uint8_t> isa(spd.shader_size);
        if (hctx->fctx->readGpuMem(hctx->vm_id, spd.shader_va, isa.data(), isa.size())) {
          output_trace_sha256_hex(isa.data(), isa.size(), rec.shader_isa_sha256);
        }
      }
    }
  }

  if (gs.trace_rec) output_trace_record_dispatch(gs.trace_rec, &rec);
  if (gs.run_hook) gs.run_hook(&rec, gs.run_hook_ud);
}

void drainGroupQueuesLocked(PanthorFileCtx &fctx, EmuGroup &grp) {
  auto &gs = state();
  VaTranslateCtx vctx{&fctx, grp.vm_id};

  for (uint32_t pass = 0; pass < 32U; ++pass) {
    bool any_progress = false;
    bool any_remaining = false;

    for (auto &sq : grp.subqueues) {
      if (!sq.blocked_sync_wait && sq.pending.empty()) continue;
      any_remaining = true;

      if (!sq.csffw_inited) {
        csffw_emu_state_init(&sq.csffw);
        sq.csffw_inited = true;
      }
      HookDispatchCtx hctx{&fctx, grp.vm_id, grp.handle, sq.index};
      csffw_emu_set_va_translator(&sq.csffw, csffwTranslatePanthorVa, &vctx);
      csffw_emu_set_gpu_run_hook(&sq.csffw, csffwPanthorGpuRunHook, &hctx);

      std::memset(&sq.csffw.stats, 0, sizeof(sq.csffw.stats));
      bool progressed = false;

      if (sq.blocked_sync_wait) {
        const uint64_t prev_pc = sq.csffw.cshwif_pc;
        const uint8_t prev_depth = sq.csffw.csi_call_depth;
        csffw_emu_resume_ring(&sq.csffw, sq.active_end_va, 8192U);
        progressed = (sq.csffw.csi_state != CSFFW_CSI_BLOCKED_SYNC_WAIT) ||
                     (sq.csffw.cshwif_pc != prev_pc) ||
                     (sq.csffw.csi_call_depth != prev_depth);
        if (sq.csffw.csi_state != CSFFW_CSI_BLOCKED_SYNC_WAIT) {
          sq.blocked_sync_wait = false;
          gs.stats.sync_wait_resumes++;
        }
      } else {
        PendingStreamSlice slice = sq.pending.front();
        sq.pending.pop_front();
        sq.active_end_va = slice.va + slice.size;
        csffw_emu_execute_ring(&sq.csffw, slice.va, slice.size, 8192U);
        progressed = (sq.csffw.stats.nonzero_words > 0) ||
                     (sq.csffw.csi_state != CSFFW_CSI_BLOCKED_SYNC_WAIT);
        if (sq.csffw.csi_state == CSFFW_CSI_BLOCKED_SYNC_WAIT) {
          sq.blocked_sync_wait = true;
        }
      }

      gs.stats.csf_insns_executed += sq.csffw.stats.nonzero_words;
      gs.stats.sync_ops_executed += sq.csffw.stats.sync_ops;
      if (sq.csffw.stats.flush_cache_ops > 0) fctx.bumpLatestFlush();
      if (progressed) any_progress = true;
    }

    if (!any_remaining || !any_progress) break;
  }
}

void populateMaliG715GpuInfo(struct drm_panthor_gpu_info &info) {
  std::memset(&info, 0, sizeof(info));
  info.gpu_id = 0xb8020000U;  // Mali-G715 (arch_major=11, arch_minor=8, prod_major=2)
  info.gpu_rev = 0U;
  info.csf_id = (1U << 24) | (3U << 16) | (8U << 8) | 8U;
  info.l2_features = 0x07130206U;
  info.tiler_features = 0x00000809U;
  info.mem_features = 0x00000001U;
  info.mmu_features = 0x00002830U;  // 48-bit VA, 40-bit PA
  info.thread_features = 0x0a040400U;
  info.max_threads = 2048U;
  info.thread_max_workgroup_size = 1024U;
  info.thread_max_barrier_size = 1024U;
  info.coherency_features = 0x00000001U;
  info.texture_features[0] = 0xc1fe001eU;
  info.texture_features[1] = 0x00000003U;
  info.as_present = 0xffU;
  info.selected_coherency = 0U;
  info.shader_present = 0x7fULL;
  info.l2_present = 0x1ULL;
  info.tiler_present = 0x1ULL;
  info.core_features = 4U;
  info.gpu_features = 0ULL;
}

int emu_open(const char *path, int flags, unsigned int mode) {
  (void)flags;
  (void)mode;
  if (!path) {
    errno = EINVAL;
    return -1;
  }
  auto &gs = state();
  std::lock_guard<std::mutex> lk(gs.mu);
  gs.stats.open_calls++;
  int fd = gs.next_fd++;
  gs.open_fds[fd] = std::make_shared<PanthorFileCtx>();
  return fd;
}

int emu_dup(int fd) {
  auto &gs = state();
  std::lock_guard<std::mutex> lk(gs.mu);
  auto it = gs.open_fds.find(fd);
  if (it == gs.open_fds.end()) {
    errno = EBADF;
    return -1;
  }
  gs.stats.dup_calls++;
  int new_fd = gs.next_fd++;
  gs.open_fds[new_fd] = it->second;
  return new_fd;
}

int emu_close(int fd) {
  auto &gs = state();
  std::lock_guard<std::mutex> lk(gs.mu);
  gs.stats.close_calls++;
  auto it = gs.open_fds.find(fd);
  if (it == gs.open_fds.end()) {
    errno = EBADF;
    return -1;
  }
  gs.open_fds.erase(it);
  return 0;
}

int emu_is_fd(int fd) {
  auto &gs = state();
  std::lock_guard<std::mutex> lk(gs.mu);
  return gs.open_fds.count(fd) ? 1 : 0;
}

int emu_fstat(int fd, void *statbuf) {
  auto &gs = state();
  std::lock_guard<std::mutex> lk(gs.mu);
  if (!gs.open_fds.count(fd) || !statbuf) {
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

void *emu_mmap(void *addr, size_t len, int prot, int flags, int fd, int64_t off) {
  (void)addr;
  (void)flags;
  auto &gs = state();
  std::lock_guard<std::mutex> lk(gs.mu);
  gs.stats.mmap_calls++;
  auto fit = gs.open_fds.find(fd);
  if (fit == gs.open_fds.end()) {
    errno = EBADF;
    return MAP_FAILED;
  }
  auto &fctx = *fit->second;
  const uint64_t uoff = static_cast<uint64_t>(off);

  // Serve USER_MMIO (LATEST_FLUSH) page when offset matches configured user_mmio_offset.
  if (uoff == fctx.user_mmio_offset || uoff == DRM_PANTHOR_USER_MMIO_OFFSET_64BIT ||
      uoff == DRM_PANTHOR_USER_MMIO_OFFSET_32BIT) {
    return fctx.user_mmio_page ? fctx.user_mmio_page : MAP_FAILED;
  }

  auto cit = fctx.cookie_to_bo.find(uoff);
  if (cit == fctx.cookie_to_bo.end()) {
    errno = EINVAL;
    return MAP_FAILED;
  }
  auto &bo = fctx.bos[cit->second];
  if (len > bo.size) {
    errno = EINVAL;
    return MAP_FAILED;
  }
  if (bo.memfd >= 0) {
    void *p = ::mmap(nullptr, len, prot ? prot : (PROT_READ | PROT_WRITE), MAP_SHARED, bo.memfd, 0);
    if (p != MAP_FAILED) return p;
  }
  return bo.host_mem;
}

int emu_munmap(void *addr, size_t len) {
  auto &gs = state();
  std::lock_guard<std::mutex> lk(gs.mu);
  gs.stats.munmap_calls++;
  if (!addr) return 0;
  // Never munmap internal host_mem or user_mmio_page; user MAP_SHARED memfd VMAs can unmap cleanly.
  for (const auto &fkv : gs.open_fds) {
    if (fkv.second->user_mmio_page == addr) return 0;
    for (const auto &bkv : fkv.second->bos) {
      if (bkv.second.host_mem == addr) return 0;
    }
  }
  return ::munmap(addr, len);
}

int emu_poll(void *fds, unsigned long nfds, int timeout_ms) {
  (void)fds;
  (void)nfds;
  (void)timeout_ms;
  return 0;
}

int emu_ioctl(int fd, unsigned long req, void *arg) {
  auto &gs = state();
  std::unique_lock<std::mutex> lk(gs.mu);
  gs.stats.ioctl_calls++;
  auto fit = gs.open_fds.find(fd);
  if (fit == gs.open_fds.end()) {
    errno = EBADF;
    return -1;
  }
  auto fctx_ptr = fit->second;
  auto &fctx = *fctx_ptr;

  const unsigned int nr = _IOC_NR(req);

  // Standard DRM GEM / PRIME / syncobj IOCTLs
  if (nr == 0x09U) {  // DRM_IOCTL_GEM_CLOSE
    auto *gc = static_cast<struct drm_gem_close *>(arg);
    auto bit = fctx.bos.find(gc->handle);
    if (bit != fctx.bos.end()) {
      if (bit->second.host_mem && bit->second.host_mem != MAP_FAILED) {
        ::munmap(bit->second.host_mem, bit->second.size);
      }
      if (bit->second.memfd >= 0) ::close(bit->second.memfd);
      fctx.cookie_to_bo.erase(bit->second.mmap_offset);
      fctx.bos.erase(bit);
    }
    return 0;
  }
  if (nr == 0x2dU) {  // DRM_IOCTL_PRIME_HANDLE_TO_FD
    auto *ph = static_cast<struct drm_prime_handle *>(arg);
    auto bit = fctx.bos.find(ph->handle);
    if (bit == fctx.bos.end() || bit->second.memfd < 0) {
      errno = ENOENT;
      return -1;
    }
    int dup_fd = ::fcntl(bit->second.memfd, F_DUPFD_CLOEXEC, 0);
    if (dup_fd < 0) return -1;
    ph->fd = dup_fd;
    gs.stats.prime_exports++;
    return 0;
  }
  if (nr == 0x2eU) {  // DRM_IOCTL_PRIME_FD_TO_HANDLE
    auto *ph = static_cast<struct drm_prime_handle *>(arg);
    struct stat st{};
    if (::fstat(ph->fd, &st) != 0) return -1;
    for (const auto &kv : fctx.bos) {
      if (kv.second.memfd_ino != 0 && kv.second.memfd_ino == st.st_ino) {
        ph->handle = kv.second.handle;
        gs.stats.prime_imports++;
        return 0;
      }
    }
    int dup_fd = ::fcntl(ph->fd, F_DUPFD_CLOEXEC, 0);
    if (dup_fd < 0) return -1;
    uint64_t sz = (static_cast<uint64_t>(st.st_size) + 4095ULL) & ~4095ULL;
    if (sz == 0) sz = 4096ULL;
    void *mem = ::mmap(nullptr, sz, PROT_READ | PROT_WRITE, MAP_SHARED, dup_fd, 0);
    if (mem == MAP_FAILED) {
      ::close(dup_fd);
      return -1;
    }
    uint32_t h = fctx.next_bo_handle++;
    uint64_t cookie = fctx.next_mmap_cookie;
    fctx.next_mmap_cookie += sz + 4096ULL;
    fctx.bos[h] = EmuBo{h, sz, 0U, cookie, dup_fd, st.st_ino, mem, "prime_import"};
    fctx.cookie_to_bo[cookie] = h;
    ph->handle = h;
    gs.stats.prime_imports++;
    return 0;
  }
  if (nr == 0xbfU) {  // DRM_IOCTL_SYNCOBJ_CREATE
    auto *sc = static_cast<struct drm_syncobj_create *>(arg);
    uint32_t h = fctx.next_syncobj_handle++;
    uint64_t init_v = (sc->flags & DRM_SYNCOBJ_CREATE_SIGNALED) ? 1ULL : 0ULL;
    fctx.syncobjs[h] = EmuSyncobj{h, init_v, init_v};
    sc->handle = h;
    return 0;
  }
  if (nr == 0xc0U) {  // DRM_IOCTL_SYNCOBJ_DESTROY
    auto *sd = static_cast<struct drm_syncobj_destroy *>(arg);
    fctx.syncobjs.erase(sd->handle);
    return 0;
  }
  if (nr == 0xc1U) {  // DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD (EXPORT_SYNC_FILE)
    auto *sa = static_cast<struct drm_syncobj_handle *>(arg);
    auto sit = fctx.syncobjs.find(sa->handle);
    uint64_t init_cnt = (sit != fctx.syncobjs.end() && sit->second.signaled_point > 0) ? 1ULL : 0ULL;
    int efd = ::eventfd(static_cast<unsigned int>(init_cnt), EFD_NONBLOCK | EFD_CLOEXEC);
    if (efd < 0) return -1;
    sa->fd = efd;
    return 0;
  }
  if (nr == 0xc2U) {  // DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE (IMPORT_SYNC_FILE)
    auto *sa = static_cast<struct drm_syncobj_handle *>(arg);
    if (auto sit = fctx.syncobjs.find(sa->handle); sit != fctx.syncobjs.end()) {
      sit->second.signaled_point = std::max<uint64_t>(sit->second.signaled_point, 1ULL);
      sit->second.submitted_point = std::max<uint64_t>(sit->second.submitted_point, 1ULL);
      gs.sync_cv.notify_all();
    }
    return 0;
  }
  if (nr == 0xc3U || nr == 0xcaU) {  // SYNCOBJ_WAIT / SYNCOBJ_TIMELINE_WAIT
    const bool is_timeline = (nr == 0xcaU);
    uint32_t count = 0;
    uint32_t flags = 0;
    int64_t timeout_nsec = 0;
    const uint32_t *handles = nullptr;
    const uint64_t *points = nullptr;
    if (is_timeline) {
      auto *tw = static_cast<struct drm_syncobj_timeline_wait *>(arg);
      count = tw->count_handles;
      flags = tw->flags;
      timeout_nsec = tw->timeout_nsec;
      handles = reinterpret_cast<const uint32_t *>(static_cast<uintptr_t>(tw->handles));
      points = reinterpret_cast<const uint64_t *>(static_cast<uintptr_t>(tw->points));
    } else {
      auto *sw = static_cast<struct drm_syncobj_wait *>(arg);
      count = sw->count_handles;
      flags = sw->flags;
      timeout_nsec = sw->timeout_nsec;
      handles = reinterpret_cast<const uint32_t *>(static_cast<uintptr_t>(sw->handles));
    }
    const bool wait_all = (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) != 0;
    auto checkReady = [&]() -> bool {
      if (count == 0) return true;
      for (uint32_t i = 0; i < count; ++i) {
        auto sit = fctx.syncobjs.find(handles[i]);
        const uint64_t need = (is_timeline && points && points[i]) ? points[i] : 1ULL;
        const bool ok = (sit != fctx.syncobjs.end() && sit->second.signaled_point >= need);
        if (wait_all && !ok) return false;
        if (!wait_all && ok) return true;
      }
      return wait_all;
    };
    if (!checkReady()) {
      if (timeout_nsec <= 0) {
        errno = ETIME;
        return -1;
      }
      auto now = std::chrono::steady_clock::now();
      auto deadline = now + std::chrono::milliseconds(50);
      if (!gs.sync_cv.wait_until(lk, deadline, checkReady)) {
        errno = ETIME;
        return -1;
      }
    }
    return 0;
  }
  if (nr == 0xc4U) {  // DRM_IOCTL_SYNCOBJ_RESET
    auto *sa = static_cast<struct drm_syncobj_array *>(arg);
    const auto *handles = reinterpret_cast<const uint32_t *>(static_cast<uintptr_t>(sa->handles));
    for (uint32_t i = 0; i < sa->count_handles; ++i) {
      if (auto sit = fctx.syncobjs.find(handles[i]); sit != fctx.syncobjs.end()) {
        sit->second.signaled_point = 0ULL;
        sit->second.submitted_point = 0ULL;
      }
    }
    return 0;
  }
  if (nr == 0xc5U) {  // DRM_IOCTL_SYNCOBJ_SIGNAL
    auto *sa = static_cast<struct drm_syncobj_array *>(arg);
    const auto *handles = reinterpret_cast<const uint32_t *>(static_cast<uintptr_t>(sa->handles));
    for (uint32_t i = 0; i < sa->count_handles; ++i) {
      if (auto sit = fctx.syncobjs.find(handles[i]); sit != fctx.syncobjs.end()) {
        sit->second.signaled_point = 1ULL;
        sit->second.submitted_point = 1ULL;
      }
    }
    gs.sync_cv.notify_all();
    return 0;
  }
  if (nr == 0xcbU) {  // DRM_IOCTL_SYNCOBJ_QUERY
    auto *ta = static_cast<struct drm_syncobj_timeline_array *>(arg);
    const auto *handles = reinterpret_cast<const uint32_t *>(static_cast<uintptr_t>(ta->handles));
    auto *points = reinterpret_cast<uint64_t *>(static_cast<uintptr_t>(ta->points));
    const bool last_sub = (ta->flags & DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED) != 0;
    for (uint32_t i = 0; i < ta->count_handles; ++i) {
      auto sit = fctx.syncobjs.find(handles[i]);
      if (sit == fctx.syncobjs.end()) points[i] = 0ULL;
      else points[i] = last_sub ? sit->second.submitted_point : sit->second.signaled_point;
    }
    return 0;
  }
  if (nr == 0xccU) {  // DRM_IOCTL_SYNCOBJ_TRANSFER
    auto *tr = static_cast<struct drm_syncobj_transfer *>(arg);
    auto sit = fctx.syncobjs.find(tr->src_handle);
    auto dit = fctx.syncobjs.find(tr->dst_handle);
    if (dit != fctx.syncobjs.end()) {
      uint64_t v = tr->dst_point ? tr->dst_point : ((sit != fctx.syncobjs.end()) ? sit->second.signaled_point : 0ULL);
      dit->second.signaled_point = std::max(dit->second.signaled_point, v);
      dit->second.submitted_point = std::max(dit->second.submitted_point, v);
      gs.sync_cv.notify_all();
    }
    return 0;
  }
  if (nr == 0xcdU) {  // DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL
    auto *ta = static_cast<struct drm_syncobj_timeline_array *>(arg);
    const auto *handles = reinterpret_cast<const uint32_t *>(static_cast<uintptr_t>(ta->handles));
    const auto *points = reinterpret_cast<const uint64_t *>(static_cast<uintptr_t>(ta->points));
    for (uint32_t i = 0; i < ta->count_handles; ++i) {
      if (auto sit = fctx.syncobjs.find(handles[i]); sit != fctx.syncobjs.end()) {
        sit->second.signaled_point = std::max(sit->second.signaled_point, points[i]);
        sit->second.submitted_point = std::max(sit->second.submitted_point, points[i]);
      }
    }
    gs.sync_cv.notify_all();
    return 0;
  }

  if (nr < DRM_COMMAND_BASE) return 0;
  const unsigned int panthor_id = nr - DRM_COMMAND_BASE;
  switch (panthor_id) {
    case DRM_PANTHOR_DEV_QUERY: {
      auto *q = static_cast<struct drm_panthor_dev_query *>(arg);
      if (q->type == DRM_PANTHOR_DEV_QUERY_GPU_INFO) {
        struct drm_panthor_gpu_info info{};
        populateMaliG715GpuInfo(info);
        if (!q->pointer) q->size = sizeof(info);
        else std::memcpy(reinterpret_cast<void *>(static_cast<uintptr_t>(q->pointer)), &info,
                         std::min<size_t>(q->size, sizeof(info)));
      } else if (q->type == DRM_PANTHOR_DEV_QUERY_CSIF_INFO) {
        struct drm_panthor_csif_info info{};
        info.csg_slot_count = 8U;
        info.cs_slot_count = 8U;
        info.cs_reg_count = 96U;
        info.scoreboard_slot_count = 8U;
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
        info.timestamp_offset = 0ULL;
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
      } else {
        errno = EINVAL;
        return -1;
      }
      return 0;
    }
    case DRM_PANTHOR_VM_CREATE: {
      auto *vc = static_cast<struct drm_panthor_vm_create *>(arg);
      uint32_t id = fctx.next_vm_id++;
      uint64_t range = vc->user_va_range ? vc->user_va_range : (1ULL << 46);
      fctx.vms[id] = EmuVm{id, range, true, {}};
      vc->id = id;
      vc->user_va_range = range;
      return 0;
    }
    case DRM_PANTHOR_VM_DESTROY: {
      auto *vd = static_cast<struct drm_panthor_vm_destroy *>(arg);
      fctx.vms.erase(vd->id);
      return 0;
    }
    case DRM_PANTHOR_VM_GET_STATE: {
      auto *vs = static_cast<struct drm_panthor_vm_get_state *>(arg);
      auto vit = fctx.vms.find(vs->vm_id);
      vs->state = (vit != fctx.vms.end() && vit->second.usable) ? DRM_PANTHOR_VM_STATE_USABLE
                                                                : DRM_PANTHOR_VM_STATE_UNUSABLE;
      return 0;
    }
    case DRM_PANTHOR_BO_CREATE: {
      auto *bc = static_cast<struct drm_panthor_bo_create *>(arg);
      if ((bc->flags & DRM_PANTHOR_BO_NO_MMAP) && (bc->flags & DRM_PANTHOR_BO_WB_MMAP)) {
        errno = EINVAL;
        return -1;
      }
      uint64_t aligned = (bc->size + 4095ULL) & ~4095ULL;
      if (aligned == 0) aligned = 4096ULL;
      int mfd = ::memfd_create("panthor_bo", MFD_CLOEXEC);
      void *mem = MAP_FAILED;
      ino_t ino = 0;
      if (mfd >= 0 && ::ftruncate(mfd, static_cast<off_t>(aligned)) == 0) {
        struct stat st{};
        if (::fstat(mfd, &st) == 0) ino = st.st_ino;
        mem = ::mmap(nullptr, aligned, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
      }
      if (mem == MAP_FAILED) {
        if (mfd >= 0) { ::close(mfd); mfd = -1; }
        mem = ::mmap(nullptr, aligned, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      }
      if (mem == MAP_FAILED) {
        errno = ENOMEM;
        return -1;
      }
      uint32_t h = fctx.next_bo_handle++;
      uint64_t cookie = fctx.next_mmap_cookie;
      fctx.next_mmap_cookie += aligned + 4096ULL;
      fctx.bos[h] = EmuBo{h, aligned, bc->flags, cookie, mfd, ino, mem, {}};
      fctx.cookie_to_bo[cookie] = h;
      bc->handle = h;
      bc->size = aligned;
      gs.stats.bo_creates++;
      return 0;
    }
    case DRM_PANTHOR_BO_MMAP_OFFSET: {
      auto *mo = static_cast<struct drm_panthor_bo_mmap_offset *>(arg);
      auto it = fctx.bos.find(mo->handle);
      if (it == fctx.bos.end()) {
        errno = ENOENT;
        return -1;
      }
      if (it->second.flags & DRM_PANTHOR_BO_NO_MMAP) {
        errno = EPERM;
        return -1;
      }
      mo->offset = it->second.mmap_offset;
      return 0;
    }
    case DRM_PANTHOR_VM_BIND: {
      auto *vb = static_cast<struct drm_panthor_vm_bind *>(arg);
      auto vit = fctx.vms.find(vb->vm_id);
      if (vit == fctx.vms.end()) {
        errno = EINVAL;
        return -1;
      }
      const bool is_async = (vb->flags & DRM_PANTHOR_VM_BIND_ASYNC) != 0U;
      const auto *ops = reinterpret_cast<const struct drm_panthor_vm_bind_op *>(
          static_cast<uintptr_t>(vb->ops.array));
      /* Pre-validate per panthor_drm.h:625,645,686 (G-11, G-13) */
      for (uint32_t i = 0; i < vb->ops.count; ++i) {
        const uint32_t op_type = ops[i].flags & DRM_PANTHOR_VM_BIND_OP_TYPE_MASK;
        if (!is_async && (ops[i].syncs.count > 0U || op_type == DRM_PANTHOR_VM_BIND_OP_TYPE_SYNC_ONLY)) {
          errno = EINVAL;
          return -1;
        }
        if (op_type == DRM_PANTHOR_VM_BIND_OP_TYPE_MAP &&
            (ops[i].flags & DRM_PANTHOR_VM_BIND_OP_MAP_SPARSE)) {
          if (ops[i].bo_handle != 0U || ops[i].bo_offset != 0ULL ||
              !(ops[i].flags & DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC)) {
            errno = EINVAL;
            return -1;
          }
        }
      }
      for (uint32_t i = 0; i < vb->ops.count; ++i) {
        const auto *sops = reinterpret_cast<const struct drm_panthor_sync_op *>(
            static_cast<uintptr_t>(ops[i].syncs.array));
        /* Wait on WAIT syncops before executing MAP/UNMAP (G-13) */
        for (uint32_t s = 0; s < ops[i].syncs.count; ++s) {
          if ((sops[s].flags & DRM_PANTHOR_SYNC_OP_SIGNAL) == 0U) {
            uint64_t tv = sops[s].timeline_value ? sops[s].timeline_value : 1ULL;
            auto sit = fctx.syncobjs.find(sops[s].handle);
            if (sit != fctx.syncobjs.end() && sit->second.signaled_point < tv) {
              gs.sync_cv.wait_for(lk, std::chrono::milliseconds(50), [&]() {
                auto it2 = fctx.syncobjs.find(sops[s].handle);
                return it2 == fctx.syncobjs.end() || it2->second.signaled_point >= tv;
              });
            }
          }
        }
        const uint32_t op_type = ops[i].flags & DRM_PANTHOR_VM_BIND_OP_TYPE_MASK;
        if (op_type == DRM_PANTHOR_VM_BIND_OP_TYPE_MAP) {
          fctx.unmapRange(vit->second, ops[i].va, ops[i].size);
          vit->second.mappings[ops[i].va] =
              EmuVaMapping{ops[i].va, ops[i].size, ops[i].bo_handle, ops[i].bo_offset, ops[i].flags};
          if (gs.trace_rec) {
            OutputVaBindingRecord br{ops[i].bo_handle, ops[i].va, ops[i].size, ops[i].flags};
            output_trace_record_va_binding(gs.trace_rec, &br);
          }
        } else if (op_type == DRM_PANTHOR_VM_BIND_OP_TYPE_UNMAP) {
          fctx.unmapRange(vit->second, ops[i].va, ops[i].size);
        }
        for (uint32_t s = 0; s < ops[i].syncs.count; ++s) {
          if (sops[s].flags & DRM_PANTHOR_SYNC_OP_SIGNAL) {
            if (auto sit = fctx.syncobjs.find(sops[s].handle); sit != fctx.syncobjs.end()) {
              uint64_t tv = sops[s].timeline_value ? sops[s].timeline_value : 1ULL;
              sit->second.signaled_point = std::max(sit->second.signaled_point, tv);
              sit->second.submitted_point = std::max(sit->second.submitted_point, tv);
            }
          }
        }
      }
      fctx.bumpLatestFlush();
      gs.sync_cv.notify_all();
      gs.stats.vm_binds++;
      return 0;
    }
    case DRM_PANTHOR_TILER_HEAP_CREATE: {
      auto *hc = static_cast<struct drm_panthor_tiler_heap_create *>(arg);
      /* panthor_heap.c:288-296 (G-15): initial_chunk_count > 0, page-aligned [128K, 8M] */
      constexpr uint32_t kMinChunk = 128U * 1024U;
      constexpr uint32_t kMaxChunk = 8U * 1024U * 1024U;
      if (hc->initial_chunk_count == 0U || (hc->chunk_size & 4095U) != 0U ||
          hc->chunk_size < kMinChunk || hc->chunk_size > kMaxChunk ||
          (hc->max_chunks > 0U && hc->initial_chunk_count > hc->max_chunks)) {
        errno = EINVAL;
        return -1;
      }
      auto vit = fctx.vms.find(hc->vm_id);
      if (vit == fctx.vms.end()) {
        errno = EINVAL;
        return -1;
      }
      uint32_t h = fctx.next_heap_handle++;
      uint64_t ctx_va = fctx.next_heap_va;
      uint64_t chunk_va = ctx_va + 4096ULL;
      uint64_t total_sz = 4096ULL + static_cast<uint64_t>(hc->chunk_size);
      fctx.next_heap_va += total_sz + 65536ULL;
      /* Back first chunk in VM and pack hdr->next = (prev_gpuva & ~0xFFF) | (chunk_size >> 12) */
      void *hmem = ::mmap(nullptr, total_sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      if (hmem != MAP_FAILED) {
        uint32_t bo_h = fctx.next_bo_handle++;
        fctx.bos[bo_h] = EmuBo{bo_h, total_sz, DRM_PANTHOR_BO_NO_MMAP, 0ULL, -1, 0, hmem, "tiler_heap"};
        vit->second.mappings[ctx_va] = EmuVaMapping{ctx_va, total_sz, bo_h, 0ULL, DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC};
        uint64_t hdr_next = (0ULL & ~0xFFFULL) | (static_cast<uint64_t>(hc->chunk_size) >> 12);
        std::memcpy(static_cast<uint8_t *>(hmem) + 4096ULL, &hdr_next, sizeof(hdr_next));
      }
      fctx.heaps[h] = EmuHeap{h, hc->vm_id, ctx_va, chunk_va, hc->chunk_size};
      hc->handle = h;
      hc->tiler_heap_ctx_gpu_va = ctx_va;
      hc->first_heap_chunk_gpu_va = chunk_va;
      gs.stats.tiler_heap_creates++;
      return 0;
    }
    case DRM_PANTHOR_TILER_HEAP_DESTROY: {
      auto *hd = static_cast<struct drm_panthor_tiler_heap_destroy *>(arg);
      fctx.heaps.erase(hd->handle);
      return 0;
    }
    case DRM_PANTHOR_GROUP_CREATE: {
      auto *gc = static_cast<struct drm_panthor_group_create *>(arg);
      uint32_t h = fctx.next_group_handle++;
      uint32_t qcnt = gc->queues.count ? gc->queues.count : 1U;
      EmuGroup grp{};
      grp.handle = h;
      grp.vm_id = gc->vm_id;
      grp.queue_count = qcnt;
      grp.subqueues.resize(qcnt);
      for (uint32_t q = 0; q < qcnt; ++q) grp.subqueues[q].index = q;
      fctx.groups[h] = std::move(grp);
      gc->group_handle = h;
      gs.stats.group_creates++;
      return 0;
    }
    case DRM_PANTHOR_GROUP_DESTROY: {
      auto *gd = static_cast<struct drm_panthor_group_destroy *>(arg);
      fctx.groups.erase(gd->group_handle);
      return 0;
    }
    case DRM_PANTHOR_GROUP_GET_STATE: {
      auto *gs_req = static_cast<struct drm_panthor_group_get_state *>(arg);
      auto git = fctx.groups.find(gs_req->group_handle);
      gs_req->state = (git != fctx.groups.end()) ? git->second.state : 0U;
      gs_req->fatal_queues = (git != fctx.groups.end()) ? git->second.fatal_queues : 0U;
      return 0;
    }
    case DRM_PANTHOR_GROUP_SUBMIT: {
      auto *gsub = static_cast<struct drm_panthor_group_submit *>(arg);
      auto git = fctx.groups.find(gsub->group_handle);
      if (git == fctx.groups.end()) {
        errno = EINVAL;
        return -1;
      }
      const auto *qsubs = reinterpret_cast<const struct drm_panthor_queue_submit *>(
          static_cast<uintptr_t>(gsub->queue_submits.array));
      for (uint32_t i = 0; i < gsub->queue_submits.count; ++i) {
        const auto &qs = qsubs[i];
        if (qs.queue_index < git->second.subqueues.size() &&
            qs.stream_addr != 0ULL && qs.stream_size >= sizeof(uint64_t)) {
          git->second.subqueues[qs.queue_index].pending.push_back(
              PendingStreamSlice{qs.stream_addr, qs.stream_size});
        }
      }
      drainGroupQueuesLocked(fctx, git->second);
      for (uint32_t i = 0; i < gsub->queue_submits.count; ++i) {
        const auto &qs = qsubs[i];
        const auto *sops = reinterpret_cast<const struct drm_panthor_sync_op *>(
            static_cast<uintptr_t>(qs.syncs.array));
        for (uint32_t s = 0; s < qs.syncs.count; ++s) {
          if (sops[s].flags & DRM_PANTHOR_SYNC_OP_SIGNAL) {
            if (auto sit = fctx.syncobjs.find(sops[s].handle); sit != fctx.syncobjs.end()) {
              uint64_t tv = sops[s].timeline_value ? sops[s].timeline_value : 1ULL;
              sit->second.signaled_point = std::max(sit->second.signaled_point, tv);
              sit->second.submitted_point = std::max(sit->second.submitted_point, tv);
            }
          }
        }
      }
      gs.sync_cv.notify_all();
      gs.stats.group_submits++;
      return 0;
    }
    case DRM_PANTHOR_BO_SET_LABEL: {
      auto *bl = static_cast<struct drm_panthor_bo_set_label *>(arg);
      if (auto bit = fctx.bos.find(bl->handle); bit != fctx.bos.end() && bl->label) {
        bit->second.label = reinterpret_cast<const char *>(static_cast<uintptr_t>(bl->label));
      }
      return 0;
    }
    case DRM_PANTHOR_SET_USER_MMIO_OFFSET: {
      auto *mo = static_cast<struct drm_panthor_set_user_mmio_offset *>(arg);
      if (mo->offset != DRM_PANTHOR_USER_MMIO_OFFSET_32BIT &&
          mo->offset != DRM_PANTHOR_USER_MMIO_OFFSET_64BIT) {
        errno = EINVAL;
        return -1;
      }
      fctx.user_mmio_offset = mo->offset;
      return 0;
    }
    case DRM_PANTHOR_BO_SYNC:
      return 0;
    case DRM_PANTHOR_BO_QUERY_INFO: {
      auto *qi = static_cast<struct drm_panthor_bo_query_info *>(arg);
      qi->extra_flags = 0U;
      return 0;
    }
    default:
      errno = EINVAL;
      return -1;
  }
}

void emu_get_stats(PanthorEmuStats *out) {
  if (!out) return;
  auto &gs = state();
  std::lock_guard<std::mutex> lk(gs.mu);
  *out = gs.stats;
}

void emu_reset_stats(void) {
  auto &gs = state();
  std::lock_guard<std::mutex> lk(gs.mu);
  gs.stats = PanthorEmuStats{};
}

void emu_set_run_hook(PanthorEmuGpuRunHookFn fn, void *ud) {
  auto &gs = state();
  std::lock_guard<std::mutex> lk(gs.mu);
  gs.run_hook = fn;
  gs.run_hook_ud = ud;
}

void emu_attach_trace(OutputTraceRecorder *rec) {
  auto &gs = state();
  std::lock_guard<std::mutex> lk(gs.mu);
  gs.trace_rec = rec;
}

const PanthorBackendOps kDefaultOps = {
    PANTHOR_EMU_ABI_VERSION,
    "libpanthor_emu_x86_64_m2",
    emu_open,
    emu_close,
    emu_ioctl,
    emu_mmap,
    emu_munmap,
    emu_poll,
    emu_is_fd,
    emu_get_stats,
    emu_reset_stats,
    emu_set_run_hook,
    emu_attach_trace,
    emu_dup,
    emu_fstat,
};

}  // namespace

extern "C" {

const PanthorBackendOps *panthor_emu_default_ops(void) { return &kDefaultOps; }

void panthor_emu_reset_all(void) {
  auto &gs = state();
  std::lock_guard<std::mutex> lk(gs.mu);
  gs.open_fds.clear();
  gs.stats = PanthorEmuStats{};
  gs.dispatch_seq = 0;
  gs.next_fd = kPanthorVirtualFdBase;
}

}  // extern "C"
