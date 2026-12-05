#pragma once

#include <cstddef>
#include <cstdint>
#include "adapter_context.h"

namespace panthor2kbase {

/**
 * Manages Panthor BO lifecycle, zero-MAP_FIXED Kbase materialization in
 * FIXED_VA_ZONE / EXEC_FIXED_VA_ZONE, bidirectional staging sync, BO_SYNC,
 * circular ringbuffer MEM_ALIAS, PRIME MEM_IMPORT, and mmap/munmap.
 */
class BoManager {
 public:
  explicit BoManager(AdapterContext &ctx) : ctx_(ctx) {}

  void cleanupAllBosLocked();

  uint64_t translatePanthorVaToKbaseVa(uint32_t vm_id, uint64_t panthor_va) const;
  void *resolvePanthorVaCpu(uint32_t vm_id, uint64_t panthor_va, size_t len);

  void syncBoStagingToKbase(AdapterBo &bo);
  void syncAllStagingToKbase();
  void syncBoKbaseToStaging(AdapterBo &bo);
  void syncAllKbaseToStaging();

  int ensureStagingMapping(AdapterBo &bo);
  int ensureBoCommittedLocked(AdapterBo &bo);
  int materializeKbaseBoLocked(uint32_t vm_id, AdapterBo &bo, uint64_t panthor_va,
                               uint32_t bind_flags);
  uint64_t tryBindCircularAliasLocked(uint32_t vm_id, AdapterBo &bo, uint64_t size);

  int registerDeferredBo(void *req);
  int ensureBoCommittedIoctl(void *req);
  int assignMmapCookie(void *req);
  int vmBind(void *req);
  int syncBos(void *req);
  int primeHandleToFd(void *req);
  int primeFdToHandle(void *req);
  int gemClose(void *req);

  void *mmapBoOrMmio(size_t len, int64_t off);
  bool tryMunmapManaged(void *addr, int *out_rc);

 private:
  AdapterContext &ctx_;
};

}  // namespace panthor2kbase
