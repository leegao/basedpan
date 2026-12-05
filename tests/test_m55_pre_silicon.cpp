#include <dlfcn.h>
#include <drm.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "lifted_csffw.h"
#include "mali_kbase_backend_abi.h"
#include "mali_kbase_uapi.h"
#include "panthor2kbase/output_trace.h"
#include "panthor2kbase/panthor_adapter.h"
#include "panthor2kbase/panthor_backend_abi.h"
#include "panthor2kbase/valhall_desc.h"
#include "panthor2kbase_spec_gen.hpp"
#include "panthor_drm.h"

#define CHECK(cond)                                                                      \
  do {                                                                                   \
    if (!(cond)) {                                                                       \
      std::fprintf(stderr, "CHECK FAILED at %s:%d: %s (errno=%d)\n", __FILE__, __LINE__, \
                   #cond, errno);                                                        \
      std::abort();                                                                      \
    }                                                                                    \
  } while (0)

namespace {

int64_t monotonicNowNs() {
  struct timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + static_cast<int64_t>(ts.tv_nsec);
}

uint64_t encMove48(uint8_t dst, uint64_t imm48) {
  return (0x01ULL << 56) | (static_cast<uint64_t>(dst) << 48) | (imm48 & 0xffffffffffffULL);
}

uint64_t encSyncSet64(uint8_t addr_r, uint8_t data_r) {
  return (0x34ULL << 56) | (static_cast<uint64_t>(addr_r) << 40) |
         (static_cast<uint64_t>(data_r) << 32);
}

uint64_t encWait(uint16_t mask) {
  return (0x03ULL << 56) | (static_cast<uint64_t>(mask) << 16);
}

/* Strict Husky kernel validation spy wrapping libmali_kbase_emu_stub.so.
 * Enforces real Husky mali_kbase.ko constraints that permissive emulators skip:
 *   1. mali_kbase_mmap.c:449-450: rejects addr != nullptr or MAP_FIXED with -EINVAL.
 *   2. mali_kbase_mem.c:942-968: rejects MEM_SYNC type outside {1, 2} with -EINVAL.
 *   3. mali_kbase_csf.c:1339-1342: rejects group_create core_max > hweight64(mask).
 *   4. Optional async mode: defers CS_QUEUE_KICK retirement to a background thread (>100ms).
 */
struct StrictHuskySpy {
  const MaliKbaseBackendOps *base = nullptr;
  std::mutex mu;

  /* M5.5.1 tracking */
  uint32_t bad_mmap_calls = 0;
  std::vector<uint64_t> exec_fixed_addrs;
  std::vector<uint64_t> fixed_va_addrs;

  /* M5.5.2 async retirement */
  bool async_mode = false;
  uint32_t async_delay_ms = 120;
  std::vector<std::thread> bg_threads;

  /* M5.5.3 tracking */
  std::unordered_map<int, std::vector<std::pair<uint64_t, uint64_t>>> event_bos_by_fd;
  std::vector<uint32_t> mem_sync_types;
  bool fail_next_mem_sync = false;
  uint8_t last_group_prio = 0xff;
  uint8_t last_group_frag_max = 0;
  uint8_t last_group_comp_max = 0;
  uint8_t last_group_tiler_max = 0;

  /* M5.5.4 tracking */
  bool emulate_mem_import = false;
  uint32_t mem_import_umm_calls = 0;
  bool emulate_glb_and_timeinfo = false;
  uint32_t glb_iface_calls = 0;
  uint32_t timeinfo_calls = 0;

  void joinAsyncThreads() {
    std::vector<std::thread> local;
    {
      std::lock_guard<std::mutex> lk(mu);
      local.swap(bg_threads);
    }
    for (auto &t : local) {
      if (t.joinable()) t.join();
    }
  }
};

StrictHuskySpy *g_spy = nullptr;

int spyOpen(const char *path, int flags, unsigned int mode) {
  return g_spy->base->open_mali(path, flags, mode);
}

int spyClose(int fd) { return g_spy->base->close_mali(fd); }

void *spyMmap(void *addr, size_t len, int prot, int flags, int fd, int64_t off) {
  if (addr != nullptr || (flags & MAP_FIXED) != 0) {
    std::lock_guard<std::mutex> lk(g_spy->mu);
    g_spy->bad_mmap_calls++;
    errno = EINVAL;
    return MAP_FAILED;
  }
  return g_spy->base->mmap_mali(addr, len, prot, flags, fd, off);
}

int spyMunmap(void *addr, size_t len) { return g_spy->base->munmap_mali(addr, len); }

int spyIoctl(int fd, unsigned long req, void *arg) {
  if (req == KBASE_IOCTL_MEM_ALLOC_EX && arg) {
    auto *ma = static_cast<union kbase_ioctl_mem_alloc_ex *>(arg);
    if (ma->in.flags & BASE_MEM_FIXED) {
      std::lock_guard<std::mutex> lk(g_spy->mu);
      if (ma->in.flags & BASE_MEM_PROT_GPU_EX) {
        g_spy->exec_fixed_addrs.push_back(ma->in.fixed_address);
      } else {
        g_spy->fixed_va_addrs.push_back(ma->in.fixed_address);
      }
    }
  }

  if (req == KBASE_IOCTL_MEM_ALLOC && arg) {
    auto *ma = static_cast<union kbase_ioctl_mem_alloc *>(arg);
    const bool is_event = (ma->in.flags & BASE_MEM_CSF_EVENT) != 0ULL;
    const uint64_t sz = ma->in.va_pages << 12;
    int rc = g_spy->base->ioctl_mali(fd, req, arg);
    if (rc == 0 && is_event) {
      std::lock_guard<std::mutex> lk(g_spy->mu);
      g_spy->event_bos_by_fd[fd].push_back({ma->out.gpu_va, sz});
    }
    return rc;
  }

  if (req == KBASE_IOCTL_MEM_SYNC && arg) {
    auto *ms = static_cast<struct kbase_ioctl_mem_sync *>(arg);
    {
      std::lock_guard<std::mutex> lk(g_spy->mu);
      g_spy->mem_sync_types.push_back(ms->type);
      if (g_spy->fail_next_mem_sync) {
        g_spy->fail_next_mem_sync = false;
        errno = EINVAL;
        return -1;
      }
    }
    /* Enforce husky mali_kbase_mem.c:942-968: only 1 (MSYNC) and 2 (CSYNC) are valid. */
    if (ms->type != 1U && ms->type != 2U) {
      errno = EINVAL;
      return -1;
    }
    return 0;
  }

  if ((req == KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_112 ||
       req == KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_64 ||
       req == KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_1_18 ||
       req == KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_1_6) &&
      arg) {
    uint64_t tmask = 0, fmask = 0, cmask = 0;
    uint8_t tmax = 0, fmax = 0, cmax = 0, prio = 0;
    if (req == KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_112) {
      auto *c = static_cast<union kbase_ioctl_cs_queue_group_create_112 *>(arg);
      tmask = c->in.tiler_mask;
      fmask = c->in.fragment_mask;
      cmask = c->in.compute_mask;
      tmax = c->in.tiler_max;
      fmax = c->in.fragment_max;
      cmax = c->in.compute_max;
      prio = c->in.priority;
    } else if (req == KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_64) {
      auto *c = static_cast<union kbase_ioctl_cs_queue_group_create_64 *>(arg);
      tmask = c->in.tiler_mask;
      fmask = c->in.fragment_mask;
      cmask = c->in.compute_mask;
      tmax = c->in.tiler_max;
      fmax = c->in.fragment_max;
      cmax = c->in.compute_max;
      prio = c->in.priority;
    } else if (req == KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_1_18) {
      auto *c = static_cast<union kbase_ioctl_cs_queue_group_create_1_18 *>(arg);
      tmask = c->in.tiler_mask;
      fmask = c->in.fragment_mask;
      cmask = c->in.compute_mask;
      tmax = c->in.tiler_max;
      fmax = c->in.fragment_max;
      cmax = c->in.compute_max;
      prio = c->in.priority;
    } else {
      auto *c = static_cast<union kbase_ioctl_cs_queue_group_create_1_6 *>(arg);
      tmask = c->in.tiler_mask;
      fmask = c->in.fragment_mask;
      cmask = c->in.compute_mask;
      tmax = c->in.tiler_max;
      fmax = c->in.fragment_max;
      cmax = c->in.compute_max;
      prio = c->in.priority;
    }
    /* Enforce husky mali_kbase_csf.c:1339-1342 strictly. */
    if (tmax > static_cast<uint8_t>(__builtin_popcountll(tmask)) ||
        fmax > static_cast<uint8_t>(__builtin_popcountll(fmask)) ||
        cmax > static_cast<uint8_t>(__builtin_popcountll(cmask))) {
      errno = EINVAL;
      return -1;
    }
    {
      std::lock_guard<std::mutex> lk(g_spy->mu);
      g_spy->last_group_prio = prio;
      g_spy->last_group_tiler_max = tmax;
      g_spy->last_group_frag_max = fmax;
      g_spy->last_group_comp_max = cmax;
    }
  }

  if (req == KBASE_IOCTL_MEM_IMPORT && arg && g_spy->emulate_mem_import) {
    auto *mi = static_cast<union kbase_ioctl_mem_import *>(arg);
    if (mi->in.type == BASE_MEM_IMPORT_TYPE_UMM) {
      {
        std::lock_guard<std::mutex> lk(g_spy->mu);
        g_spy->mem_import_umm_calls++;
      }
      union kbase_ioctl_mem_alloc ma{};
      ma.in.va_pages = 1;
      ma.in.commit_pages = 1;
      ma.in.flags = BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_CPU_WR | BASE_MEM_PROT_GPU_RD |
                    BASE_MEM_PROT_GPU_WR | BASE_MEM_SAME_VA | BASE_MEM_COHERENT_LOCAL;
      if (g_spy->base->ioctl_mali(fd, KBASE_IOCTL_MEM_ALLOC, &ma) == 0) {
        mi->out.gpu_va = ma.out.gpu_va;
        mi->out.va_pages = 1;
        mi->out.flags = ma.out.flags;
        return 0;
      }
    }
  }

  if (req == KBASE_IOCTL_CS_GET_GLB_IFACE && arg && g_spy->emulate_glb_and_timeinfo) {
    auto *gi = static_cast<union kbase_ioctl_cs_get_glb_iface *>(arg);
    {
      std::lock_guard<std::mutex> lk(g_spy->mu);
      g_spy->glb_iface_calls++;
    }
    gi->out.glb_version = 0x00010300U;
    gi->out.group_num = 12U;
    gi->out.total_stream_num = 48U;
    return 0;
  }

  if (req == KBASE_IOCTL_GET_CPU_GPU_TIMEINFO && arg && g_spy->emulate_glb_and_timeinfo) {
    auto *ti = static_cast<union kbase_ioctl_get_cpu_gpu_timeinfo *>(arg);
    {
      std::lock_guard<std::mutex> lk(g_spy->mu);
      g_spy->timeinfo_calls++;
    }
    ti->out.timestamp = 0x123456789ULL;
    ti->out.cycle_counter = 0x1000ULL;
    return 0;
  }

  if (req == KBASE_IOCTL_CS_QUEUE_KICK && arg && g_spy->async_mode) {
    struct kbase_ioctl_cs_queue_kick kick_copy =
        *static_cast<const struct kbase_ioctl_cs_queue_kick *>(arg);
    const uint32_t delay_ms = g_spy->async_delay_ms;
    std::lock_guard<std::mutex> lk(g_spy->mu);
    g_spy->bg_threads.emplace_back([fd, kick_copy, delay_ms]() {
      std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
      struct kbase_ioctl_cs_queue_kick k = kick_copy;
      g_spy->base->ioctl_mali(fd, KBASE_IOCTL_CS_QUEUE_KICK, &k);
    });
    return 0;
  }

  return g_spy->base->ioctl_mali(fd, req, arg);
}

/* M5.5.1: Verify zero MAP_FIXED, FIXED_VA_ZONE, collision-free EXEC_FIXED_VA, and
 * bidirectional GPU-to-CPU staging sync on BOTH adapter and panthor_emu. */
void testM551VaAndBidirectionalSync(const MaliKbaseBackendOps *kbase_base) {
  StrictHuskySpy spy{};
  spy.base = kbase_base;
  g_spy = &spy;

  MaliKbaseBackendOps ops = *kbase_base;
  ops.backend_name = "strict_husky_spy";
  ops.open_mali = spyOpen;
  ops.close_mali = spyClose;
  ops.ioctl_mali = spyIoctl;
  ops.mmap_mali = spyMmap;
  ops.munmap_mali = spyMunmap;

  const auto *cfg = panthor2kbase::gen::lookupBuiltinProfile("husky_r54p1_v1_38");
  CHECK(cfg != nullptr);
  CHECK(cfg->dof.va_strategy == panthor2kbase::VaStrategy::kFixedVa);

  panthor2kbase::PanthorToKbaseAdapter adapter(*cfg, &ops);
  int fd = adapter.openDrm("/dev/dri/renderD128", O_RDWR, 0);
  CHECK(fd >= 0);

  struct drm_panthor_gpu_info ginfo{};
  struct drm_panthor_dev_query dq{};
  dq.type = DRM_PANTHOR_DEV_QUERY_GPU_INFO;
  dq.size = sizeof(ginfo);
  dq.pointer = reinterpret_cast<uintptr_t>(&ginfo);
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_DEV_QUERY, &dq) == 0);
  CHECK((ginfo.mmu_features & 0xFFU) == 48U);

  struct drm_panthor_vm_create vc{};
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_VM_CREATE, &vc) == 0);
  CHECK(vc.user_va_range == (1ULL << 48));

  /* 1. Bind two executable shader BOs sharing the exact same low 32 bits (modulo-4 GiB collision
   * under old code) and verify distinct EXEC_FIXED_VA allocations in [2^47+4GiB, 2^47+8GiB). */
  struct drm_panthor_bo_create sh1{};
  sh1.size = 4096;
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_BO_CREATE, &sh1) == 0);
  struct drm_panthor_bo_create sh2{};
  sh2.size = 4096;
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_BO_CREATE, &sh2) == 0);

  struct drm_panthor_vm_bind_op sh_ops[2]{};
  sh_ops[0].flags = DRM_PANTHOR_VM_BIND_OP_TYPE_MAP; /* executable */
  sh_ops[0].bo_handle = sh1.handle;
  sh_ops[0].va = 0x100010000ULL;
  sh_ops[0].size = 4096;
  sh_ops[1].flags = DRM_PANTHOR_VM_BIND_OP_TYPE_MAP; /* executable, same low 32 bits! */
  sh_ops[1].bo_handle = sh2.handle;
  sh_ops[1].va = 0x200010000ULL;
  sh_ops[1].size = 4096;
  struct drm_panthor_vm_bind vb_sh{};
  vb_sh.vm_id = vc.id;
  vb_sh.ops.stride = sizeof(struct drm_panthor_vm_bind_op);
  vb_sh.ops.count = 2;
  vb_sh.ops.array = reinterpret_cast<uintptr_t>(sh_ops);
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_VM_BIND, &vb_sh) == 0);
  CHECK(spy.exec_fixed_addrs.size() == 2U);
  CHECK(spy.exec_fixed_addrs[0] != spy.exec_fixed_addrs[1]);
  CHECK(spy.exec_fixed_addrs[0] >= 0x800100000000ULL && spy.exec_fixed_addrs[0] < 0x800200000000ULL);
  CHECK(spy.exec_fixed_addrs[1] >= 0x800100000000ULL && spy.exec_fixed_addrs[1] < 0x800200000000ULL);

  /* 2. Pre-bind mmap a NOEXEC data BO (staging buffer), bind into FIXED_VA_ZONE, have the GPU
   * write 0xDEADBEEFCAFE1234ULL to it via SYNC_SET64, and verify CPU reads it back! */
  struct drm_panthor_bo_create data_bo{};
  data_bo.size = 4096;
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_BO_CREATE, &data_bo) == 0);
  struct drm_panthor_bo_mmap_offset dmo{};
  dmo.handle = data_bo.handle;
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_BO_MMAP_OFFSET, &dmo) == 0);
  auto *prebind_cpu = static_cast<uint64_t *>(
      adapter.mmapDrm(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, dmo.offset));
  CHECK(prebind_cpu != MAP_FAILED && prebind_cpu != nullptr);
  prebind_cpu[0] = 0x1111111111111111ULL;

  struct drm_panthor_bo_create cs_bo{};
  cs_bo.size = 4096;
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_BO_CREATE, &cs_bo) == 0);

  const uint64_t data_va = 0x800200100000ULL; /* Inside FIXED_VA_ZONE */
  const uint64_t cs_va = 0x800200200000ULL;
  struct drm_panthor_vm_bind_op noexec_ops[2]{};
  noexec_ops[0].flags = DRM_PANTHOR_VM_BIND_OP_TYPE_MAP | DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC;
  noexec_ops[0].bo_handle = data_bo.handle;
  noexec_ops[0].va = data_va;
  noexec_ops[0].size = 4096;
  noexec_ops[1].flags = DRM_PANTHOR_VM_BIND_OP_TYPE_MAP | DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC;
  noexec_ops[1].bo_handle = cs_bo.handle;
  noexec_ops[1].va = cs_va;
  noexec_ops[1].size = 4096;
  struct drm_panthor_vm_bind vb_data{};
  vb_data.vm_id = vc.id;
  vb_data.ops.stride = sizeof(struct drm_panthor_vm_bind_op);
  vb_data.ops.count = 2;
  vb_data.ops.array = reinterpret_cast<uintptr_t>(noexec_ops);
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_VM_BIND, &vb_data) == 0);
  CHECK(spy.bad_mmap_calls == 0U);
  CHECK(spy.fixed_va_addrs.size() >= 2U);
  CHECK(spy.fixed_va_addrs[0] == data_va);

  struct drm_panthor_bo_mmap_offset cmo{};
  cmo.handle = cs_bo.handle;
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_BO_MMAP_OFFSET, &cmo) == 0);
  auto *cs_cpu = static_cast<uint64_t *>(
      adapter.mmapDrm(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, cmo.offset));
  CHECK(cs_cpu != MAP_FAILED && cs_cpu != nullptr);
  cs_cpu[0] = encMove48(40, data_va);
  cs_cpu[1] = encMove48(42, 0x0000BEEFCAFE1234ULL);
  cs_cpu[2] = encSyncSet64(40, 42);
  cs_cpu[3] = encWait(0x00ffU);

  struct drm_panthor_queue_create qc{};
  qc.priority = 1;
  qc.ringbuf_size = 64 * 1024;
  struct drm_panthor_group_create gc{};
  gc.vm_id = vc.id;
  gc.compute_core_mask = 0x7fULL;
  gc.fragment_core_mask = 0x7fULL;
  gc.tiler_core_mask = 0x1ULL;
  gc.max_compute_cores = 7;
  gc.max_fragment_cores = 7;
  gc.max_tiler_cores = 1;
  gc.priority = PANTHOR_GROUP_PRIORITY_MEDIUM;
  gc.queues.stride = sizeof(qc);
  gc.queues.count = 1;
  gc.queues.array = reinterpret_cast<uintptr_t>(&qc);
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_GROUP_CREATE, &gc) == 0);

  struct drm_syncobj_create soc{};
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_SYNCOBJ_CREATE, &soc) == 0);
  struct drm_panthor_sync_op sig{};
  sig.flags = DRM_PANTHOR_SYNC_OP_SIGNAL;
  sig.handle = soc.handle;
  struct drm_panthor_queue_submit qsub{};
  qsub.queue_index = 0;
  qsub.stream_size = 32;
  qsub.stream_addr = cs_va;
  qsub.syncs.stride = sizeof(sig);
  qsub.syncs.count = 1;
  qsub.syncs.array = reinterpret_cast<uintptr_t>(&sig);
  struct drm_panthor_group_submit gsub{};
  gsub.group_handle = gc.group_handle;
  gsub.queue_submits.stride = sizeof(qsub);
  gsub.queue_submits.count = 1;
  gsub.queue_submits.array = reinterpret_cast<uintptr_t>(&qsub);
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_GROUP_SUBMIT, &gsub) == 0);

  struct drm_syncobj_wait sw{};
  sw.handles = reinterpret_cast<uintptr_t>(&soc.handle);
  sw.count_handles = 1;
  sw.timeout_nsec = monotonicNowNs() + 500000000LL;
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_SYNCOBJ_WAIT, &sw) == 0);
  CHECK(prebind_cpu[0] == 0x0000BEEFCAFE1234ULL);
  CHECK(spy.bad_mmap_calls == 0U);

  /* Also verify the same pre-bind GPU-to-CPU write/readback through libpanthor_emu.so. */
  const PanthorBackendOps *pops = panthor_emu_default_ops();
  int pfd = pops->open_drm("/dev/dri/renderD128", O_RDWR, 0);
  CHECK(pfd >= 0);
  struct drm_panthor_vm_create pvc{};
  CHECK(pops->ioctl_drm(pfd, DRM_IOCTL_PANTHOR_VM_CREATE, &pvc) == 0);
  struct drm_panthor_bo_create pdata{};
  pdata.size = 4096;
  CHECK(pops->ioctl_drm(pfd, DRM_IOCTL_PANTHOR_BO_CREATE, &pdata) == 0);
  struct drm_panthor_bo_mmap_offset pdmo{};
  pdmo.handle = pdata.handle;
  CHECK(pops->ioctl_drm(pfd, DRM_IOCTL_PANTHOR_BO_MMAP_OFFSET, &pdmo) == 0);
  auto *pcpu = static_cast<uint64_t *>(
      pops->mmap_drm(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, pfd, pdmo.offset));
  CHECK(pcpu != MAP_FAILED && pcpu != nullptr);
  pcpu[0] = 0x1111111111111111ULL;
  struct drm_panthor_bo_create pcs{};
  pcs.size = 4096;
  CHECK(pops->ioctl_drm(pfd, DRM_IOCTL_PANTHOR_BO_CREATE, &pcs) == 0);
  struct drm_panthor_vm_bind_op pbinds[2]{};
  pbinds[0].flags = DRM_PANTHOR_VM_BIND_OP_TYPE_MAP | DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC;
  pbinds[0].bo_handle = pdata.handle;
  pbinds[0].va = 0x10000000ULL;
  pbinds[0].size = 4096;
  pbinds[1].flags = DRM_PANTHOR_VM_BIND_OP_TYPE_MAP | DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC;
  pbinds[1].bo_handle = pcs.handle;
  pbinds[1].va = 0x10010000ULL;
  pbinds[1].size = 4096;
  struct drm_panthor_vm_bind pvb{};
  pvb.vm_id = pvc.id;
  pvb.ops.stride = sizeof(struct drm_panthor_vm_bind_op);
  pvb.ops.count = 2;
  pvb.ops.array = reinterpret_cast<uintptr_t>(pbinds);
  CHECK(pops->ioctl_drm(pfd, DRM_IOCTL_PANTHOR_VM_BIND, &pvb) == 0);
  struct drm_panthor_bo_mmap_offset pcmo{};
  pcmo.handle = pcs.handle;
  CHECK(pops->ioctl_drm(pfd, DRM_IOCTL_PANTHOR_BO_MMAP_OFFSET, &pcmo) == 0);
  auto *pcs_cpu = static_cast<uint64_t *>(
      pops->mmap_drm(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, pfd, pcmo.offset));
  pcs_cpu[0] = encMove48(40, 0x10000000ULL);
  pcs_cpu[1] = encMove48(42, 0x0000BEEFCAFE1234ULL);
  pcs_cpu[2] = encSyncSet64(40, 42);
  pcs_cpu[3] = encWait(0x00ffU);
  struct drm_panthor_group_create pgc = gc;
  pgc.vm_id = pvc.id;
  CHECK(pops->ioctl_drm(pfd, DRM_IOCTL_PANTHOR_GROUP_CREATE, &pgc) == 0);
  struct drm_syncobj_create psoc{};
  CHECK(pops->ioctl_drm(pfd, DRM_IOCTL_SYNCOBJ_CREATE, &psoc) == 0);
  sig.handle = psoc.handle;
  qsub.stream_addr = 0x10010000ULL;
  gsub.group_handle = pgc.group_handle;
  CHECK(pops->ioctl_drm(pfd, DRM_IOCTL_PANTHOR_GROUP_SUBMIT, &gsub) == 0);
  sw.handles = reinterpret_cast<uintptr_t>(&psoc.handle);
  sw.timeout_nsec = monotonicNowNs() + 500000000LL;
  CHECK(pops->ioctl_drm(pfd, DRM_IOCTL_SYNCOBJ_WAIT, &sw) == 0);
  CHECK(pcpu[0] == 0x0000BEEFCAFE1234ULL);
  pops->close_drm(pfd);

  adapter.closeDrm(fd);
  std::printf("[PASS] M5.5.1 (zero MAP_FIXED, FIXED_VA_ZONE, collision-free EXEC_FIXED_VA, bidirectional sync)\n");
}

/* M5.5.2: Verify strict async GPU retirement (>100ms background thread) and absolute
 * CLOCK_MONOTONIC timeouts (immediate poll, short timeout -> ETIME, full wait -> 0, INT64_MAX -> 0). */
void testM552AsyncSyncobjWait(const MaliKbaseBackendOps *kbase_base) {
  StrictHuskySpy spy{};
  spy.base = kbase_base;
  spy.async_mode = true;
  spy.async_delay_ms = 120;
  g_spy = &spy;

  MaliKbaseBackendOps ops = *kbase_base;
  ops.backend_name = "strict_husky_async_spy";
  ops.open_mali = spyOpen;
  ops.close_mali = spyClose;
  ops.ioctl_mali = spyIoctl;
  ops.mmap_mali = spyMmap;
  ops.munmap_mali = spyMunmap;

  const auto *cfg = panthor2kbase::gen::lookupBuiltinProfile("husky_r54p1_v1_38");
  panthor2kbase::PanthorToKbaseAdapter adapter(*cfg, &ops);
  int fd = adapter.openDrm("/dev/dri/renderD128", O_RDWR, 0);
  CHECK(fd >= 0);

  struct drm_panthor_vm_create vc{};
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_VM_CREATE, &vc) == 0);

  struct drm_panthor_bo_create cs_bo{};
  cs_bo.size = 4096;
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_BO_CREATE, &cs_bo) == 0);
  struct drm_panthor_vm_bind_op bop{};
  bop.flags = DRM_PANTHOR_VM_BIND_OP_TYPE_MAP | DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC;
  bop.bo_handle = cs_bo.handle;
  bop.va = 0x800200300000ULL;
  bop.size = 4096;
  struct drm_panthor_vm_bind vb{};
  vb.vm_id = vc.id;
  vb.ops.stride = sizeof(bop);
  vb.ops.count = 1;
  vb.ops.array = reinterpret_cast<uintptr_t>(&bop);
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_VM_BIND, &vb) == 0);

  struct drm_panthor_bo_mmap_offset cmo{};
  cmo.handle = cs_bo.handle;
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_BO_MMAP_OFFSET, &cmo) == 0);
  auto *cs_cpu = static_cast<uint64_t *>(
      adapter.mmapDrm(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, cmo.offset));
  cs_cpu[0] = encWait(0x00ffU);

  struct drm_panthor_queue_create qc{};
  qc.priority = 1;
  qc.ringbuf_size = 64 * 1024;
  struct drm_panthor_group_create gc{};
  gc.vm_id = vc.id;
  gc.compute_core_mask = 0x7fULL;
  gc.fragment_core_mask = 0x7fULL;
  gc.tiler_core_mask = 0x1ULL;
  gc.queues.stride = sizeof(qc);
  gc.queues.count = 1;
  gc.queues.array = reinterpret_cast<uintptr_t>(&qc);
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_GROUP_CREATE, &gc) == 0);

  struct drm_syncobj_create soc{};
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_SYNCOBJ_CREATE, &soc) == 0);
  struct drm_panthor_sync_op sig{};
  sig.flags = DRM_PANTHOR_SYNC_OP_SIGNAL;
  sig.handle = soc.handle;
  struct drm_panthor_queue_submit qsub{};
  qsub.queue_index = 0;
  qsub.stream_size = 8;
  qsub.stream_addr = 0x800200300000ULL;
  qsub.syncs.stride = sizeof(sig);
  qsub.syncs.count = 1;
  qsub.syncs.array = reinterpret_cast<uintptr_t>(&sig);
  struct drm_panthor_group_submit gsub{};
  gsub.group_handle = gc.group_handle;
  gsub.queue_submits.stride = sizeof(qsub);
  gsub.queue_submits.count = 1;
  gsub.queue_submits.array = reinterpret_cast<uintptr_t>(&qsub);

  const int64_t t0 = monotonicNowNs();
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_GROUP_SUBMIT, &gsub) == 0);

  /* Immediate poll (timeout <= now) must return -1 / ETIME because GPU has NOT retired yet! */
  struct drm_syncobj_wait sw{};
  sw.handles = reinterpret_cast<uintptr_t>(&soc.handle);
  sw.count_handles = 1;
  sw.timeout_nsec = monotonicNowNs();
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_SYNCOBJ_WAIT, &sw) == -1);
  CHECK(errno == ETIME);

  /* Short absolute timeout (+20ms) must also return -1 / ETIME (job takes 120ms). */
  sw.timeout_nsec = monotonicNowNs() + 20000000LL;
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_SYNCOBJ_WAIT, &sw) == -1);
  CHECK(errno == ETIME);

  /* Sufficient absolute timeout (+500ms) must block until ~120ms and succeed (no false 50ms ETIME!). */
  sw.timeout_nsec = monotonicNowNs() + 500000000LL;
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_SYNCOBJ_WAIT, &sw) == 0);
  const int64_t elapsed_ms = (monotonicNowNs() - t0) / 1000000LL;
  CHECK(elapsed_ms >= 100);

  /* Second async job with INT64_MAX (infinite timeout) must wait cleanly and succeed. */
  struct drm_syncobj_create soc2{};
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_SYNCOBJ_CREATE, &soc2) == 0);
  sig.handle = soc2.handle;
  const int64_t t1 = monotonicNowNs();
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_GROUP_SUBMIT, &gsub) == 0);
  sw.handles = reinterpret_cast<uintptr_t>(&soc2.handle);
  sw.timeout_nsec = INT64_MAX;
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_SYNCOBJ_WAIT, &sw) == 0);
  CHECK((monotonicNowNs() - t1) / 1000000LL >= 100);

  spy.joinAsyncThreads();
  adapter.closeDrm(fd);
  std::printf("[PASS] M5.5.2 (async >100ms retirement + absolute CLOCK_MONOTONIC timeouts, elapsed=%lldms)\n",
              static_cast<long long>(elapsed_ms));
}

/* M5.5.3: Per-VM event_bo isolation, strict BO_SYNC (1/2, never 3, error propagation),
 * and CS_QUEUE_GROUP_CREATE hweight64 clamping & priority inversion. */
void testM553MultiVmEventBoSyncAndGroupCreate(const MaliKbaseBackendOps *kbase_base) {
  StrictHuskySpy spy{};
  spy.base = kbase_base;
  g_spy = &spy;

  MaliKbaseBackendOps ops = *kbase_base;
  ops.backend_name = "strict_husky_spy";
  ops.open_mali = spyOpen;
  ops.close_mali = spyClose;
  ops.ioctl_mali = spyIoctl;
  ops.mmap_mali = spyMmap;
  ops.munmap_mali = spyMunmap;

  const auto *cfg = panthor2kbase::gen::lookupBuiltinProfile("husky_r54p1_v1_38");
  panthor2kbase::PanthorToKbaseAdapter adapter(*cfg, &ops);
  int fd = adapter.openDrm("/dev/dri/renderD128", O_RDWR, 0);
  CHECK(fd >= 0);

  struct drm_panthor_vm_create vm1{}, vm2{};
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_VM_CREATE, &vm1) == 0);
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_VM_CREATE, &vm2) == 0);
  CHECK(adapter.distinctVmMaliFdCount() >= 2U);
  /* Verify EACH VM allocated its own event_bo on its own distinct /dev/mali0 FD! */
  CHECK(spy.event_bos_by_fd.size() >= 2U);

  /* Test BO_SYNC: FLUSH -> {1}, FLUSH_AND_INVALIDATE -> {1, 2}, NEVER 3, plus error propagation. */
  struct drm_panthor_bo_create bo{};
  bo.size = 4096;
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_BO_CREATE, &bo) == 0);
  struct drm_panthor_vm_bind_op bop{};
  bop.flags = DRM_PANTHOR_VM_BIND_OP_TYPE_MAP | DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC;
  bop.bo_handle = bo.handle;
  bop.va = 0x800200400000ULL;
  bop.size = 4096;
  struct drm_panthor_vm_bind vb{};
  vb.vm_id = vm1.id;
  vb.ops.stride = sizeof(bop);
  vb.ops.count = 1;
  vb.ops.array = reinterpret_cast<uintptr_t>(&bop);
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_VM_BIND, &vb) == 0);

  struct drm_panthor_bo_sync_op sop{};
  sop.handle = bo.handle;
  sop.offset = 0;
  sop.size = 4096;
  sop.type = DRM_PANTHOR_BO_SYNC_CPU_CACHE_FLUSH;
  struct drm_panthor_bo_sync bs{};
  bs.ops.stride = sizeof(sop);
  bs.ops.count = 1;
  bs.ops.array = reinterpret_cast<uintptr_t>(&sop);
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_BO_SYNC, &bs) == 0);
  CHECK(spy.mem_sync_types.size() == 1U && spy.mem_sync_types[0] == 1U);

  spy.mem_sync_types.clear();
  sop.type = DRM_PANTHOR_BO_SYNC_CPU_CACHE_FLUSH_AND_INVALIDATE;
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_BO_SYNC, &bs) == 0);
  CHECK(spy.mem_sync_types.size() == 2U && spy.mem_sync_types[0] == 1U &&
        spy.mem_sync_types[1] == 2U);

  spy.fail_next_mem_sync = true;
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_BO_SYNC, &bs) == -1);
  CHECK(errno == EINVAL);

  /* Test CS_QUEUE_GROUP_CREATE: 4-core SoC mask (0xF) with max=7 must clamp to 4,
   * and Panthor LOW(0)->Kbase LOW(2), Panthor HIGH(2)->Kbase HIGH(0). */
  struct drm_panthor_queue_create qc{};
  qc.priority = 1;
  qc.ringbuf_size = 64 * 1024;
  struct drm_panthor_group_create gc{};
  gc.vm_id = vm2.id;
  gc.tiler_core_mask = 0x1ULL;
  gc.fragment_core_mask = 0x0FULL; /* 4 cores (< 7!) */
  gc.compute_core_mask = 0x0FULL;
  gc.max_tiler_cores = 1;
  gc.max_fragment_cores = 7; /* must clamp to hweight64(0xF) = 4 */
  gc.max_compute_cores = 7;
  gc.priority = PANTHOR_GROUP_PRIORITY_LOW; /* 0 -> Kbase 2 */
  gc.queues.stride = sizeof(qc);
  gc.queues.count = 1;
  gc.queues.array = reinterpret_cast<uintptr_t>(&qc);
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_GROUP_CREATE, &gc) == 0);
  CHECK(spy.last_group_frag_max == 4U);
  CHECK(spy.last_group_comp_max == 4U);
  CHECK(spy.last_group_tiler_max == 1U);
  CHECK(spy.last_group_prio == 2U); /* BASE_QUEUE_GROUP_PRIORITY_LOW */

  struct drm_panthor_group_create gc_hi = gc;
  gc_hi.priority = PANTHOR_GROUP_PRIORITY_HIGH; /* 2 -> Kbase 0 */
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_GROUP_CREATE, &gc_hi) == 0);
  CHECK(spy.last_group_prio == 0U); /* BASE_QUEUE_GROUP_PRIORITY_HIGH */

  adapter.closeDrm(fd);
  std::printf("[PASS] M5.5.3 (per-VM event_bo isolation, strict BO_SYNC 1/2, hweight64 clamp + priority inversion)\n");
}

/* M5.5.4: Real MEM_IMPORT(UMM), live CS_GET_GLB_IFACE & GET_CPU_GPU_TIMEINFO, and pollDrm. */
void testM554PrimeGlbTimeinfoAndPoll(const MaliKbaseBackendOps *kbase_base) {
  StrictHuskySpy spy{};
  spy.base = kbase_base;
  spy.emulate_mem_import = true;
  spy.emulate_glb_and_timeinfo = true;
  g_spy = &spy;

  MaliKbaseBackendOps ops = *kbase_base;
  ops.backend_name = "strict_husky_spy";
  ops.open_mali = spyOpen;
  ops.close_mali = spyClose;
  ops.ioctl_mali = spyIoctl;
  ops.mmap_mali = spyMmap;
  ops.munmap_mali = spyMunmap;

  const auto *cfg = panthor2kbase::gen::lookupBuiltinProfile("husky_r54p1_v1_38");
  panthor2kbase::PanthorToKbaseAdapter adapter(*cfg, &ops);
  int fd = adapter.openDrm("/dev/dri/renderD128", O_RDWR, 0);
  CHECK(fd >= 0);

  /* Live CS_GET_GLB_IFACE probe */
  struct drm_panthor_csif_info csif{};
  struct drm_panthor_dev_query dq{};
  dq.type = DRM_PANTHOR_DEV_QUERY_CSIF_INFO;
  dq.size = sizeof(csif);
  dq.pointer = reinterpret_cast<uintptr_t>(&csif);
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_DEV_QUERY, &dq) == 0);
  CHECK(spy.glb_iface_calls == 1U);
  CHECK(csif.csg_slot_count == 12U && csif.cs_slot_count == 4U);

  /* Live GET_CPU_GPU_TIMEINFO probe */
  struct drm_panthor_timestamp_info tsinfo{};
  dq.type = DRM_PANTHOR_DEV_QUERY_TIMESTAMP_INFO;
  dq.size = sizeof(tsinfo);
  dq.pointer = reinterpret_cast<uintptr_t>(&tsinfo);
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_DEV_QUERY, &dq) == 0);
  CHECK(spy.timeinfo_calls == 1U);
  CHECK(tsinfo.current_timestamp == 0x123456789ULL);

  /* Real MEM_IMPORT(UMM) on PRIME_FD_TO_HANDLE */
  int mfd = ::memfd_create("fake_dmabuf", MFD_CLOEXEC);
  CHECK(mfd >= 0 && ::ftruncate(mfd, 4096) == 0);
  struct drm_prime_handle ph{};
  ph.fd = mfd;
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &ph) == 0);
  CHECK(ph.handle != 0U);
  CHECK(spy.mem_import_umm_calls == 1U);
  CHECK(adapter.memImportCalls() == 1U);
  ::close(mfd);

  /* pollDrm on adapter virtual FD */
  struct pollfd pfd{fd, POLLOUT | POLLIN, 0};
  int prc = adapter.pollDrm(&pfd, 1, 0);
  CHECK(prc == 1 && (pfd.revents & POLLOUT) != 0);

  adapter.closeDrm(fd);
  std::printf("[PASS] M5.5.4 (MEM_IMPORT UMM, live CS_GET_GLB_IFACE & TIMEINFO, pollDrm)\n");
}

/* M5.5.5: Verify multi-stage SPD_0..SPD_3 extraction in valhall_populate_dispatch_record. */
void testM555MultiStageSpdExtraction() {
  /* Build an in-memory map containing two distinct v11 SPDs + shader binaries. */
  struct MemMap {
    uint8_t spd0[32]{};
    uint8_t spd1[32]{};
    uint64_t shader0[2]{0x0102030405060708ULL, 0x4000000000000001ULL}; /* flow=8 end */
    uint64_t shader1[2]{0x1112131415161718ULL, 0x4000000000000002ULL}; /* flow=8 end */
  } mem{};

  const uint64_t spd0_va = 0x100000ULL;
  const uint64_t spd1_va = 0x100100ULL;
  const uint64_t sh0_va = 0x200000ULL;
  const uint64_t sh1_va = 0x200100ULL;
  mem.spd0[0] = 8U; /* v11 SPD Type == 8 */
  std::memcpy(mem.spd0 + 8, &sh0_va, sizeof(sh0_va));
  mem.spd1[0] = 8U;
  std::memcpy(mem.spd1 + 8, &sh1_va, sizeof(sh1_va));

  auto readCb = [](uint64_t va, void *dst, size_t len, void *ud) -> bool {
    const auto *m = static_cast<const MemMap *>(ud);
    if (va == 0x100000ULL && len <= sizeof(m->spd0)) {
      std::memcpy(dst, m->spd0, len);
      return true;
    }
    if (va == 0x100100ULL && len <= sizeof(m->spd1)) {
      std::memcpy(dst, m->spd1, len);
      return true;
    }
    if (va >= 0x200000ULL && va + len <= 0x200000ULL + sizeof(m->shader0)) {
      std::memcpy(dst, reinterpret_cast<const uint8_t *>(m->shader0) + (va - 0x200000ULL), len);
      return true;
    }
    if (va >= 0x200100ULL && va + len <= 0x200100ULL + sizeof(m->shader1)) {
      std::memcpy(dst, reinterpret_cast<const uint8_t *>(m->shader1) + (va - 0x200100ULL), len);
      return true;
    }
    return false;
  };

  struct csffw_emu_state st{};
  st.cshwif_regs[16] = static_cast<uint32_t>(spd0_va & 0xffffffffULL);
  st.cshwif_regs[17] = static_cast<uint32_t>(spd0_va >> 32);
  st.cshwif_regs[18] = static_cast<uint32_t>(spd1_va & 0xffffffffULL);
  st.cshwif_regs[19] = static_cast<uint32_t>(spd1_va >> 32);
  struct MaliCsfGpuRunInfo info{};
  info.opcode = 0x06U; /* RUN_IDVS */

  OutputShaderDispatchRecord rec{};
  valhall_populate_dispatch_record(&st, &info, readCb, &mem, 1U, 1U, 0U, &rec);
  CHECK(rec.stage_count == 2U);
  CHECK(rec.stages[0].reg_index == 16U && rec.stages[0].shader_va == sh0_va);
  CHECK(rec.stages[1].reg_index == 18U && rec.stages[1].shader_va == sh1_va);
  CHECK(std::strcmp(rec.stages[0].shader_isa_sha256, rec.stages[1].shader_isa_sha256) != 0);
  std::printf("[PASS] M5.5.5 (multi-stage RUN_IDVS SPD_0 + SPD_1 extraction)\n");
}

void printKbaseHeaderSizes() {
  std::printf("VERSION_CHECK %zu\n", sizeof(struct kbase_ioctl_version_check));
  std::printf("SET_FLAGS %zu\n", sizeof(struct kbase_ioctl_set_flags));
  std::printf("GET_GPUPROPS %zu\n", sizeof(struct kbase_ioctl_get_gpuprops));
  std::printf("MEM_ALLOC %zu\n", sizeof(union kbase_ioctl_mem_alloc));
  std::printf("MEM_QUERY %zu\n", sizeof(union kbase_ioctl_mem_query));
  std::printf("MEM_FREE %zu\n", sizeof(struct kbase_ioctl_mem_free));
  std::printf("MEM_ALIAS %zu\n", sizeof(union kbase_ioctl_mem_alias));
  std::printf("MEM_IMPORT %zu\n", sizeof(union kbase_ioctl_mem_import));
  std::printf("MEM_SYNC %zu\n", sizeof(struct kbase_ioctl_mem_sync));
  std::printf("MEM_COMMIT %zu\n", sizeof(struct kbase_ioctl_mem_commit));
  std::printf("CS_QUEUE_REGISTER %zu\n", sizeof(struct kbase_ioctl_cs_queue_register));
  std::printf("CS_QUEUE_KICK %zu\n", sizeof(struct kbase_ioctl_cs_queue_kick));
  std::printf("CS_QUEUE_BIND %zu\n", sizeof(union kbase_ioctl_cs_queue_bind));
  std::printf("CS_QUEUE_TERMINATE %zu\n", sizeof(struct kbase_ioctl_cs_queue_terminate));
  std::printf("CS_QUEUE_GROUP_CREATE_1_6 %zu\n", sizeof(union kbase_ioctl_cs_queue_group_create_1_6));
  std::printf("CS_QUEUE_GROUP_CREATE_1_18 %zu\n", sizeof(union kbase_ioctl_cs_queue_group_create_1_18));
  std::printf("CS_QUEUE_GROUP_CREATE_64 %zu\n", sizeof(union kbase_ioctl_cs_queue_group_create_64));
  std::printf("CS_QUEUE_GROUP_CREATE_112 %zu\n", sizeof(union kbase_ioctl_cs_queue_group_create_112));
  std::printf("CS_QUEUE_GROUP_TERMINATE %zu\n", sizeof(struct kbase_ioctl_cs_queue_group_term));
  std::printf("CS_TILER_HEAP_INIT %zu\n", sizeof(union kbase_ioctl_cs_tiler_heap_init));
  std::printf("CS_TILER_HEAP_INIT_1_13 %zu\n", sizeof(union kbase_ioctl_cs_tiler_heap_init_1_13));
  std::printf("CS_TILER_HEAP_TERM %zu\n", sizeof(struct kbase_ioctl_cs_tiler_heap_term));
  std::printf("KCPU_QUEUE_CREATE %zu\n", sizeof(struct kbase_ioctl_kcpu_queue_new));
  std::printf("KCPU_QUEUE_DELETE %zu\n", sizeof(struct kbase_ioctl_kcpu_queue_delete));
  std::printf("KCPU_QUEUE_ENQUEUE %zu\n", sizeof(struct kbase_ioctl_kcpu_queue_enqueue));
  std::printf("CS_GET_GLB_IFACE %zu\n", sizeof(union kbase_ioctl_cs_get_glb_iface));
  std::printf("GET_CPU_GPU_TIMEINFO %zu\n", sizeof(union kbase_ioctl_get_cpu_gpu_timeinfo));
  std::printf("MEM_ALLOC_EX %zu\n", sizeof(union kbase_ioctl_mem_alloc_ex));
  std::printf("READ_USER_PAGE %zu\n", sizeof(union kbase_ioctl_read_user_page));
}

}  // namespace

int main(int argc, char **argv) {
  if (argc >= 2 && std::strcmp(argv[1], "--print-kbase-sizes") == 0) {
    printKbaseHeaderSizes();
    return 0;
  }
  if (argc >= 2 && std::strcmp(argv[1], "--preload-syscalls") == 0) {
    int fd = ::openat(AT_FDCWD, "/dev/dri/renderD128", O_RDWR);
    CHECK(fd >= 20000);
    int fd2 = ::dup3(fd, 99, O_CLOEXEC);
    CHECK(fd2 >= 20000 && fd2 != fd);
    struct pollfd pfd{fd, POLLOUT | POLLIN, 0};
    int prc = ::poll(&pfd, 1, 0);
    CHECK(prc >= 0);
    CHECK(::close(fd2) == 0);
    CHECK(::close(fd) == 0);
    std::printf("[PASS] M5.5.4 LD_PRELOAD openat/dup3/poll interposition\n");
    return 0;
  }

  CHECK(argc >= 2);
  void *dl = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
  CHECK(dl != nullptr);
  using GetOpsFn = const MaliKbaseBackendOps *(*)();
  auto get_ops = reinterpret_cast<GetOpsFn>(dlsym(dl, "mali_kbase_backend_default_ops"));
  CHECK(get_ops != nullptr);
  const MaliKbaseBackendOps *kbase_base = get_ops();
  CHECK(kbase_base != nullptr);

  testM551VaAndBidirectionalSync(kbase_base);
  testM552AsyncSyncobjWait(kbase_base);
  testM553MultiVmEventBoSyncAndGroupCreate(kbase_base);
  testM554PrimeGlbTimeinfoAndPoll(kbase_base);
  testM555MultiStageSpdExtraction();

  dlclose(dl);
  return 0;
}
