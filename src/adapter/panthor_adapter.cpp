#include "panthor2kbase/panthor_adapter.h"

#include <drm.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <unordered_set>

#include "adapter_context.h"
#include "bo_manager.h"
#include "csg_manager.h"
#include "panthor2kbase_spec_gen.hpp"
#include "syncobj_scheduler.h"
#include "vm_manager.h"

namespace panthor2kbase {

namespace {

int posixReturn(int rc) {
  if (rc < 0) {
    errno = (rc == -1 && errno != 0) ? errno : -rc;
    return -1;
  }
  return rc;
}

}  // namespace

struct PanthorToKbaseAdapter::Impl : public gen::TranslatorRuntime {
  AdapterContext ctx;
  VmManager vm_mgr;
  BoManager bo_mgr;
  SyncobjScheduler sync_sched;
  CsgManager csg_mgr;

  Impl() : ctx(), vm_mgr(ctx), bo_mgr(ctx), sync_sched(ctx, bo_mgr), csg_mgr(ctx, vm_mgr, bo_mgr) {
    ctx.user_mmio_page =
        ::mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ctx.user_mmio_page != MAP_FAILED && ctx.user_mmio_page != nullptr) {
      std::memset(ctx.user_mmio_page, 0, 4096);
      *static_cast<uint32_t *>(ctx.user_mmio_page) = 1U;
      ctx.va_mapper.trackManagedCpuRange(ctx.user_mmio_page, 4096, 0U);
    } else {
      ctx.user_mmio_page = nullptr;
    }
  }

  ~Impl() override {
    bo_mgr.cleanupAllBosLocked();
    vm_mgr.cleanupAllVmsLocked();
    if (ctx.user_mmio_page) ::munmap(ctx.user_mmio_page, 4096);
  }

  int emitKbaseChain(std::initializer_list<gen::KbaseOpId> chain, void *req,
                     gen::KbaseCallResult *out) override {
    for (gen::KbaseOpId op : chain) {
      if (op == gen::KbaseOpId::kMEM_SYNC) {
        return bo_mgr.syncBos(req);
      }
      if (op == gen::KbaseOpId::kMEM_ALLOC_EX || op == gen::KbaseOpId::kMEM_ALLOC) {
        auto *bc = static_cast<struct drm_panthor_bo_create *>(req);
        const int target_fd = ctx.vmMaliFd(bc->exclusive_vm_id);
        uint64_t aligned = (bc->size + 4095ULL) & ~4095ULL;
        if (aligned == 0) aligned = 4096ULL;
        const uint64_t pages = aligned >> 12;
        const uint64_t kflags = BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_CPU_WR |
                                BASE_MEM_PROT_GPU_RD | BASE_MEM_PROT_GPU_WR | BASE_MEM_SAME_VA |
                                BASE_MEM_COHERENT_LOCAL;
        if (op == gen::KbaseOpId::kMEM_ALLOC_EX) {
          union kbase_ioctl_mem_alloc_ex ma{};
          ma.in.va_pages = pages;
          ma.in.commit_pages = pages;
          ma.in.flags = kflags;
          if (ctx.kbaseIoctlOnFd(target_fd, KBASE_IOCTL_MEM_ALLOC_EX, &ma) == 0) {
            out->handle_or_va = ma.out.gpu_va;
            out->out_flags = ma.out.flags;
            return 0;
          }
        } else {
          union kbase_ioctl_mem_alloc ma{};
          ma.in.va_pages = pages;
          ma.in.commit_pages = pages;
          ma.in.flags = kflags;
          if (ctx.kbaseIoctlOnFd(target_fd, KBASE_IOCTL_MEM_ALLOC, &ma) == 0) {
            out->handle_or_va = ma.out.gpu_va;
            out->out_flags = ma.out.flags;
            return 0;
          }
        }
        continue;
      }
      if (csg_mgr.emitGroupOrHeapOp(op, req, out) == 0) {
        return 0;
      }
    }
    return -EIO;
  }

  int dispatch_dev_query(void *req) override { return vm_mgr.dispatchDevQuery(req); }
  int vm_create_logical(void *req) override { return vm_mgr.createVm(req); }
  int vm_destroy_logical(void *req) override { return vm_mgr.destroyVm(req); }
  int vm_get_state(void *req) override { return vm_mgr.getVmState(req); }

  int bo_register_deferred(void *req) override { return bo_mgr.registerDeferredBo(req); }
  int bo_ensure_committed(void *req) override { return bo_mgr.ensureBoCommittedIoctl(req); }
  int bo_assign_mmap_cookie(void *req) override { return bo_mgr.assignMmapCookie(req); }
  int vm_bind_fixed_va(void *req) override { return bo_mgr.vmBind(req); }
  int vm_bind_same_va_or_alias(void *req) override { return bo_mgr.vmBind(req); }

  int tiler_heap_register(void *req, const gen::KbaseCallResult &init) override {
    return csg_mgr.registerTilerHeap(req, init);
  }
  int tiler_heap_unregister(void *req) override { return csg_mgr.unregisterTilerHeap(req); }

  int group_bind_subqueues_shared_csg(void *req, const gen::KbaseCallResult &csg) override {
    return csg_mgr.bindSubqueues(req, csg, true);
  }
  int group_bind_subqueues_split_csg(void *req, const gen::KbaseCallResult &csg) override {
    return csg_mgr.bindSubqueues(req, csg, false);
  }
  int group_teardown_queues_and_csgs(void *req) override { return csg_mgr.teardownGroup(req); }
  int group_get_state(void *req) override { return csg_mgr.getGroupState(req); }

  int submit_prescan_waits(void *req) override { return sync_sched.prescanWaits(req); }
  int submit_normalize_streams(void *req, const gen::CsNormPolicy &policy) override {
    return csg_mgr.normalizeStreams(req, policy);
  }
  int submit_stage_ring_and_kick(void *req) override { return csg_mgr.stageRingAndKick(req); }
  int submit_propagate_signals(void *req) override { return sync_sched.propagateSignals(req); }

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
    ctx.user_mmio_offset = mo->offset;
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
  impl_->ctx.cfg = cfg;
  impl_->ctx.kbase = kbase_ops;
  impl_->ctx.trace_rec = trace_rec;
}

PanthorToKbaseAdapter::~PanthorToKbaseAdapter() {
  if (impl_->ctx.mali_fd >= 0 && impl_->ctx.kbase && impl_->ctx.kbase->close_mali) {
    impl_->vm_mgr.cleanupAllVmsLocked();
    impl_->ctx.kbase->close_mali(impl_->ctx.mali_fd);
    impl_->ctx.mali_fd = -1;
  }
  delete impl_;
}

int PanthorToKbaseAdapter::openDrm(const char *path, int flags, unsigned int mode) {
  (void)path;
  (void)flags;
  (void)mode;
  std::lock_guard<std::mutex> lk(impl_->ctx.mu);
  if (impl_->vm_mgr.initPrimaryContextLocked() != 0) return -1;
  int fd = impl_->ctx.next_vfd++;
  impl_->ctx.virtual_fds.insert(fd);
  return fd;
}

int PanthorToKbaseAdapter::dupDrm(int fd) {
  std::lock_guard<std::mutex> lk(impl_->ctx.mu);
  if (!impl_->ctx.virtual_fds.count(fd)) {
    errno = EBADF;
    return -1;
  }
  int new_fd = impl_->ctx.next_vfd++;
  impl_->ctx.virtual_fds.insert(new_fd);
  return new_fd;
}

int PanthorToKbaseAdapter::closeDrm(int fd) {
  std::lock_guard<std::mutex> lk(impl_->ctx.mu);
  if (!impl_->ctx.virtual_fds.erase(fd)) {
    errno = EBADF;
    return -1;
  }
  return 0;
}

bool PanthorToKbaseAdapter::isVirtualFd(int fd) const {
  std::lock_guard<std::mutex> lk(impl_->ctx.mu);
  return impl_->ctx.virtual_fds.count(fd) > 0;
}

int PanthorToKbaseAdapter::fstatDrm(int fd, void *statbuf) const {
  std::lock_guard<std::mutex> lk(impl_->ctx.mu);
  if (!impl_->ctx.virtual_fds.count(fd) || !statbuf) {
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

int PanthorToKbaseAdapter::pollDrm(struct pollfd *fds, unsigned long nfds, int timeout) {
  (void)timeout;
  std::lock_guard<std::mutex> lk(impl_->ctx.mu);
  if (!fds || nfds == 0UL) return 0;
  int ready = 0;
  for (unsigned long i = 0; i < nfds; ++i) {
    fds[i].revents = 0;
    if (impl_->ctx.virtual_fds.count(fds[i].fd)) {
      if (fds[i].events & POLLOUT) {
        fds[i].revents |= POLLOUT;
      }
      if (fds[i].events & POLLIN) {
        for (const auto &kv : impl_->ctx.vms) {
          impl_->vm_mgr.drainKbaseNotificationsLocked(kv.first);
          if (kv.second.unusable) {
            fds[i].revents |= POLLIN;
            break;
          }
        }
      }
      if (fds[i].revents != 0) ++ready;
    }
  }
  return ready;
}

int PanthorToKbaseAdapter::ioctlDrm(int fd, unsigned long req, void *arg) {
  std::unique_lock<std::mutex> lk(impl_->ctx.mu);
  if (!impl_->ctx.virtual_fds.count(fd)) {
    errno = EBADF;
    return -1;
  }
  const unsigned int nr = _IOC_NR(req);
  if (nr == 0xbfU || nr == 0xc0U || nr == 0xc1U || nr == 0xc2U || nr == 0xc3U || nr == 0xc4U ||
      nr == 0xc5U || nr == 0xcaU || nr == 0xcbU || nr == 0xccU || nr == 0xcdU) {
    return impl_->sync_sched.handleSyncobjIoctl(nr, arg, lk);
  }
  if (nr == 0x2dU) return impl_->bo_mgr.primeHandleToFd(arg);
  if (nr == 0x2eU) return impl_->bo_mgr.primeFdToHandle(arg);
  if (nr == 0x09U) return impl_->bo_mgr.gemClose(arg);
  if (nr < DRM_COMMAND_BASE) return 0;
  return posixReturn(gen::translatePanthorIoctl(nr - DRM_COMMAND_BASE, arg, impl_->ctx.cfg, *impl_));
}

void *PanthorToKbaseAdapter::mmapDrm(void *addr, size_t len, int prot, int flags, int fd,
                                     int64_t off) {
  (void)addr;
  (void)prot;
  (void)flags;
  std::lock_guard<std::mutex> lk(impl_->ctx.mu);
  if (!impl_->ctx.virtual_fds.count(fd)) {
    errno = EBADF;
    return MAP_FAILED;
  }
  return impl_->bo_mgr.mmapBoOrMmio(len, off);
}

bool PanthorToKbaseAdapter::tryMunmapDrm(void *addr, size_t len, int *out_rc) {
  (void)len;
  std::lock_guard<std::mutex> lk(impl_->ctx.mu);
  return impl_->bo_mgr.tryMunmapManaged(addr, out_rc);
}

int PanthorToKbaseAdapter::munmapDrm(void *addr, size_t len) {
  int rc = 0;
  if (tryMunmapDrm(addr, len, &rc)) return rc;
  return ::munmap(addr, len);
}

uint64_t PanthorToKbaseAdapter::totalKbaseIoctls() const { return impl_->ctx.total_kbase_ioctls; }
uint64_t PanthorToKbaseAdapter::totalCsfSyncUpgrades() const {
  return impl_->ctx.total_sync_upgrades;
}
uint64_t PanthorToKbaseAdapter::totalTilerHeapRewrites() const {
  return impl_->ctx.total_heap_rewrites;
}
uint64_t PanthorToKbaseAdapter::identityArenaBase() const {
  return impl_->ctx.cfg.supportsFixedVa() ? kHuskyFixedVaBase : 0ULL;
}
uint64_t PanthorToKbaseAdapter::fixedVaZoneBase() const {
  return impl_->ctx.cfg.supportsFixedVa() ? kHuskyFixedVaBase : 0ULL;
}
uint64_t PanthorToKbaseAdapter::fixedVaAllocCount() const {
  return impl_->ctx.fixed_va_alloc_count;
}
uint64_t PanthorToKbaseAdapter::execFixedBiasCount() const {
  return impl_->ctx.exec_fixed_bias_count;
}
uint32_t PanthorToKbaseAdapter::distinctVmMaliFdCount() const {
  std::unordered_set<int> fds;
  if (impl_->ctx.mali_fd >= 0) fds.insert(impl_->ctx.mali_fd);
  for (const auto &kv : impl_->ctx.vms) {
    if (kv.second.vm_mali_fd >= 0) fds.insert(kv.second.vm_mali_fd);
  }
  return static_cast<uint32_t>(fds.size());
}
uint64_t PanthorToKbaseAdapter::lastUserIoInsertOffset() const {
  return impl_->ctx.last_user_io_insert_offset;
}
uint64_t PanthorToKbaseAdapter::memAliasCalls() const { return impl_->ctx.mem_alias_calls; }
uint64_t PanthorToKbaseAdapter::memCommitCalls() const { return impl_->ctx.mem_commit_calls; }
uint64_t PanthorToKbaseAdapter::memImportCalls() const { return impl_->ctx.mem_import_calls; }
uint64_t PanthorToKbaseAdapter::glbIfaceProbedCount() const {
  return impl_->ctx.glb_iface_probed_count;
}
uint64_t PanthorToKbaseAdapter::timeinfoProbedCount() const {
  return impl_->ctx.timeinfo_probed_count;
}
uint64_t PanthorToKbaseAdapter::probedCoherencyFeatures() const {
  return impl_->ctx.probed_coherency_features;
}
uint64_t PanthorToKbaseAdapter::transitiveChunksNormalized() const {
  return impl_->ctx.transitive_chunks_normalized;
}
uint32_t PanthorToKbaseAdapter::openVirtualFdCount() const {
  std::lock_guard<std::mutex> lk(impl_->ctx.mu);
  return static_cast<uint32_t>(impl_->ctx.virtual_fds.size());
}

}  // namespace panthor2kbase
