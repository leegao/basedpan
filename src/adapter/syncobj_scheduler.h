#pragma once

#include <cstdint>
#include <mutex>
#include "adapter_context.h"

namespace panthor2kbase {

class BoManager;

/**
 * Manages DRM syncobjs, strict hardware seqno retirement gating, absolute
 * CLOCK_MONOTONIC timeouts, and two-pass cross-subqueue dependency propagation.
 */
class SyncobjScheduler {
 public:
  SyncobjScheduler(AdapterContext &ctx, BoManager &bo_mgr) : ctx_(ctx), bo_mgr_(bo_mgr) {}

  bool isSyncobjReadyLocked(const AdapterSyncobj &so, uint64_t needed_point) const;

  int handleSyncobjIoctl(unsigned int nr, void *arg, std::unique_lock<std::mutex> &lk);
  int prescanWaits(void *req);
  int propagateSignals(void *req);

 private:
  AdapterContext &ctx_;
  BoManager &bo_mgr_;
};

}  // namespace panthor2kbase
