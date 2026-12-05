#pragma once

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include "adapter_context.h"
#include "panthor2kbase_spec_gen.hpp"

namespace panthor2kbase {

class BoManager;
class VmManager;

/**
 * Manages Kbase CSGs, subqueues, tiler heaps, command-stream normalization,
 * VA alpha-renaming, per-VM event_bo seqno wiring, and ring staging/kick.
 */
class CsgManager {
 public:
  CsgManager(AdapterContext &ctx, VmManager &vm_mgr, BoManager &bo_mgr)
      : ctx_(ctx), vm_mgr_(vm_mgr), bo_mgr_(bo_mgr) {}

  static uint8_t translatePanthorPriorityToKbase(uint8_t panthor_prio);

  int emitGroupOrHeapOp(gen::KbaseOpId op, void *req, gen::KbaseCallResult *out);
  int registerTilerHeap(void *req, const gen::KbaseCallResult &init);
  int unregisterTilerHeap(void *req);

  int bindSubqueues(void *req, const gen::KbaseCallResult &csg, bool shared_csg);
  int teardownGroup(void *req);
  int getGroupState(void *req);

  int normalizeStreams(void *req, const gen::CsNormPolicy &policy);
  int stageRingAndKick(void *req);

 private:
  void alphaRenameSpdAtPanthorVa(uint32_t vm_id, uint64_t spd_panthor_va);
  void alphaRenameStreamVas(uint32_t vm_id, uint64_t *stream, size_t size_bytes);
  void redirectSubqCtxSyncobjsLocked(uint32_t vm_id, uint32_t group_handle, AdapterSubqueue &sq,
                                     uint64_t subq_ctx_panthor_va);

  AdapterContext &ctx_;
  VmManager &vm_mgr_;
  BoManager &bo_mgr_;
};

}  // namespace panthor2kbase
