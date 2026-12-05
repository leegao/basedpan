#pragma once

#include <stddef.h>
#include <stdint.h>
#include "panthor2kbase/kbase_version_profile.h"
#include "panthor2kbase/output_trace.h"
#include "panthor2kbase/panthor_backend_abi.h"

struct MaliKbaseBackendOps;
struct pollfd;

namespace panthor2kbase {

/**
 * Zero-mesa_overlay Panthor->Kbase adapter instance configured for target
 * profile `(v, kappa, delta)` and wired to a Kbase backend vtable
 * (either `libmali_kbase_emu_stub.so` on x86-64 or POSIX `/dev/mali0`).
 */
class PanthorToKbaseAdapter {
 public:
  PanthorToKbaseAdapter(const TargetConfig &cfg, const MaliKbaseBackendOps *kbase_ops,
                        OutputTraceRecorder *trace_rec = nullptr);
  ~PanthorToKbaseAdapter();

  int openDrm(const char *path, int flags, unsigned int mode);
  int dupDrm(int fd);
  int closeDrm(int fd);
  bool isVirtualFd(int fd) const;
  int fstatDrm(int fd, void *statbuf) const;
  int ioctlDrm(int fd, unsigned long req, void *arg);
  void *mmapDrm(void *addr, size_t len, int prot, int flags, int fd, int64_t off);
  int munmapDrm(void *addr, size_t len);
  int pollDrm(struct pollfd *fds, unsigned long nfds, int timeout);

  /**
   * Checks whether `addr` belongs to an adapter-managed BO or USER_MMIO mapping.
   * If managed, applies the SAME_VA munmap guard, writes the POSIX return code to
   * `*out_rc`, and returns `true`. If unmanaged, returns `false` so `LD_PRELOAD`
   * can pass the call through to real `munmap()` without leaking non-BO memory.
   */
  bool tryMunmapDrm(void *addr, size_t len, int *out_rc);

  const TargetConfig &config() const { return cfg_; }
  uint64_t totalKbaseIoctls() const;
  uint64_t totalCsfSyncUpgrades() const;
  uint64_t totalTilerHeapRewrites() const;
  uint64_t identityArenaBase() const;
  uint64_t fixedVaZoneBase() const;
  uint64_t fixedVaAllocCount() const;
  uint64_t execFixedBiasCount() const;
  uint32_t distinctVmMaliFdCount() const;
  uint64_t lastUserIoInsertOffset() const;
  uint64_t memAliasCalls() const;
  uint64_t memCommitCalls() const;
  uint64_t memImportCalls() const;
  uint64_t glbIfaceProbedCount() const;
  uint64_t timeinfoProbedCount() const;
  uint64_t probedCoherencyFeatures() const;
  uint64_t transitiveChunksNormalized() const;
  uint32_t openVirtualFdCount() const;

 private:
  struct Impl;
  TargetConfig cfg_;
  Impl *impl_;
};

}  // namespace panthor2kbase
