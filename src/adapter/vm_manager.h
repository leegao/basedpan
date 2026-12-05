#pragma once

#include <cstdint>
#include "adapter_context.h"

namespace panthor2kbase {

/** Manages primary Kbase context init, hardware probing, per-VM FDs, and per-VM event_bos. */
class VmManager {
 public:
  explicit VmManager(AdapterContext &ctx) : ctx_(ctx) {}

  int initPrimaryContextLocked();
  void probeGpuPropsLocked();
  bool allocEventBoForFdLocked(int fd, uint64_t *out_va, uint8_t **out_cpu);
  void freeEventBoLocked(int fd, uint64_t va, uint8_t *cpu);
  void drainKbaseNotificationsLocked(uint32_t vm_id);
  void cleanupAllVmsLocked();

  int dispatchDevQuery(void *req);
  int createVm(void *req);
  int destroyVm(void *req);
  int getVmState(void *req);

 private:
  AdapterContext &ctx_;
};

}  // namespace panthor2kbase
