#include <dlfcn.h>
#include <drm.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <xf86drm.h>

#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <atomic>
#include <string>
#include <unordered_set>

#include "lifted_csffw.h"
#include "mali_kbase_backend_abi.h"
#include "panthor2kbase/output_trace.h"
#include "panthor2kbase/valhall_desc.h"
#include "panthor2kbase/panthor_adapter.h"
#include "panthor2kbase/panthor_backend_abi.h"
#include "panthor2kbase_spec_gen.hpp"

namespace {

constexpr const char *kVirtualRenderNode = "/dev/dri/renderD128";

enum class PreloadMode {
  kPanthorEmu,
  kKbaseAdapter,
};

struct SyntheticDrmDev {
  drmDevice dev;
  char *nodes[DRM_NODE_MAX];
  drmPlatformBusInfo businfo;
  drmPlatformDeviceInfo devinfo;
  char node_path[32];
  char fullname[64];
  char compat0[32];
  char *compat_list[2];
};

thread_local int g_reentry_depth = 0;

struct ReentryGuard {
  ReentryGuard() { ++g_reentry_depth; }
  ~ReentryGuard() { --g_reentry_depth; }
};

struct RealSyms {
  int (*open_fn)(const char *, int, ...) = nullptr;
  int (*open64_fn)(const char *, int, ...) = nullptr;
  int (*openat_fn)(int, const char *, int, ...) = nullptr;
  int (*openat64_fn)(int, const char *, int, ...) = nullptr;
  int (*close_fn)(int) = nullptr;
  int (*dup_fn)(int) = nullptr;
  int (*dup2_fn)(int, int) = nullptr;
  int (*dup3_fn)(int, int, int) = nullptr;
  int (*fcntl_fn)(int, int, ...) = nullptr;
  int (*fcntl64_fn)(int, int, ...) = nullptr;
  int (*fstat_fn)(int, struct stat *) = nullptr;
  int (*fstat64_fn)(int, struct stat64 *) = nullptr;
  int (*stat_fn)(const char *, struct stat *) = nullptr;
  int (*stat64_fn)(const char *, struct stat64 *) = nullptr;
  int (*ioctl_fn)(int, unsigned long, ...) = nullptr;
  void *(*mmap_fn)(void *, size_t, int, int, int, off_t) = nullptr;
  void *(*mmap64_fn)(void *, size_t, int, int, int, off64_t) = nullptr;
  int (*munmap_fn)(void *, size_t) = nullptr;
  int (*poll_fn)(struct pollfd *, nfds_t, int) = nullptr;
};

RealSyms &realSyms() {
  static RealSyms syms = []() {
    ReentryGuard guard;
    RealSyms r{};
    r.open_fn = reinterpret_cast<int (*)(const char *, int, ...)>(dlsym(RTLD_NEXT, "open"));
    r.open64_fn = reinterpret_cast<int (*)(const char *, int, ...)>(dlsym(RTLD_NEXT, "open64"));
    r.openat_fn = reinterpret_cast<int (*)(int, const char *, int, ...)>(dlsym(RTLD_NEXT, "openat"));
    r.openat64_fn = reinterpret_cast<int (*)(int, const char *, int, ...)>(dlsym(RTLD_NEXT, "openat64"));
    r.close_fn = reinterpret_cast<int (*)(int)>(dlsym(RTLD_NEXT, "close"));
    r.dup_fn = reinterpret_cast<int (*)(int)>(dlsym(RTLD_NEXT, "dup"));
    r.dup2_fn = reinterpret_cast<int (*)(int, int)>(dlsym(RTLD_NEXT, "dup2"));
    r.dup3_fn = reinterpret_cast<int (*)(int, int, int)>(dlsym(RTLD_NEXT, "dup3"));
    r.fcntl_fn = reinterpret_cast<int (*)(int, int, ...)>(dlsym(RTLD_NEXT, "fcntl"));
    r.fcntl64_fn = reinterpret_cast<int (*)(int, int, ...)>(dlsym(RTLD_NEXT, "fcntl64"));
    r.fstat_fn = reinterpret_cast<int (*)(int, struct stat *)>(dlsym(RTLD_NEXT, "fstat"));
    r.fstat64_fn = reinterpret_cast<int (*)(int, struct stat64 *)>(dlsym(RTLD_NEXT, "fstat64"));
    r.stat_fn = reinterpret_cast<int (*)(const char *, struct stat *)>(dlsym(RTLD_NEXT, "stat"));
    r.stat64_fn = reinterpret_cast<int (*)(const char *, struct stat64 *)>(dlsym(RTLD_NEXT, "stat64"));
    r.ioctl_fn = reinterpret_cast<int (*)(int, unsigned long, ...)>(dlsym(RTLD_NEXT, "ioctl"));
    r.mmap_fn = reinterpret_cast<void *(*)(void *, size_t, int, int, int, off_t)>(dlsym(RTLD_NEXT, "mmap"));
    r.mmap64_fn = reinterpret_cast<void *(*)(void *, size_t, int, int, int, off64_t)>(dlsym(RTLD_NEXT, "mmap64"));
    r.munmap_fn = reinterpret_cast<int (*)(void *, size_t)>(dlsym(RTLD_NEXT, "munmap"));
    r.poll_fn = reinterpret_cast<int (*)(struct pollfd *, nfds_t, int)>(dlsym(RTLD_NEXT, "poll"));
    return r;
  }();
  return syms;
}

struct KbasePreloadHookCtx {
  OutputTraceRecorder *rec = nullptr;
  std::atomic<uint64_t> seq{0};
};

bool kbaseReadMemCb(uint64_t gpu_va, void *dst, size_t len, void *ud) {
  auto *st = static_cast<const struct csffw_emu_state *>(ud);
  if (!st || !st->translate_va_fn || !dst || len == 0U) return false;
  const void *src = st->translate_va_fn(gpu_va, len, st->translate_va_user);
  if (!src) return false;
  std::memcpy(dst, src, len);
  return true;
}

void kbasePreloadGpuRunHook(struct csffw_emu_state *st, const MaliCsfGpuRunInfo *info, void *ud) {
  auto *ctx = static_cast<KbasePreloadHookCtx *>(ud);
  if (!ctx || !ctx->rec || !info) return;
  OutputShaderDispatchRecord rec{};
  valhall_populate_dispatch_record(st, info, kbaseReadMemCb, st, ++ctx->seq, 1U, 0U, &rec);
  output_trace_record_dispatch(ctx->rec, &rec);
}

struct BackendHolder {
  std::once_flag init_once;
  PreloadMode mode = PreloadMode::kPanthorEmu;
  const PanthorBackendOps *panthor_ops = nullptr;
  void *kbase_dl = nullptr;
  OutputTraceRecorder *trace_rec = nullptr;
  std::string trace_out_path;
  KbasePreloadHookCtx kbase_hook_ctx{};
  void (*kbase_set_hook)(MaliCsfGpuRunHookFn, void *) = nullptr;
  std::unique_ptr<panthor2kbase::PanthorToKbaseAdapter> adapter;

  std::mutex synth_mu;
  std::unordered_set<void *> synthetic_devices;
  std::unordered_set<void *> synthetic_versions;

  ~BackendHolder() {
    ReentryGuard guard;
    if (kbase_set_hook) kbase_set_hook(nullptr, nullptr);
    if (panthor_ops && panthor_ops->attach_trace_recorder) {
      panthor_ops->attach_trace_recorder(nullptr);
    }
    if (trace_rec && !trace_out_path.empty()) {
      output_trace_flush_jsonl(trace_rec, trace_out_path.c_str());
    }
    adapter.reset();
    if (trace_rec) {
      output_trace_destroy(trace_rec);
      trace_rec = nullptr;
    }
  }

  void ensureInit() {
    std::call_once(init_once, [this]() {
      ReentryGuard guard;
      panthor_ops = panthor_emu_default_ops();
      const char *trace_env = std::getenv("PANTHOR_TRACE_OUT");
      if (trace_env && trace_env[0]) {
        trace_out_path = trace_env;
      }
      const char *mode_env = std::getenv("PANTHOR_PRELOAD_MODE");
      if (mode_env && std::strcmp(mode_env, "kbase_adapter") == 0) {
        mode = PreloadMode::kKbaseAdapter;
        const char *stub_env = std::getenv("PANTHOR_KBASE_STUB_SO");
        const char *stub_path = (stub_env && stub_env[0])
                                    ? stub_env
                                    : "third_party/prebuilts/mali_kbase_emu/libmali_kbase_emu_stub.so";
        kbase_dl = dlopen(stub_path, RTLD_NOW | RTLD_LOCAL);
        if (kbase_dl) {
          using GetOpsFn = const MaliKbaseBackendOps *(*)();
          using SetHookFn = void (*)(MaliCsfGpuRunHookFn, void *);
          auto get_ops = reinterpret_cast<GetOpsFn>(dlsym(kbase_dl, "mali_kbase_backend_default_ops"));
          kbase_set_hook = reinterpret_cast<SetHookFn>(dlsym(kbase_dl, "mali_kbase_stub_rt_set_gpu_run_hook"));
          const char *prof_env = std::getenv("PANTHOR_KBASE_PROFILE");
          const char *prof_name = (prof_env && prof_env[0]) ? prof_env : "husky_r54p1_v1_38";
          const panthor2kbase::TargetConfig *cfg = panthor2kbase::gen::lookupBuiltinProfile(prof_name);
          if (get_ops && cfg) {
            if (!trace_out_path.empty()) {
              trace_rec = output_trace_create("path2_panthor2kbase", prof_name);
              kbase_hook_ctx.rec = trace_rec;
              if (kbase_set_hook) kbase_set_hook(kbasePreloadGpuRunHook, &kbase_hook_ctx);
            }
            adapter = std::make_unique<panthor2kbase::PanthorToKbaseAdapter>(*cfg, get_ops(), trace_rec);
          }
        }
      } else {
        if (!trace_out_path.empty() && panthor_ops && panthor_ops->attach_trace_recorder) {
          trace_rec = output_trace_create("path1_panthor_emu", panthor_ops->backend_name);
          panthor_ops->attach_trace_recorder(trace_rec);
        }
      }
    });
  }

  bool isVirtualPath(const char *path) const {
    return path && std::strcmp(path, kVirtualRenderNode) == 0;
  }

  bool isVirtualFd(int fd) {
    if (fd < 20000) return false;
    ensureInit();
    if (mode == PreloadMode::kKbaseAdapter && adapter) return adapter->isVirtualFd(fd);
    return panthor_ops && panthor_ops->is_panthor_fd(fd) != 0;
  }
};

BackendHolder &backend() {
  static BackendHolder h;
  return h;
}

drmDevicePtr allocSyntheticDevice() {
  auto *s = static_cast<SyntheticDrmDev *>(std::calloc(1, sizeof(SyntheticDrmDev)));
  if (!s) return nullptr;
  std::snprintf(s->node_path, sizeof(s->node_path), "%s", kVirtualRenderNode);
  std::snprintf(s->fullname, sizeof(s->fullname), "/soc/gpu@fb000000");
  std::snprintf(s->compat0, sizeof(s->compat0), "arm,mali-valhall-csf");
  s->compat_list[0] = s->compat0;
  s->compat_list[1] = nullptr;
  s->nodes[DRM_NODE_RENDER] = s->node_path;
  std::snprintf(s->businfo.fullname, sizeof(s->businfo.fullname), "%s", s->fullname);
  s->devinfo.compatible = s->compat_list;

  s->dev.nodes = s->nodes;
  s->dev.available_nodes = (1 << DRM_NODE_RENDER);
  s->dev.bustype = DRM_BUS_PLATFORM;
  s->dev.businfo.platform = &s->businfo;
  s->dev.deviceinfo.platform = &s->devinfo;
  return &s->dev;
}

}  // namespace

extern "C" {

int open(const char *pathname, int flags, ...) {
  mode_t mode = 0;
  if (flags & O_CREAT) {
    va_list ap;
    va_start(ap, flags);
    mode = static_cast<mode_t>(va_arg(ap, unsigned int));
    va_end(ap);
  }
  auto &r = realSyms();
  if (g_reentry_depth > 0) return r.open_fn(pathname, flags, mode);
  auto &b = backend();
  if (b.isVirtualPath(pathname)) {
    ReentryGuard guard;
    b.ensureInit();
    if (std::getenv("PANTHOR_PRELOAD_TRACE")) std::fprintf(stderr, "[preload] open(%s)\n", pathname);
    if (b.mode == PreloadMode::kKbaseAdapter && b.adapter) {
      return b.adapter->openDrm(pathname, flags, mode);
    }
    return b.panthor_ops->open_drm(pathname, flags, mode);
  }
  return r.open_fn(pathname, flags, mode);
}

int open64(const char *pathname, int flags, ...) {
  mode_t mode = 0;
  if (flags & O_CREAT) {
    va_list ap;
    va_start(ap, flags);
    mode = static_cast<mode_t>(va_arg(ap, unsigned int));
    va_end(ap);
  }
  auto &r = realSyms();
  auto fn = r.open64_fn ? r.open64_fn : r.open_fn;
  if (g_reentry_depth > 0) return fn(pathname, flags, mode);
  auto &b = backend();
  if (b.isVirtualPath(pathname)) {
    ReentryGuard guard;
    b.ensureInit();
    if (std::getenv("PANTHOR_PRELOAD_TRACE")) std::fprintf(stderr, "[preload] open(%s)\n", pathname);
    if (b.mode == PreloadMode::kKbaseAdapter && b.adapter) {
      return b.adapter->openDrm(pathname, flags, mode);
    }
    return b.panthor_ops->open_drm(pathname, flags, mode);
  }
  return fn(pathname, flags, mode);
}

int openat(int dirfd, const char *pathname, int flags, ...) {
  mode_t mode = 0;
  if (flags & O_CREAT) {
    va_list ap;
    va_start(ap, flags);
    mode = static_cast<mode_t>(va_arg(ap, unsigned int));
    va_end(ap);
  }
  auto &r = realSyms();
  if (g_reentry_depth > 0) return r.openat_fn(dirfd, pathname, flags, mode);
  auto &b = backend();
  if (b.isVirtualPath(pathname)) {
    ReentryGuard guard;
    b.ensureInit();
    if (b.mode == PreloadMode::kKbaseAdapter && b.adapter) {
      return b.adapter->openDrm(pathname, flags, mode);
    }
    return b.panthor_ops->open_drm(pathname, flags, mode);
  }
  return r.openat_fn(dirfd, pathname, flags, mode);
}

int openat64(int dirfd, const char *pathname, int flags, ...) {
  mode_t mode = 0;
  if (flags & O_CREAT) {
    va_list ap;
    va_start(ap, flags);
    mode = static_cast<mode_t>(va_arg(ap, unsigned int));
    va_end(ap);
  }
  auto &r = realSyms();
  auto fn = r.openat64_fn ? r.openat64_fn : r.openat_fn;
  if (g_reentry_depth > 0) return fn(dirfd, pathname, flags, mode);
  auto &b = backend();
  if (b.isVirtualPath(pathname)) {
    ReentryGuard guard;
    b.ensureInit();
    if (b.mode == PreloadMode::kKbaseAdapter && b.adapter) {
      return b.adapter->openDrm(pathname, flags, mode);
    }
    return b.panthor_ops->open_drm(pathname, flags, mode);
  }
  return fn(dirfd, pathname, flags, mode);
}

int close(int fd) {
  auto &r = realSyms();
  if (g_reentry_depth > 0 || fd < 20000) return r.close_fn(fd);
  auto &b = backend();
  if (b.isVirtualFd(fd)) {
    ReentryGuard guard;
    if (b.mode == PreloadMode::kKbaseAdapter && b.adapter) return b.adapter->closeDrm(fd);
    return b.panthor_ops->close_drm(fd);
  }
  return r.close_fn(fd);
}

int dup(int oldfd) {
  auto &r = realSyms();
  if (g_reentry_depth > 0 || oldfd < 20000) return r.dup_fn(oldfd);
  auto &b = backend();
  if (b.isVirtualFd(oldfd)) {
    ReentryGuard guard;
    if (b.mode == PreloadMode::kKbaseAdapter && b.adapter) return b.adapter->dupDrm(oldfd);
    return b.panthor_ops->dup_drm(oldfd);
  }
  return r.dup_fn(oldfd);
}

int dup2(int oldfd, int newfd) {
  auto &r = realSyms();
  if (g_reentry_depth > 0 || oldfd < 20000) return r.dup2_fn(oldfd, newfd);
  auto &b = backend();
  if (b.isVirtualFd(oldfd)) {
    ReentryGuard guard;
    if (b.mode == PreloadMode::kKbaseAdapter && b.adapter) return b.adapter->dupDrm(oldfd);
    return b.panthor_ops->dup_drm(oldfd);
  }
  return r.dup2_fn(oldfd, newfd);
}

int dup3(int oldfd, int newfd, int flags) {
  auto &r = realSyms();
  if (g_reentry_depth > 0 || oldfd < 20000) return r.dup3_fn(oldfd, newfd, flags);
  auto &b = backend();
  if (b.isVirtualFd(oldfd)) {
    ReentryGuard guard;
    if (b.mode == PreloadMode::kKbaseAdapter && b.adapter) return b.adapter->dupDrm(oldfd);
    return b.panthor_ops->dup_drm(oldfd);
  }
  return r.dup3_fn(oldfd, newfd, flags);
}

int fcntl(int fd, int cmd, ...) {
  va_list ap;
  va_start(ap, cmd);
  unsigned long arg = va_arg(ap, unsigned long);
  va_end(ap);
  auto &r = realSyms();
  if (g_reentry_depth > 0 || fd < 20000) return r.fcntl_fn(fd, cmd, arg);
  auto &b = backend();
  if (b.isVirtualFd(fd)) {
    ReentryGuard guard;
    if (cmd == F_DUPFD || cmd == F_DUPFD_CLOEXEC) {
      if (b.mode == PreloadMode::kKbaseAdapter && b.adapter) return b.adapter->dupDrm(fd);
      return b.panthor_ops->dup_drm(fd);
    }
    if (cmd == F_GETFD) return FD_CLOEXEC;
    if (cmd == F_SETFD) return 0;
    if (cmd == F_GETFL) return O_RDWR;
    return 0;
  }
  return r.fcntl_fn(fd, cmd, arg);
}


int fcntl64(int fd, int cmd, ...) {
  va_list ap;
  va_start(ap, cmd);
  unsigned long arg = va_arg(ap, unsigned long);
  va_end(ap);
  auto &r = realSyms();
  auto fn = r.fcntl64_fn ? r.fcntl64_fn : r.fcntl_fn;
  if (g_reentry_depth > 0 || fd < 20000) return fn(fd, cmd, arg);
  auto &b = backend();
  if (b.isVirtualFd(fd)) {
    ReentryGuard guard;
    if (cmd == F_DUPFD || cmd == F_DUPFD_CLOEXEC) {
      if (b.mode == PreloadMode::kKbaseAdapter && b.adapter) return b.adapter->dupDrm(fd);
      return b.panthor_ops->dup_drm(fd);
    }
    if (cmd == F_GETFD) return FD_CLOEXEC;
    if (cmd == F_SETFD) return 0;
    if (cmd == F_GETFL) return O_RDWR;
    return 0;
  }
  return fn(fd, cmd, arg);
}

int fstat(int fd, struct stat *statbuf) {
  auto &r = realSyms();
  if (g_reentry_depth > 0 || fd < 20000) return r.fstat_fn(fd, statbuf);
  auto &b = backend();
  if (b.isVirtualFd(fd)) {
    ReentryGuard guard;
    if (b.mode == PreloadMode::kKbaseAdapter && b.adapter) return b.adapter->fstatDrm(fd, statbuf);
    return b.panthor_ops->fstat_drm(fd, statbuf);
  }
  return r.fstat_fn(fd, statbuf);
}

int stat(const char *pathname, struct stat *statbuf) {
  auto &r = realSyms();
  if (g_reentry_depth > 0) return r.stat_fn(pathname, statbuf);
  auto &b = backend();
  if (b.isVirtualPath(pathname)) {
    std::memset(statbuf, 0, sizeof(*statbuf));
    statbuf->st_mode = S_IFCHR | 0666;
    statbuf->st_rdev = makedev(226, 128);
    statbuf->st_nlink = 1;
    return 0;
  }
  return r.stat_fn(pathname, statbuf);
}


int fstat64(int fd, struct stat64 *statbuf) {
  auto &r = realSyms();
  auto fn = r.fstat64_fn ? r.fstat64_fn : reinterpret_cast<int (*)(int, struct stat64 *)>(r.fstat_fn);
  if (g_reentry_depth > 0 || fd < 20000) return fn(fd, statbuf);
  auto &b = backend();
  if (b.isVirtualFd(fd)) {
    ReentryGuard guard;
    struct stat st{};
    int rc = (b.mode == PreloadMode::kKbaseAdapter && b.adapter) ? b.adapter->fstatDrm(fd, &st)
                                                                  : b.panthor_ops->fstat_drm(fd, &st);
    if (rc == 0) {
      std::memset(statbuf, 0, sizeof(*statbuf));
      statbuf->st_mode = st.st_mode;
      statbuf->st_rdev = st.st_rdev;
      statbuf->st_nlink = st.st_nlink;
    }
    return rc;
  }
  return fn(fd, statbuf);
}

int stat64(const char *pathname, struct stat64 *statbuf) {
  auto &r = realSyms();
  auto fn = r.stat64_fn ? r.stat64_fn : reinterpret_cast<int (*)(const char *, struct stat64 *)>(r.stat_fn);
  if (g_reentry_depth > 0) return fn(pathname, statbuf);
  auto &b = backend();
  if (b.isVirtualPath(pathname)) {
    std::memset(statbuf, 0, sizeof(*statbuf));
    statbuf->st_mode = S_IFCHR | 0666;
    statbuf->st_rdev = makedev(226, 128);
    statbuf->st_nlink = 1;
    return 0;
  }
  return fn(pathname, statbuf);
}

int ioctl(int fd, unsigned long request, ...) {
  va_list ap;
  va_start(ap, request);
  void *arg = va_arg(ap, void *);
  va_end(ap);
  auto &r = realSyms();
  if (g_reentry_depth > 0 || fd < 20000) return r.ioctl_fn(fd, request, arg);
  auto &b = backend();
  if (b.isVirtualFd(fd)) {
    ReentryGuard guard;
    int rc = (b.mode == PreloadMode::kKbaseAdapter && b.adapter)
                 ? b.adapter->ioctlDrm(fd, request, arg)
                 : b.panthor_ops->ioctl_drm(fd, request, arg);
    if (std::getenv("PANTHOR_PRELOAD_TRACE")) {
      std::fprintf(stderr, "[preload] ioctl(fd=%d, nr=0x%x) -> %d (errno=%d)\n",
                   fd, static_cast<unsigned>(_IOC_NR(request)), rc, errno);
    }
    return rc;
  }
  return r.ioctl_fn(fd, request, arg);
}

void *mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset) {
  auto &r = realSyms();
  if (g_reentry_depth > 0 || fd < 20000) return r.mmap_fn(addr, length, prot, flags, fd, offset);
  auto &b = backend();
  if (b.isVirtualFd(fd)) {
    ReentryGuard guard;
    if (b.mode == PreloadMode::kKbaseAdapter && b.adapter) {
      return b.adapter->mmapDrm(addr, length, prot, flags, fd, offset);
    }
    return b.panthor_ops->mmap_drm(addr, length, prot, flags, fd, offset);
  }
  return r.mmap_fn(addr, length, prot, flags, fd, offset);
}

void *mmap64(void *addr, size_t length, int prot, int flags, int fd, off64_t offset) {
  auto &r = realSyms();
  if (g_reentry_depth > 0 || fd < 20000) {
    return r.mmap64_fn ? r.mmap64_fn(addr, length, prot, flags, fd, offset)
                       : r.mmap_fn(addr, length, prot, flags, fd, static_cast<off_t>(offset));
  }
  auto &b = backend();
  if (b.isVirtualFd(fd)) {
    ReentryGuard guard;
    if (b.mode == PreloadMode::kKbaseAdapter && b.adapter) {
      return b.adapter->mmapDrm(addr, length, prot, flags, fd, offset);
    }
    return b.panthor_ops->mmap_drm(addr, length, prot, flags, fd, offset);
  }
  return r.mmap64_fn ? r.mmap64_fn(addr, length, prot, flags, fd, offset)
                     : r.mmap_fn(addr, length, prot, flags, fd, static_cast<off_t>(offset));
}

int munmap(void *addr, size_t length) {
  auto &r = realSyms();
  if (g_reentry_depth > 0) return r.munmap_fn(addr, length);
  auto &b = backend();
  if (b.mode == PreloadMode::kKbaseAdapter && b.adapter) {
    ReentryGuard guard;
    int rc = 0;
    if (b.adapter->tryMunmapDrm(addr, length, &rc)) {
      return rc;
    }
  }
  return r.munmap_fn(addr, length);
}

int poll(struct pollfd *fds, nfds_t nfds, int timeout) {
  auto &r = realSyms();
  if (g_reentry_depth > 0) return r.poll_fn(fds, nfds, timeout);
  auto &b = backend();
  if (fds && nfds >= 1) {
    bool any_virtual = false;
    for (nfds_t i = 0; i < nfds; ++i) {
      if (b.isVirtualFd(fds[i].fd)) {
        any_virtual = true;
        break;
      }
    }
    if (any_virtual) {
      ReentryGuard guard;
      if (b.mode == PreloadMode::kKbaseAdapter && b.adapter) {
        return b.adapter->pollDrm(fds, nfds, timeout);
      }
      return b.panthor_ops->poll_drm(fds, nfds, timeout);
    }
  }
  return r.poll_fn(fds, nfds, timeout);
}

int drmGetDevices2(uint32_t flags, drmDevicePtr devices[], int max_devices) {
  (void)flags;
  if (!devices) return 1;
  if (max_devices <= 0) return 0;
  drmDevicePtr d = allocSyntheticDevice();
  if (!d) return -ENOMEM;
  auto &b = backend();
  std::lock_guard<std::mutex> lk(b.synth_mu);
  b.synthetic_devices.insert(d);
  devices[0] = d;
  if (std::getenv("PANTHOR_PRELOAD_TRACE")) std::fprintf(stderr, "[preload] drmGetDevices2 -> 1\n");
  return 1;
}

int drmGetDevice2(int fd, uint32_t flags, drmDevicePtr *device) {
  (void)flags;
  auto &b = backend();
  if (!b.isVirtualFd(fd) || !device) return -ENODEV;
  drmDevicePtr d = allocSyntheticDevice();
  if (!d) return -ENOMEM;
  std::lock_guard<std::mutex> lk(b.synth_mu);
  b.synthetic_devices.insert(d);
  *device = d;
  return 0;
}

void drmFreeDevice(drmDevicePtr *device) {
  if (!device || !*device) return;
  auto &b = backend();
  std::lock_guard<std::mutex> lk(b.synth_mu);
  if (b.synthetic_devices.erase(*device)) {
    std::free(*device);
    *device = nullptr;
  }
}

void drmFreeDevices(drmDevicePtr devices[], int count) {
  if (!devices) return;
  for (int i = 0; i < count; ++i) drmFreeDevice(&devices[i]);
}

drmVersionPtr drmGetVersion(int fd) {
  auto &b = backend();
  if (!b.isVirtualFd(fd)) return nullptr;
  auto *v = static_cast<drmVersionPtr>(std::calloc(1, sizeof(drmVersion)));
  if (!v) return nullptr;
  v->version_major = 1;
  v->version_minor = 9;
  v->version_patchlevel = 0;
  v->name = strdup("panthor");
  v->name_len = static_cast<int>(std::strlen(v->name));
  v->date = strdup("20261205");
  v->date_len = static_cast<int>(std::strlen(v->date));
  v->desc = strdup("Panthor DRM driver (panthor2kbase zero-overlay)");
  v->desc_len = static_cast<int>(std::strlen(v->desc));
  if (std::getenv("PANTHOR_PRELOAD_TRACE")) std::fprintf(stderr, "[preload] drmGetVersion(fd=%d) -> panthor 1.9\n", fd);
  std::lock_guard<std::mutex> lk(b.synth_mu);
  b.synthetic_versions.insert(v);
  return v;
}

void drmFreeVersion(drmVersionPtr v) {
  if (!v) return;
  auto &b = backend();
  std::lock_guard<std::mutex> lk(b.synth_mu);
  if (b.synthetic_versions.erase(v)) {
    std::free(v->name);
    std::free(v->date);
    std::free(v->desc);
    std::free(v);
  }
}

int drmGetCap(int fd, uint64_t capability, uint64_t *value) {
  auto &b = backend();
  if (!b.isVirtualFd(fd) || !value) return -ENODEV;
  if (capability == DRM_CAP_SYNCOBJ || capability == DRM_CAP_SYNCOBJ_TIMELINE) {
    *value = 1ULL;
    return 0;
  }
  if (capability == DRM_CAP_PRIME) {
    *value = DRM_PRIME_CAP_IMPORT | DRM_PRIME_CAP_EXPORT;
    return 0;
  }
  *value = 0ULL;
  return 0;
}

int drmIoctl(int fd, unsigned long request, void *arg) { return ioctl(fd, request, arg); }

int drmCloseBufferHandle(int fd, uint32_t handle) {
  struct drm_gem_close req{};
  req.handle = handle;
  return ioctl(fd, DRM_IOCTL_GEM_CLOSE, &req);
}

int drmPrimeHandleToFD(int fd, uint32_t handle, uint32_t flags, int *prime_fd) {
  struct drm_prime_handle req{};
  req.handle = handle;
  req.flags = flags;
  int rc = ioctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &req);
  if (rc == 0 && prime_fd) *prime_fd = req.fd;
  return rc;
}

int drmPrimeFDToHandle(int fd, int prime_fd, uint32_t *handle) {
  struct drm_prime_handle req{};
  req.fd = prime_fd;
  int rc = ioctl(fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &req);
  if (rc == 0 && handle) *handle = req.handle;
  return rc;
}

int drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle) {
  struct drm_syncobj_create req{};
  req.flags = flags;
  int rc = ioctl(fd, DRM_IOCTL_SYNCOBJ_CREATE, &req);
  if (rc == 0 && handle) *handle = req.handle;
  return rc;
}

int drmSyncobjDestroy(int fd, uint32_t handle) {
  struct drm_syncobj_destroy req{};
  req.handle = handle;
  return ioctl(fd, DRM_IOCTL_SYNCOBJ_DESTROY, &req);
}

int drmSyncobjHandleToFD(int fd, uint32_t handle, int *obj_fd) {
  struct drm_syncobj_handle req{};
  req.handle = handle;
  int rc = ioctl(fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &req);
  if (rc == 0 && obj_fd) *obj_fd = req.fd;
  return rc;
}

int drmSyncobjFDToHandle(int fd, int obj_fd, uint32_t *handle) {
  struct drm_syncobj_handle req{};
  req.fd = obj_fd;
  int rc = ioctl(fd, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &req);
  if (rc == 0 && handle) *handle = req.handle;
  return rc;
}

int drmSyncobjExportSyncFile(int fd, uint32_t handle, int *sync_file_fd) {
  struct drm_syncobj_handle req{};
  req.handle = handle;
  req.flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE;
  int rc = ioctl(fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &req);
  if (rc == 0 && sync_file_fd) *sync_file_fd = req.fd;
  return rc;
}

int drmSyncobjImportSyncFile(int fd, uint32_t handle, int sync_file_fd) {
  struct drm_syncobj_handle req{};
  req.handle = handle;
  req.flags = DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE;
  req.fd = sync_file_fd;
  return ioctl(fd, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &req);
}

int drmSyncobjWait(int fd, uint32_t *handles, unsigned num_handles, int64_t timeout_nsec,
                   unsigned flags, uint32_t *first_signaled) {
  struct drm_syncobj_wait req{};
  req.handles = reinterpret_cast<uintptr_t>(handles);
  req.count_handles = num_handles;
  req.timeout_nsec = timeout_nsec;
  req.flags = flags;
  int rc = ioctl(fd, DRM_IOCTL_SYNCOBJ_WAIT, &req);
  if (rc == 0 && first_signaled) *first_signaled = req.first_signaled;
  return rc;
}

int drmSyncobjReset(int fd, const uint32_t *handles, uint32_t handle_count) {
  struct drm_syncobj_array req{};
  req.handles = reinterpret_cast<uintptr_t>(handles);
  req.count_handles = handle_count;
  return ioctl(fd, DRM_IOCTL_SYNCOBJ_RESET, &req);
}

int drmSyncobjSignal(int fd, const uint32_t *handles, uint32_t handle_count) {
  struct drm_syncobj_array req{};
  req.handles = reinterpret_cast<uintptr_t>(handles);
  req.count_handles = handle_count;
  return ioctl(fd, DRM_IOCTL_SYNCOBJ_SIGNAL, &req);
}

int drmSyncobjTimelineSignal(int fd, const uint32_t *handles, uint64_t *points, uint32_t handle_count) {
  struct drm_syncobj_timeline_array req{};
  req.handles = reinterpret_cast<uintptr_t>(handles);
  req.points = reinterpret_cast<uintptr_t>(points);
  req.count_handles = handle_count;
  return ioctl(fd, DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, &req);
}

int drmSyncobjTimelineWait(int fd, uint32_t *handles, uint64_t *points, unsigned num_handles,
                           int64_t timeout_nsec, unsigned flags, uint32_t *first_signaled) {
  struct drm_syncobj_timeline_wait req{};
  req.handles = reinterpret_cast<uintptr_t>(handles);
  req.points = reinterpret_cast<uintptr_t>(points);
  req.count_handles = num_handles;
  req.timeout_nsec = timeout_nsec;
  req.flags = flags;
  int rc = ioctl(fd, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, &req);
  if (rc == 0 && first_signaled) *first_signaled = req.first_signaled;
  return rc;
}

int drmSyncobjQuery(int fd, uint32_t *handles, uint64_t *points, uint32_t handle_count) {
  struct drm_syncobj_timeline_array req{};
  req.handles = reinterpret_cast<uintptr_t>(handles);
  req.points = reinterpret_cast<uintptr_t>(points);
  req.count_handles = handle_count;
  return ioctl(fd, DRM_IOCTL_SYNCOBJ_QUERY, &req);
}

int drmSyncobjQuery2(int fd, uint32_t *handles, uint64_t *points, uint32_t handle_count, uint32_t flags) {
  struct drm_syncobj_timeline_array req{};
  req.handles = reinterpret_cast<uintptr_t>(handles);
  req.points = reinterpret_cast<uintptr_t>(points);
  req.count_handles = handle_count;
  req.flags = flags;
  return ioctl(fd, DRM_IOCTL_SYNCOBJ_QUERY, &req);
}

int drmSyncobjTransfer(int fd, uint32_t dst_handle, uint64_t dst_point,
                       uint32_t src_handle, uint64_t src_point, uint32_t flags) {
  struct drm_syncobj_transfer req{};
  req.src_handle = src_handle;
  req.dst_handle = dst_handle;
  req.src_point = src_point;
  req.dst_point = dst_point;
  req.flags = flags;
  return ioctl(fd, DRM_IOCTL_SYNCOBJ_TRANSFER, &req);
}

}  // extern "C"
