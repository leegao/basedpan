#include "panthor2kbase/panthor_backend_abi.h"

#include "drm.h"
#include <sys/mman.h>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "panthor_drm.h"

namespace {

constexpr int kPanthorVirtualFdBase = 20000;
constexpr uint64_t kMmapCookieBase = 0x100000000ULL;
constexpr uint64_t kTilerHeapVaBase = 0x7000000000ULL;

// Hardware Valhall CSF opcodes (matching panthor_csf_instr.h and lifted_csffw.h).
constexpr uint8_t kCsfNop = 0x00;
constexpr uint8_t kCsfMove48 = 0x01;
constexpr uint8_t kCsfMove32 = 0x02;
constexpr uint8_t kCsfWait = 0x03;
constexpr uint8_t kCsfRunCompute = 0x04;
constexpr uint8_t kCsfRunTiler = 0x05;
constexpr uint8_t kCsfRunIdvs = 0x06;
constexpr uint8_t kCsfRunFragment = 0x07;
constexpr uint8_t kCsfRunFullscreen = 0x08;
constexpr uint8_t kCsfCall = 0x20;
constexpr uint8_t kCsfJump = 0x21;
constexpr uint8_t kCsfSyncAdd32 = 0x25;
constexpr uint8_t kCsfSyncSet32 = 0x26;
constexpr uint8_t kCsfSyncWait32 = 0x27;
constexpr uint8_t kCsfRunComputeIndirect = 0x29;
constexpr uint8_t kCsfSyncAdd64 = 0x33;
constexpr uint8_t kCsfSyncSet64 = 0x34;
constexpr uint8_t kCsfSyncWait64 = 0x35;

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
  std::vector<EmuVaMapping> mappings;
};

struct EmuGroup {
  uint32_t handle = 0;
  uint32_t vm_id = 0;
  uint32_t queue_count = 0;
  uint32_t state = 0;
  uint32_t fatal_queues = 0;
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
  uint64_t value = 0;
};

struct PanthorEmuState {
  std::mutex mu;
  PanthorEmuStats stats{};
  PanthorEmuGpuRunHookFn run_hook = nullptr;
  void *run_hook_ud = nullptr;
  OutputTraceRecorder *trace_rec = nullptr;

  int next_fd = kPanthorVirtualFdBase;
  uint32_t next_vm_id = 1;
  uint32_t next_bo_handle = 1;
  uint32_t next_group_handle = 1;
  uint32_t next_heap_handle = 1;
  uint32_t next_syncobj_handle = 1;
  uint64_t next_mmap_cookie = kMmapCookieBase;
  uint64_t next_heap_va = kTilerHeapVaBase;
  uint64_t dispatch_seq = 0;

  std::unordered_map<int, bool> open_fds;
  std::unordered_map<uint32_t, EmuVm> vms;
  std::unordered_map<uint32_t, EmuBo> bos;
  std::unordered_map<uint64_t, uint32_t> cookie_to_bo;
  std::unordered_map<uint32_t, EmuGroup> groups;
  std::unordered_map<uint32_t, EmuHeap> heaps;
  std::unordered_map<uint32_t, EmuSyncobj> syncobjs;

  void *translateVaLocked(uint32_t vm_id, uint64_t gpu_va, size_t len) {
    auto vit = vms.find(vm_id);
    if (vit == vms.end()) return nullptr;
    for (const auto &m : vit->second.mappings) {
      if (gpu_va >= m.va && (gpu_va - m.va) + len <= m.size) {
        auto bit = bos.find(m.bo_handle);
        if (bit == bos.end() || !bit->second.host_mem) return nullptr;
        uint64_t off = m.bo_offset + (gpu_va - m.va);
        if (off + len > bit->second.size) return nullptr;
        return static_cast<uint8_t *>(bit->second.host_mem) + off;
      }
    }
    return nullptr;
  }

  void executeCsStreamLocked(uint32_t vm_id, uint32_t group_id, uint32_t queue_index,
                             uint64_t stream_va, uint32_t stream_size, uint32_t depth) {
    if (depth > 8U || stream_size < sizeof(uint64_t)) return;
    void *raw = translateVaLocked(vm_id, stream_va, stream_size);
    if (!raw) return;

    const auto *insns = static_cast<const uint64_t *>(raw);
    const uint32_t count = stream_size / sizeof(uint64_t);
    uint64_t regs[128] = {0};

    auto readPair64 = [&](uint8_t r) -> uint64_t {
      return regs[r & 0x7fU];
    };

    for (uint32_t i = 0; i < count; ++i) {
      const uint64_t insn = insns[i];
      const uint8_t op = static_cast<uint8_t>((insn >> 56) & 0xffU);
      stats.csf_insns_executed++;

      if (op == kCsfNop || op == kCsfWait) {
        continue;
      } else if (op == kCsfMove48) {
        uint8_t dst = static_cast<uint8_t>((insn >> 48) & 0x7fU);
        regs[dst] = insn & 0xffffffffffffULL;
      } else if (op == kCsfMove32) {
        uint8_t dst = static_cast<uint8_t>((insn >> 48) & 0x7fU);
        regs[dst] = insn & 0xffffffffULL;
      } else if (op == kCsfCall || op == kCsfJump) {
        uint8_t addr_r = static_cast<uint8_t>((insn >> 40) & 0x7fU);
        uint8_t len_r = static_cast<uint8_t>((insn >> 32) & 0x7fU);
        uint64_t target_va = readPair64(addr_r);
        uint32_t target_sz = static_cast<uint32_t>(regs[len_r]);
        executeCsStreamLocked(vm_id, group_id, queue_index, target_va, target_sz, depth + 1U);
        if (op == kCsfJump) break;
      } else if (op == kCsfSyncAdd32 || op == kCsfSyncSet32 ||
                 op == kCsfSyncAdd64 || op == kCsfSyncSet64) {
        uint8_t addr_r = static_cast<uint8_t>((insn >> 40) & 0x7fU);
        uint8_t data_r = static_cast<uint8_t>((insn >> 32) & 0x7fU);
        uint8_t scope = static_cast<uint8_t>((insn >> 1) & 0x3U);
        uint64_t target_va = readPair64(addr_r);
        uint64_t val = regs[data_r];
        stats.sync_ops_executed++;
        if (void *p = translateVaLocked(vm_id, target_va, sizeof(uint64_t))) {
          if (op == kCsfSyncAdd32) {
            *static_cast<uint32_t *>(p) += static_cast<uint32_t>(val);
          } else if (op == kCsfSyncSet32) {
            *static_cast<uint32_t *>(p) = static_cast<uint32_t>(val);
          } else if (op == kCsfSyncAdd64) {
            *static_cast<uint64_t *>(p) += val;
          } else {
            *static_cast<uint64_t *>(p) = val;
          }
        }
        if (trace_rec) {
          const char *kind = (op == kCsfSyncAdd64 || op == kCsfSyncAdd32) ? "sync_add" : "sync_set";
          output_trace_record_sync(trace_rec, group_id, queue_index, target_va, val, scope, kind);
        }
      } else if (op == kCsfSyncWait32 || op == kCsfSyncWait64) {
        stats.sync_ops_executed++;
      } else if (op == kCsfRunCompute || op == kCsfRunTiler || op == kCsfRunIdvs ||
                 op == kCsfRunFragment || op == kCsfRunFullscreen || op == kCsfRunComputeIndirect) {
        OutputShaderDispatchRecord rec{};
        rec.seq_id = ++dispatch_seq;
        rec.group_id = group_id;
        rec.queue_index = queue_index;
        rec.opcode = op;
        rec.raw_insn = insn;
        rec.wg_x = static_cast<uint32_t>(regs[37] ? regs[37] : 1U);
        rec.wg_y = static_cast<uint32_t>(regs[38] ? regs[38] : 1U);
        rec.wg_z = static_cast<uint32_t>(regs[39] ? regs[39] : 1U);
        rec.task_axis_or_cfg = static_cast<uint32_t>(regs[33]);
        rec.srdt_va = regs[6];
        rec.spd_va = regs[22];
        rec.fbd_va = regs[40];

        if (op == kCsfRunCompute || op == kCsfRunComputeIndirect) stats.run_compute_dispatches++;
        else if (op == kCsfRunIdvs) stats.run_idvs_dispatches++;
        else if (op == kCsfRunFragment || op == kCsfRunFullscreen) stats.run_fragment_dispatches++;
        else if (op == kCsfRunTiler) stats.run_tiler_dispatches++;

        // Inspect SPD and hash the Valhall ISA object code bytes if mapped.
        std::strcpy(rec.shader_isa_sha256, "0000000000000000000000000000000000000000000000000000000000000000");
        if (rec.spd_va != 0ULL) {
          if (const auto *spd = static_cast<const ValhallSpd *>(translateVaLocked(vm_id, rec.spd_va, sizeof(ValhallSpd)))) {
            rec.shader_va = spd->shader_va;
            rec.shader_size_bytes = spd->shader_size;
            if (spd->workgroup_x) rec.wg_x = spd->workgroup_x;
            if (spd->workgroup_y) rec.wg_y = spd->workgroup_y;
            if (spd->workgroup_z) rec.wg_z = spd->workgroup_z;
            if (spd->shader_va != 0ULL && spd->shader_size > 0U) {
              if (const auto *isa = static_cast<const uint8_t *>(translateVaLocked(vm_id, spd->shader_va, spd->shader_size))) {
                output_trace_sha256_hex(isa, spd->shader_size, rec.shader_isa_sha256);
              }
            }
          }
        }

        if (trace_rec) output_trace_record_dispatch(trace_rec, &rec);
        if (run_hook) run_hook(&rec, run_hook_ud);
      }
    }
  }
};

PanthorEmuState &state() {
  static PanthorEmuState s;
  return s;
}

int emu_open(const char *path, int flags, unsigned int mode) {
  (void)flags;
  (void)mode;
  if (!path) {
    errno = EINVAL;
    return -1;
  }
  auto &st = state();
  std::lock_guard<std::mutex> lk(st.mu);
  st.stats.open_calls++;
  int fd = st.next_fd++;
  st.open_fds[fd] = true;
  return fd;
}

int emu_close(int fd) {
  auto &st = state();
  std::lock_guard<std::mutex> lk(st.mu);
  st.stats.close_calls++;
  auto it = st.open_fds.find(fd);
  if (it == st.open_fds.end()) {
    errno = EBADF;
    return -1;
  }
  st.open_fds.erase(it);
  return 0;
}

int emu_is_fd(int fd) {
  auto &st = state();
  std::lock_guard<std::mutex> lk(st.mu);
  return st.open_fds.count(fd) ? 1 : 0;
}

void *emu_mmap(void *addr, size_t len, int prot, int flags, int fd, int64_t off) {
  (void)addr;
  (void)prot;
  (void)flags;
  auto &st = state();
  std::lock_guard<std::mutex> lk(st.mu);
  st.stats.mmap_calls++;
  if (!st.open_fds.count(fd)) {
    errno = EBADF;
    return MAP_FAILED;
  }
  auto it = st.cookie_to_bo.find(static_cast<uint64_t>(off));
  if (it == st.cookie_to_bo.end()) {
    errno = EINVAL;
    return MAP_FAILED;
  }
  auto &bo = st.bos[it->second];
  if (len > bo.size) {
    errno = EINVAL;
    return MAP_FAILED;
  }
  return bo.host_mem;
}

int emu_munmap(void *addr, size_t len) {
  (void)addr;
  (void)len;
  auto &st = state();
  std::lock_guard<std::mutex> lk(st.mu);
  st.stats.munmap_calls++;
  return 0;
}

int emu_poll(void *fds, unsigned long nfds, int timeout_ms) {
  (void)fds;
  (void)nfds;
  (void)timeout_ms;
  return 0;
}

int emu_ioctl(int fd, unsigned long req, void *arg) {
  auto &st = state();
  std::lock_guard<std::mutex> lk(st.mu);
  st.stats.ioctl_calls++;
  if (!st.open_fds.count(fd)) {
    errno = EBADF;
    return -1;
  }

  const unsigned int nr = _IOC_NR(req);

  // Standard DRM syncobj IOCTLs
  if (nr == 0xbfU) {  // DRM_IOCTL_SYNCOBJ_CREATE
    auto *sc = static_cast<struct drm_syncobj_create *>(arg);
    uint32_t h = st.next_syncobj_handle++;
    st.syncobjs[h] = EmuSyncobj{h, (sc->flags & DRM_SYNCOBJ_CREATE_SIGNALED) ? 1ULL : 0ULL};
    sc->handle = h;
    return 0;
  }
  if (nr == 0xc0U) {  // DRM_IOCTL_SYNCOBJ_DESTROY
    auto *sd = static_cast<struct drm_syncobj_destroy *>(arg);
    st.syncobjs.erase(sd->handle);
    return 0;
  }
  if (nr == 0xc3U || nr == 0xcaU) {  // SYNCOBJ_WAIT / TIMELINE_WAIT
    return 0;
  }
  if (nr == 0xc5U) {  // SYNCOBJ_SIGNAL
    auto *sa = static_cast<struct drm_syncobj_array *>(arg);
    const auto *handles = reinterpret_cast<const uint32_t *>(static_cast<uintptr_t>(sa->handles));
    for (uint32_t i = 0; i < sa->count_handles; ++i) {
      if (auto it = st.syncobjs.find(handles[i]); it != st.syncobjs.end()) it->second.value = 1ULL;
    }
    return 0;
  }
  if (nr == 0xcbU) {  // SYNCOBJ_QUERY
    auto *ta = static_cast<struct drm_syncobj_timeline_array *>(arg);
    const auto *handles = reinterpret_cast<const uint32_t *>(static_cast<uintptr_t>(ta->handles));
    auto *points = reinterpret_cast<uint64_t *>(static_cast<uintptr_t>(ta->points));
    for (uint32_t i = 0; i < ta->count_handles; ++i) {
      auto it = st.syncobjs.find(handles[i]);
      points[i] = (it != st.syncobjs.end()) ? it->second.value : 0ULL;
    }
    return 0;
  }
  if (nr == 0x09U) {  // DRM_IOCTL_GEM_CLOSE
    auto *gc = static_cast<struct drm_gem_close *>(arg);
    auto bit = st.bos.find(gc->handle);
    if (bit != st.bos.end()) {
      if (bit->second.host_mem) ::munmap(bit->second.host_mem, bit->second.size);
      st.cookie_to_bo.erase(bit->second.mmap_offset);
      st.bos.erase(bit);
    }
    return 0;
  }

  if (nr < DRM_COMMAND_BASE) {
    return 0;
  }
  const unsigned int panthor_id = nr - DRM_COMMAND_BASE;
  switch (panthor_id) {
    case DRM_PANTHOR_DEV_QUERY: {
      auto *q = static_cast<struct drm_panthor_dev_query *>(arg);
      if (q->type == DRM_PANTHOR_DEV_QUERY_GPU_INFO) {
        struct drm_panthor_gpu_info info{};
        info.gpu_id = 0x11820000U;  // Mali-G715 (v11)
        info.gpu_rev = 0U;
        info.csf_id = (1U << 24) | (3U << 16) | (8U << 8) | 8U;
        info.l2_features = 0x07130206U;
        info.tiler_features = 0x00000809U;
        info.mem_features = 0x00000001U;
        info.mmu_features = 0x00002830U;  // 48-bit VA, 40-bit PA
        info.shader_present = 0x7fULL;
        info.tiler_present = 0x1ULL;
        info.l2_present = 0x1ULL;
        if (!q->pointer) {
          q->size = sizeof(info);
        } else {
          std::memcpy(reinterpret_cast<void *>(static_cast<uintptr_t>(q->pointer)), &info,
                      q->size < sizeof(info) ? q->size : sizeof(info));
        }
      } else if (q->type == DRM_PANTHOR_DEV_QUERY_CSIF_INFO) {
        struct drm_panthor_csif_info info{};
        info.csg_slot_count = 8U;
        info.cs_slot_count = 8U;
        info.cs_reg_count = 96U;
        info.scoreboard_slot_count = 8U;
        info.unpreserved_cs_reg_count = 4U;
        if (!q->pointer) {
          q->size = sizeof(info);
        } else {
          std::memcpy(reinterpret_cast<void *>(static_cast<uintptr_t>(q->pointer)), &info,
                      q->size < sizeof(info) ? q->size : sizeof(info));
        }
      } else if (q->type == DRM_PANTHOR_DEV_QUERY_MMU_INFO) {
        struct drm_panthor_mmu_info info{};
        info.page_size_bitmap = 0x1000ULL;
        if (!q->pointer) {
          q->size = sizeof(info);
        } else {
          std::memcpy(reinterpret_cast<void *>(static_cast<uintptr_t>(q->pointer)), &info,
                      q->size < sizeof(info) ? q->size : sizeof(info));
        }
      } else if (q->type == DRM_PANTHOR_DEV_QUERY_GROUP_PRIORITIES_INFO) {
        struct drm_panthor_group_priorities_info info{};
        info.allowed_mask = 0x7U;
        if (!q->pointer) {
          q->size = sizeof(info);
        } else {
          std::memcpy(reinterpret_cast<void *>(static_cast<uintptr_t>(q->pointer)), &info,
                      q->size < sizeof(info) ? q->size : sizeof(info));
        }
      }
      return 0;
    }
    case DRM_PANTHOR_VM_CREATE: {
      auto *vc = static_cast<struct drm_panthor_vm_create *>(arg);
      uint32_t id = st.next_vm_id++;
      uint64_t range = vc->user_va_range ? vc->user_va_range : (1ULL << 46);
      st.vms[id] = EmuVm{id, range, {}};
      vc->id = id;
      vc->user_va_range = range;
      return 0;
    }
    case DRM_PANTHOR_VM_DESTROY: {
      auto *vd = static_cast<struct drm_panthor_vm_destroy *>(arg);
      st.vms.erase(vd->id);
      return 0;
    }
    case DRM_PANTHOR_VM_GET_STATE: {
      auto *vs = static_cast<struct drm_panthor_vm_get_state *>(arg);
      vs->state = DRM_PANTHOR_VM_STATE_USABLE;
      return 0;
    }
    case DRM_PANTHOR_BO_CREATE: {
      auto *bc = static_cast<struct drm_panthor_bo_create *>(arg);
      uint64_t aligned = (bc->size + 4095ULL) & ~4095ULL;
      if (aligned == 0) aligned = 4096ULL;
      void *mem = ::mmap(nullptr, aligned, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      if (mem == MAP_FAILED) {
        errno = ENOMEM;
        return -1;
      }
      uint32_t h = st.next_bo_handle++;
      uint64_t cookie = st.next_mmap_cookie;
      st.next_mmap_cookie += aligned + 4096ULL;
      st.bos[h] = EmuBo{h, aligned, bc->flags, cookie, mem, {}};
      st.cookie_to_bo[cookie] = h;
      bc->handle = h;
      bc->size = aligned;
      st.stats.bo_creates++;
      return 0;
    }
    case DRM_PANTHOR_BO_MMAP_OFFSET: {
      auto *mo = static_cast<struct drm_panthor_bo_mmap_offset *>(arg);
      auto it = st.bos.find(mo->handle);
      if (it == st.bos.end()) {
        errno = ENOENT;
        return -1;
      }
      mo->offset = it->second.mmap_offset;
      return 0;
    }
    case DRM_PANTHOR_VM_BIND: {
      auto *vb = static_cast<struct drm_panthor_vm_bind *>(arg);
      auto vit = st.vms.find(vb->vm_id);
      if (vit == st.vms.end()) {
        errno = EINVAL;
        return -1;
      }
      const auto *ops = reinterpret_cast<const struct drm_panthor_vm_bind_op *>(
          static_cast<uintptr_t>(vb->ops.array));
      for (uint32_t i = 0; i < vb->ops.count; ++i) {
        const uint32_t op_type = ops[i].flags & DRM_PANTHOR_VM_BIND_OP_TYPE_MASK;
        if (op_type == DRM_PANTHOR_VM_BIND_OP_TYPE_MAP) {
          vit->second.mappings.push_back(
              EmuVaMapping{ops[i].va, ops[i].size, ops[i].bo_handle, ops[i].bo_offset, ops[i].flags});
          if (st.trace_rec) {
            OutputVaBindingRecord br{ops[i].bo_handle, ops[i].va, ops[i].size, ops[i].flags};
            output_trace_record_va_binding(st.trace_rec, &br);
          }
        } else if (op_type == DRM_PANTHOR_VM_BIND_OP_TYPE_UNMAP) {
          auto &maps = vit->second.mappings;
          for (auto mit = maps.begin(); mit != maps.end();) {
            if (mit->va == ops[i].va && mit->size == ops[i].size) mit = maps.erase(mit);
            else ++mit;
          }
        }
      }
      st.stats.vm_binds++;
      return 0;
    }
    case DRM_PANTHOR_TILER_HEAP_CREATE: {
      auto *hc = static_cast<struct drm_panthor_tiler_heap_create *>(arg);
      uint32_t h = st.next_heap_handle++;
      uint64_t ctx_va = st.next_heap_va;
      uint64_t chunk_va = ctx_va + 4096ULL;
      st.next_heap_va += (hc->chunk_size ? hc->chunk_size : 1048576ULL) + 65536ULL;
      st.heaps[h] = EmuHeap{h, hc->vm_id, ctx_va, chunk_va, hc->chunk_size};
      hc->handle = h;
      hc->tiler_heap_ctx_gpu_va = ctx_va;
      hc->first_heap_chunk_gpu_va = chunk_va;
      st.stats.tiler_heap_creates++;
      return 0;
    }
    case DRM_PANTHOR_TILER_HEAP_DESTROY: {
      auto *hd = static_cast<struct drm_panthor_tiler_heap_destroy *>(arg);
      st.heaps.erase(hd->handle);
      return 0;
    }
    case DRM_PANTHOR_GROUP_CREATE: {
      auto *gc = static_cast<struct drm_panthor_group_create *>(arg);
      uint32_t h = st.next_group_handle++;
      st.groups[h] = EmuGroup{h, gc->vm_id, gc->queues.count, 0U, 0U};
      gc->group_handle = h;
      st.stats.group_creates++;
      return 0;
    }
    case DRM_PANTHOR_GROUP_DESTROY: {
      auto *gd = static_cast<struct drm_panthor_group_destroy *>(arg);
      st.groups.erase(gd->group_handle);
      return 0;
    }
    case DRM_PANTHOR_GROUP_GET_STATE: {
      auto *gs = static_cast<struct drm_panthor_group_get_state *>(arg);
      auto git = st.groups.find(gs->group_handle);
      gs->state = (git != st.groups.end()) ? git->second.state : 0U;
      gs->fatal_queues = (git != st.groups.end()) ? git->second.fatal_queues : 0U;
      return 0;
    }
    case DRM_PANTHOR_GROUP_SUBMIT: {
      auto *gs = static_cast<struct drm_panthor_group_submit *>(arg);
      auto git = st.groups.find(gs->group_handle);
      if (git == st.groups.end()) {
        errno = EINVAL;
        return -1;
      }
      const auto *qsubs = reinterpret_cast<const struct drm_panthor_queue_submit *>(
          static_cast<uintptr_t>(gs->queue_submits.array));
      for (uint32_t i = 0; i < gs->queue_submits.count; ++i) {
        const auto &qs = qsubs[i];
        if (qs.stream_addr != 0ULL && qs.stream_size >= sizeof(uint64_t)) {
          st.executeCsStreamLocked(git->second.vm_id, git->second.handle, qs.queue_index,
                                   qs.stream_addr, qs.stream_size, 0U);
        }
        const auto *sops = reinterpret_cast<const struct drm_panthor_sync_op *>(
            static_cast<uintptr_t>(qs.syncs.array));
        for (uint32_t s = 0; s < qs.syncs.count; ++s) {
          if (sops[s].flags & DRM_PANTHOR_SYNC_OP_SIGNAL) {
            if (auto sit = st.syncobjs.find(sops[s].handle); sit != st.syncobjs.end()) {
              sit->second.value = sops[s].timeline_value ? sops[s].timeline_value : 1ULL;
            }
          }
        }
      }
      st.stats.group_submits++;
      return 0;
    }
    case DRM_PANTHOR_BO_SET_LABEL:
    case DRM_PANTHOR_SET_USER_MMIO_OFFSET:
    case DRM_PANTHOR_BO_SYNC:
    case DRM_PANTHOR_BO_QUERY_INFO:
      return 0;
    default:
      errno = EINVAL;
      return -1;
  }
}

void emu_get_stats(PanthorEmuStats *out) {
  if (!out) return;
  auto &st = state();
  std::lock_guard<std::mutex> lk(st.mu);
  *out = st.stats;
}

void emu_reset_stats(void) {
  auto &st = state();
  std::lock_guard<std::mutex> lk(st.mu);
  st.stats = PanthorEmuStats{};
}

void emu_set_run_hook(PanthorEmuGpuRunHookFn fn, void *ud) {
  auto &st = state();
  std::lock_guard<std::mutex> lk(st.mu);
  st.run_hook = fn;
  st.run_hook_ud = ud;
}

void emu_attach_trace(OutputTraceRecorder *rec) {
  auto &st = state();
  std::lock_guard<std::mutex> lk(st.mu);
  st.trace_rec = rec;
}

const PanthorBackendOps kDefaultOps = {
    PANTHOR_EMU_ABI_VERSION,
    "libpanthor_emu_x86_64",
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
};

}  // namespace

extern "C" {

const PanthorBackendOps *panthor_emu_default_ops(void) { return &kDefaultOps; }

void panthor_emu_reset_all(void) {
  auto &st = state();
  std::lock_guard<std::mutex> lk(st.mu);
  for (auto &kv : st.bos) {
    if (kv.second.host_mem) ::munmap(kv.second.host_mem, kv.second.size);
  }
  st.open_fds.clear();
  st.vms.clear();
  st.bos.clear();
  st.cookie_to_bo.clear();
  st.groups.clear();
  st.heaps.clear();
  st.syncobjs.clear();
  st.stats = PanthorEmuStats{};
  st.dispatch_seq = 0;
  st.next_fd = kPanthorVirtualFdBase;
  st.next_vm_id = 1;
  st.next_bo_handle = 1;
  st.next_group_handle = 1;
  st.next_heap_handle = 1;
  st.next_syncobj_handle = 1;
  st.next_mmap_cookie = kMmapCookieBase;
  st.next_heap_va = kTilerHeapVaBase;
}

}  // extern "C"
