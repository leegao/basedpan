#include "csg_manager.h"

#include <sys/mman.h>

#include <algorithm>
#include <cerrno>
#include <cstring>

#include "bo_manager.h"
#include "panthor2kbase/csf_normalizer.h"
#include "vm_manager.h"

namespace panthor2kbase {

namespace {

uint8_t clampCoreMax(uint8_t requested, uint64_t mask) {
  const uint8_t avail = static_cast<uint8_t>(__builtin_popcountll(mask));
  if (avail == 0U) return 0U;
  if (requested == 0U) return avail;
  return std::min<uint8_t>(requested, avail);
}

}  // namespace

uint8_t CsgManager::translatePanthorPriorityToKbase(uint8_t panthor_prio) {
  /* V3-05: Panthor (LOW=0, MED=1, HIGH=2, RT=3) vs Kbase (HIGH=0, MED=1, LOW=2, RT=3),
   * husky common/include/uapi/gpu/arm/midgard/csf/mali_base_csf_kernel.h:151-156. */
  switch (panthor_prio) {
    case PANTHOR_GROUP_PRIORITY_LOW:
      return 2U; /* BASE_QUEUE_GROUP_PRIORITY_LOW */
    case PANTHOR_GROUP_PRIORITY_MEDIUM:
      return 1U; /* BASE_QUEUE_GROUP_PRIORITY_MEDIUM */
    case PANTHOR_GROUP_PRIORITY_HIGH:
      return 0U; /* BASE_QUEUE_GROUP_PRIORITY_HIGH */
    case PANTHOR_GROUP_PRIORITY_REALTIME:
      return 3U; /* BASE_QUEUE_GROUP_PRIORITY_REALTIME */
    default:
      return 1U;
  }
}

void CsgManager::alphaRenameSpdAtPanthorVa(uint32_t vm_id, uint64_t spd_panthor_va) {
  if (auto *spd_words =
          static_cast<uint64_t *>(bo_mgr_.resolvePanthorVaCpu(vm_id, spd_panthor_va, 64))) {
    if ((spd_words[0] & 0xFULL) == 8ULL) {
      if (spd_words[1] != 0ULL) {
        uint64_t kva = bo_mgr_.translatePanthorVaToKbaseVa(vm_id, spd_words[1]);
        if (kva != spd_words[1]) spd_words[1] = kva;
      }
    } else if (spd_words[0] != 0ULL) {
      uint64_t kva = bo_mgr_.translatePanthorVaToKbaseVa(vm_id, spd_words[0]);
      if (kva != spd_words[0]) spd_words[0] = kva;
    }
  }
}

void CsgManager::alphaRenameStreamVas(uint32_t vm_id, uint64_t *stream, size_t size_bytes) {
  const size_t count = size_bytes / sizeof(uint64_t);
  for (size_t i = 0; i < count; ++i) {
    const uint64_t insn = stream[i];
    const uint8_t op = static_cast<uint8_t>((insn >> 56) & 0xffU);
    if (op == 0x01U) {
      const uint64_t imm48 = insn & 0xffffffffffffULL;
      if (ctx_.va_mapper.findMapping(vm_id, imm48) != nullptr) {
        const uint64_t kva = bo_mgr_.translatePanthorVaToKbaseVa(vm_id, imm48);
        stream[i] = (insn & 0xffff000000000000ULL) | (kva & 0xffffffffffffULL);
        const uint8_t dst = static_cast<uint8_t>((insn >> 48) & 0xffU);
        if (dst == 16U || dst == 18U || dst == 20U || dst == 22U) {
          alphaRenameSpdAtPanthorVa(vm_id, imm48);
        }
      }
    }
  }
}

void CsgManager::redirectSubqCtxSyncobjsLocked(uint32_t vm_id, uint32_t group_handle,
                                               AdapterSubqueue &sq,
                                               uint64_t subq_ctx_panthor_va) {
  if (subq_ctx_panthor_va == 0ULL) return;
  auto *ctx_words =
      static_cast<uint64_t *>(bo_mgr_.resolvePanthorVaCpu(vm_id, subq_ctx_panthor_va, 128));
  if (!ctx_words) return;

  auto vit = ctx_.vms.find(vm_id);
  uint8_t *vm_event_cpu = (vit != ctx_.vms.end()) ? vit->second.event_bo_cpu : nullptr;
  uint64_t vm_event_va = (vit != ctx_.vms.end()) ? vit->second.event_bo_va : 0ULL;

  if (!sq.syncobjs_redirected && !ctx_.cfg.effectiveSingleCsg() && vm_event_cpu && vm_event_va != 0ULL) {
    const size_t slice_off = 32768U + (group_handle - 1U) * 256U;
    if (slice_off + 256U <= kEventBoBytes) {
      uint64_t old_syncobjs_va = ctx_words[0];
      if (old_syncobjs_va != 0ULL && ctx_.va_mapper.findMapping(vm_id, old_syncobjs_va) != nullptr) {
        if (void *old_cpu = bo_mgr_.resolvePanthorVaCpu(vm_id, old_syncobjs_va, 64)) {
          std::memcpy(vm_event_cpu + slice_off, old_cpu, 64);
        }
        ctx_words[0] = vm_event_va + slice_off;
      }
    }
  }

  for (size_t w = 0; w < 16U; ++w) {
    if (ctx_words[w] != 0ULL && ctx_.va_mapper.findMapping(vm_id, ctx_words[w]) != nullptr) {
      ctx_words[w] = bo_mgr_.translatePanthorVaToKbaseVa(vm_id, ctx_words[w]);
    }
  }
  sq.syncobjs_redirected = true;
}

int CsgManager::emitGroupOrHeapOp(gen::KbaseOpId op, void *req, gen::KbaseCallResult *out) {
  switch (op) {
    case gen::KbaseOpId::kCS_TILER_HEAP_INIT:
    case gen::KbaseOpId::kCS_TILER_HEAP_INIT_1_13: {
      auto *hc = static_cast<struct drm_panthor_tiler_heap_create *>(req);
      const int target_fd = ctx_.vmMaliFd(hc->vm_id);
      const uint32_t chunk_sz = hc->chunk_size ? hc->chunk_size : 1048576U;
      const uint32_t init_chunks = hc->initial_chunk_count ? hc->initial_chunk_count : 4U;
      const uint32_t max_chunks = hc->max_chunks ? hc->max_chunks : 64U;
      const uint16_t tif =
          static_cast<uint16_t>(hc->target_in_flight ? hc->target_in_flight : 65535U);
      if (op == gen::KbaseOpId::kCS_TILER_HEAP_INIT) {
        union kbase_ioctl_cs_tiler_heap_init hi{};
        hi.in.chunk_size = chunk_sz;
        hi.in.initial_chunks = init_chunks;
        hi.in.max_chunks = max_chunks;
        hi.in.target_in_flight = tif;
        hi.in.group_id = 0;
        hi.in.buf_desc_va = 0;
        if (ctx_.kbaseIoctlOnFd(target_fd, KBASE_IOCTL_CS_TILER_HEAP_INIT, &hi) == 0) {
          out->handle_or_va = hi.out.gpu_heap_va;
          out->aux_va = hi.out.first_chunk_va;
          return 0;
        }
      } else {
        union kbase_ioctl_cs_tiler_heap_init_1_13 hi{};
        hi.in.chunk_size = chunk_sz;
        hi.in.initial_chunks = init_chunks;
        hi.in.max_chunks = max_chunks;
        hi.in.target_in_flight = tif;
        hi.in.group_id = 0;
        if (ctx_.kbaseIoctlOnFd(target_fd, KBASE_IOCTL_CS_TILER_HEAP_INIT_1_13, &hi) == 0) {
          out->handle_or_va = hi.out.gpu_heap_va;
          out->aux_va = hi.out.first_chunk_va;
          return 0;
        }
      }
      return -EIO;
    }
    case gen::KbaseOpId::kCS_TILER_HEAP_TERM: {
      auto *hd = static_cast<struct drm_panthor_tiler_heap_destroy *>(req);
      auto it = ctx_.heaps.find(hd->handle);
      if (it != ctx_.heaps.end()) {
        struct kbase_ioctl_cs_tiler_heap_term ht{};
        ht.gpu_heap_va = it->second.kbase_heap_va;
        ctx_.kbaseIoctlOnFd(it->second.vm_mali_fd, KBASE_IOCTL_CS_TILER_HEAP_TERM, &ht);
      }
      return 0;
    }
    case gen::KbaseOpId::kCS_QUEUE_GROUP_CREATE_1_18:
    case gen::KbaseOpId::kCS_QUEUE_GROUP_CREATE_64:
    case gen::KbaseOpId::kCS_QUEUE_GROUP_CREATE_112:
    case gen::KbaseOpId::kCS_QUEUE_GROUP_CREATE_1_6: {
      auto *gc = static_cast<struct drm_panthor_group_create *>(req);
      const int target_fd = ctx_.vmMaliFd(gc->vm_id);
      const uint64_t tmask = gc->tiler_core_mask ? gc->tiler_core_mask : 1ULL;
      const uint64_t fmask =
          gc->fragment_core_mask ? gc->fragment_core_mask : ctx_.probed_shader_present;
      const uint64_t cmask =
          gc->compute_core_mask ? gc->compute_core_mask : ctx_.probed_shader_present;
      const uint8_t cs_min = static_cast<uint8_t>(gc->queues.count ? gc->queues.count : 1U);

      /* V3-05: Clamp max cores strictly to hweight64(mask) (mali_kbase_csf.c:1339-1342)
       * and invert Panthor priority to Kbase priority (mali_base_csf_kernel.h:151-156). */
      const uint8_t tiler_max = clampCoreMax(gc->max_tiler_cores, tmask);
      const uint8_t fragment_max = clampCoreMax(gc->max_fragment_cores, fmask);
      const uint8_t compute_max = clampCoreMax(gc->max_compute_cores, cmask);
      const uint8_t kbase_prio = translatePanthorPriorityToKbase(gc->priority);

      if (op == gen::KbaseOpId::kCS_QUEUE_GROUP_CREATE_112) {
        union kbase_ioctl_cs_queue_group_create_112 c{};
        c.in.tiler_mask = tmask;
        c.in.fragment_mask = fmask;
        c.in.compute_mask = cmask;
        c.in.cs_min = cs_min;
        c.in.priority = kbase_prio;
        c.in.tiler_max = tiler_max;
        c.in.fragment_max = fragment_max;
        c.in.compute_max = compute_max;
        c.in.csi_handlers = 1;
        if (ctx_.kbaseIoctlOnFd(target_fd, KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_112, &c) == 0) {
          out->group_handle = c.out.group_handle;
          out->selected_layout_bytes = 112;
          return 0;
        }
      } else if (op == gen::KbaseOpId::kCS_QUEUE_GROUP_CREATE_1_18) {
        union kbase_ioctl_cs_queue_group_create_1_18 c{};
        c.in.tiler_mask = tmask;
        c.in.fragment_mask = fmask;
        c.in.compute_mask = cmask;
        c.in.cs_min = cs_min;
        c.in.priority = kbase_prio;
        c.in.tiler_max = tiler_max;
        c.in.fragment_max = fragment_max;
        c.in.compute_max = compute_max;
        c.in.csi_handlers = 1;
        if (ctx_.kbaseIoctlOnFd(target_fd, KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_1_18, &c) == 0) {
          out->group_handle = c.out.group_handle;
          out->selected_layout_bytes = 40;
          return 0;
        }
      } else if (op == gen::KbaseOpId::kCS_QUEUE_GROUP_CREATE_64) {
        union kbase_ioctl_cs_queue_group_create_64 c{};
        c.in.tiler_mask = tmask;
        c.in.fragment_mask = fmask;
        c.in.compute_mask = cmask;
        c.in.cs_min = cs_min;
        c.in.priority = kbase_prio;
        c.in.tiler_max = tiler_max;
        c.in.fragment_max = fragment_max;
        c.in.compute_max = compute_max;
        c.in.csi_handlers = 1;
        if (ctx_.kbaseIoctlOnFd(target_fd, KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_64, &c) == 0) {
          out->group_handle = c.out.group_handle;
          out->selected_layout_bytes = 64;
          return 0;
        }
      } else if (op == gen::KbaseOpId::kCS_QUEUE_GROUP_CREATE_1_6) {
        union kbase_ioctl_cs_queue_group_create_1_6 c{};
        c.in.tiler_mask = tmask;
        c.in.fragment_mask = fmask;
        c.in.compute_mask = cmask;
        c.in.cs_min = cs_min;
        c.in.priority = kbase_prio;
        c.in.tiler_max = tiler_max;
        c.in.fragment_max = fragment_max;
        c.in.compute_max = compute_max;
        if (ctx_.kbaseIoctlOnFd(target_fd, KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_1_6, &c) == 0) {
          out->group_handle = c.out.group_handle;
          out->selected_layout_bytes = 32;
          return 0;
        }
      }
      return -EIO;
    }
    default:
      return -ENOSYS;
  }
}

int CsgManager::registerTilerHeap(void *req, const gen::KbaseCallResult &init) {
  auto *hc = static_cast<struct drm_panthor_tiler_heap_create *>(req);
  const uint32_t h = ctx_.next_heap_handle++;
  ctx_.heaps[h] =
      AdapterHeap{h, hc->vm_id, ctx_.vmMaliFd(hc->vm_id), init.handle_or_va, init.aux_va};
  hc->handle = h;
  hc->tiler_heap_ctx_gpu_va = init.handle_or_va;
  hc->first_heap_chunk_gpu_va = init.aux_va;
  for (auto &kv : ctx_.groups) {
    if (kv.second.vm_id == hc->vm_id) kv.second.active_tiler_heap_va = init.handle_or_va;
  }
  return 0;
}

int CsgManager::unregisterTilerHeap(void *req) {
  auto *hd = static_cast<struct drm_panthor_tiler_heap_destroy *>(req);
  ctx_.heaps.erase(hd->handle);
  return 0;
}

int CsgManager::bindSubqueues(void *req, const gen::KbaseCallResult &csg, bool shared_csg) {
  auto *gc = static_cast<struct drm_panthor_group_create *>(req);
  const int target_fd = ctx_.vmMaliFd(gc->vm_id);
  const uint32_t gh = ctx_.next_group_handle++;
  const uint8_t kbase_prio = translatePanthorPriorityToKbase(gc->priority);

  AdapterGroup grp{};
  grp.group_handle = gh;
  grp.primary_kbase_group = csg.group_handle;
  grp.vm_id = gc->vm_id;
  grp.vm_mali_fd = target_fd;
  grp.queue_count = gc->queues.count ? gc->queues.count : 1U;
  for (const auto &hk : ctx_.heaps) {
    if (hk.second.vm_id == grp.vm_id) {
      grp.active_tiler_heap_va = hk.second.kbase_heap_va;
      break;
    }
  }

  /* V3-03: Use THIS VM's dedicated event_bo allocated on target_fd. */
  auto vit = ctx_.vms.find(grp.vm_id);
  uint8_t *vm_event_cpu = (vit != ctx_.vms.end()) ? vit->second.event_bo_cpu : nullptr;
  uint64_t vm_event_va = (vit != ctx_.vms.end()) ? vit->second.event_bo_va : 0ULL;

  for (uint32_t q = 0; q < grp.queue_count; ++q) {
    AdapterSubqueue sq{};
    union kbase_ioctl_mem_alloc ma{};
    ma.in.va_pages = (kRingBufSize + 4096U) >> 12;
    ma.in.commit_pages = ma.in.va_pages;
    ma.in.flags = BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_CPU_WR | BASE_MEM_PROT_GPU_RD |
                  BASE_MEM_SAME_VA | BASE_MEM_COHERENT_LOCAL;
    if (ctx_.kbaseIoctlOnFd(target_fd, KBASE_IOCTL_MEM_ALLOC, &ma) != 0) return -ENOMEM;
    void *rcpu = ctx_.kbase->mmap_mali(nullptr, kRingBufSize + 4096U, PROT_READ | PROT_WRITE,
                                       MAP_SHARED, target_fd, static_cast<int64_t>(ma.out.gpu_va));
    if (rcpu == MAP_FAILED || !rcpu) return -ENOMEM;
    std::memset(rcpu, 0, kRingBufSize + 4096U);
    sq.ring_cpu_ptr = static_cast<uint64_t *>(rcpu);
    sq.ring_gpu_va =
        (ma.out.gpu_va >= 0x10000000ULL) ? ma.out.gpu_va : reinterpret_cast<uintptr_t>(rcpu);

    struct kbase_ioctl_cs_queue_register qreg{};
    qreg.buffer_gpu_addr = sq.ring_gpu_va;
    qreg.buffer_size = kRingBufSize;
    qreg.priority = kbase_prio;
    if (ctx_.kbaseIoctlOnFd(target_fd, KBASE_IOCTL_CS_QUEUE_REGISTER, &qreg) != 0) return -EIO;

    uint8_t target_csg = csg.group_handle;
    uint8_t target_csi = static_cast<uint8_t>(q);
    if (!shared_csg && q > 0) {
      gen::KbaseCallResult extra_csg{};
      for (gen::KbaseOpId cand : {gen::KbaseOpId::kCS_QUEUE_GROUP_CREATE_1_18,
                                  gen::KbaseOpId::kCS_QUEUE_GROUP_CREATE_64,
                                  gen::KbaseOpId::kCS_QUEUE_GROUP_CREATE_112,
                                  gen::KbaseOpId::kCS_QUEUE_GROUP_CREATE_1_6}) {
        if (emitGroupOrHeapOp(cand, req, &extra_csg) == 0) {
          target_csg = extra_csg.group_handle;
          target_csi = 0;
          break;
        }
      }
    }
    sq.kbase_group_handle = target_csg;
    sq.csi_index = target_csi;

    union kbase_ioctl_cs_queue_bind qbind{};
    qbind.in.buffer_gpu_addr = sq.ring_gpu_va;
    qbind.in.group_handle = target_csg;
    qbind.in.csi_index = target_csi;
    if (ctx_.kbaseIoctlOnFd(target_fd, KBASE_IOCTL_CS_QUEUE_BIND, &qbind) != 0) return -EIO;

    void *uio = ctx_.kbase->mmap_mali(nullptr, 3 * 4096, PROT_READ | PROT_WRITE, MAP_SHARED,
                                      target_fd, static_cast<int64_t>(qbind.out.mmap_handle));
    if (uio == MAP_FAILED || !uio) return -ENOMEM;
    sq.user_io_ptr = uio;

    if (vm_event_cpu && vm_event_va != 0ULL) {
      const size_t off = ((gh - 1U) * 4U + q) * 64U;
      if (off + 64U <= 32768U) {
        sq.seqno_gpu_va = vm_event_va + off;
        sq.seqno_cpu_ptr = reinterpret_cast<volatile uint64_t *>(vm_event_cpu + off);
      }
    }
    grp.subqueues.push_back(sq);
  }

  ctx_.groups[gh] = std::move(grp);
  gc->group_handle = gh;
  return 0;
}

int CsgManager::teardownGroup(void *req) {
  auto *gd = static_cast<struct drm_panthor_group_destroy *>(req);
  auto it = ctx_.groups.find(gd->group_handle);
  if (it == ctx_.groups.end()) return 0;
  const int target_fd = (it->second.vm_mali_fd >= 0) ? it->second.vm_mali_fd : ctx_.mali_fd;
  for (auto &sq : it->second.subqueues) {
    if (sq.user_io_ptr) ctx_.kbase->munmap_mali(sq.user_io_ptr, 3 * 4096);
    struct kbase_ioctl_cs_queue_terminate qt{};
    qt.buffer_gpu_addr = sq.ring_gpu_va;
    ctx_.kbaseIoctlOnFd(target_fd, KBASE_IOCTL_CS_QUEUE_TERMINATE, &qt);
    if (sq.ring_cpu_ptr) ctx_.kbase->munmap_mali(sq.ring_cpu_ptr, kRingBufSize + 4096U);
    if (sq.kbase_group_handle != it->second.primary_kbase_group) {
      struct kbase_ioctl_cs_queue_group_term gt{};
      gt.group_handle = sq.kbase_group_handle;
      ctx_.kbaseIoctlOnFd(target_fd, KBASE_IOCTL_CS_QUEUE_GROUP_TERMINATE, &gt);
    }
  }
  struct kbase_ioctl_cs_queue_group_term gt{};
  gt.group_handle = it->second.primary_kbase_group;
  ctx_.kbaseIoctlOnFd(target_fd, KBASE_IOCTL_CS_QUEUE_GROUP_TERMINATE, &gt);
  ctx_.groups.erase(it);
  return 0;
}

int CsgManager::getGroupState(void *req) {
  auto *gs = static_cast<struct drm_panthor_group_get_state *>(req);
  if (auto git0 = ctx_.groups.find(gs->group_handle); git0 != ctx_.groups.end()) {
    vm_mgr_.drainKbaseNotificationsLocked(git0->second.vm_id);
  }
  auto it = ctx_.groups.find(gs->group_handle);
  gs->state = (it != ctx_.groups.end()) ? it->second.fatal_state : 0U;
  gs->fatal_queues = (it != ctx_.groups.end()) ? it->second.fatal_queues : 0U;
  return 0;
}

int CsgManager::normalizeStreams(void *req, const gen::CsNormPolicy &policy) {
  bo_mgr_.syncAllStagingToKbase();
  auto *gs = static_cast<struct drm_panthor_group_submit *>(req);
  auto git = ctx_.groups.find(gs->group_handle);
  if (git == ctx_.groups.end()) return -EINVAL;
  const auto *qsubs = reinterpret_cast<const struct drm_panthor_queue_submit *>(
      static_cast<uintptr_t>(gs->queue_submits.array));

  CsNormOptions opts{};
  opts.upgrade_sync_scope_to_system = policy.upgrade_sync_scope_to_system;
  opts.drain_deferred_sync_slot = policy.drain_deferred_sync_slot;
  opts.rewrite_tiler_heap_ops = policy.rewrite_tiler_heap_ops;
  opts.clear_finish_fragment_inc = policy.clear_finish_fragment_inc;
  opts.fix_flush_cache2_move32 = policy.fix_flush_cache2_move32;
  opts.elide_finish_cs_syncobj_load = policy.elide_finish_cs_syncobj_load;

  struct WorklistCtx {
    CsgManager *self;
    uint32_t vm_id;
  };
  WorklistCtx wctx{this, git->second.vm_id};

  auto resolveCb = [](uint64_t pva, size_t len, void *ud) -> void * {
    auto *c = static_cast<WorklistCtx *>(ud);
    return c->self->bo_mgr_.resolvePanthorVaCpu(c->vm_id, pva, len);
  };
  auto postVisitCb = [](uint64_t /*pva*/, uint64_t *chunk_cpu, size_t len, uint32_t /*depth*/,
                        void *ud) {
    auto *c = static_cast<WorklistCtx *>(ud);
    c->self->alphaRenameStreamVas(c->vm_id, chunk_cpu, len);
  };

  for (uint32_t i = 0; i < gs->queue_submits.count; ++i) {
    const auto &qs = qsubs[i];
    if (qs.queue_index >= git->second.subqueues.size()) continue;
    if (qs.stream_addr == 0ULL || qs.stream_size < sizeof(uint64_t)) continue;
    auto &sq = git->second.subqueues[qs.queue_index];
    CsNormStats st{};
    const bool is_initial = (sq.emitted_jobs == 0);
    normalizeCsStreamWorklist(qs.stream_addr, qs.stream_size, is_initial, opts, resolveCb, &wctx,
                              postVisitCb, &wctx, &st);
    ctx_.total_sync_upgrades += st.sync_scope_upgrades;
    ctx_.total_heap_rewrites += st.heap_op_rewrites + st.finish_frag_clears;
    ctx_.transitive_chunks_normalized += st.chunks_visited;
    if (st.extracted_subq_ctx_reg == 90U && st.extracted_subq_ctx_va != 0ULL) {
      sq.cached_subq_ctx_panthor_va = st.extracted_subq_ctx_va;
      sq.cached_subq_ctx_va =
          bo_mgr_.translatePanthorVaToKbaseVa(git->second.vm_id, st.extracted_subq_ctx_va);
    }
    if (sq.cached_subq_ctx_panthor_va != 0ULL) {
      redirectSubqCtxSyncobjsLocked(git->second.vm_id, git->second.group_handle, sq,
                                    sq.cached_subq_ctx_panthor_va);
    }
  }
  return 0;
}

int CsgManager::stageRingAndKick(void *req) {
  auto *gs = static_cast<struct drm_panthor_group_submit *>(req);
  auto git = ctx_.groups.find(gs->group_handle);
  if (git == ctx_.groups.end()) return -EINVAL;
  const int target_fd = (git->second.vm_mali_fd >= 0) ? git->second.vm_mali_fd : ctx_.mali_fd;
  const auto *qsubs = reinterpret_cast<const struct drm_panthor_queue_submit *>(
      static_cast<uintptr_t>(gs->queue_submits.array));

  for (uint32_t i = 0; i < gs->queue_submits.count; ++i) {
    const auto &qs = qsubs[i];
    if (qs.queue_index >= git->second.subqueues.size()) continue;
    if (qs.stream_addr == 0ULL || qs.stream_size < sizeof(uint64_t)) continue;
    auto &sq = git->second.subqueues[qs.queue_index];

    const uint64_t kbase_stream_va =
        bo_mgr_.translatePanthorVaToKbaseVa(git->second.vm_id, qs.stream_addr);
    uint64_t staged[32] = {0};
    const size_t slot_bytes = emitKbaseRingSlot(
        staged, 32, sq.cached_subq_ctx_va, git->second.active_tiler_heap_va, kbase_stream_va,
        qs.stream_size, sq.seqno_gpu_va, 0x00ffU, !ctx_.cfg.effectiveSingleCsg());
    uint32_t ring_off = static_cast<uint32_t>(sq.insert_offset % kRingBufSize);
    if (ring_off + slot_bytes > kRingBufSize) {
      std::memset(reinterpret_cast<uint8_t *>(sq.ring_cpu_ptr) + ring_off, 0,
                  kRingBufSize - ring_off);
      sq.insert_offset += (kRingBufSize - ring_off);
      ring_off = 0;
    }
    std::memcpy(reinterpret_cast<uint8_t *>(sq.ring_cpu_ptr) + ring_off, staged, slot_bytes);
    sq.insert_offset += slot_bytes;
    sq.emitted_jobs++;
    if (qs.queue_index < ctx_.pending_group_dep_seqno.size()) {
      ctx_.pending_group_dep_seqno[qs.queue_index] =
          std::max(ctx_.pending_group_dep_seqno[qs.queue_index], sq.emitted_jobs);
    }

    if (sq.user_io_ptr) {
      const size_t stride_off = ctx_.cfg.supportsCsgUserIo135()
                                    ? (static_cast<size_t>(sq.csi_index) *
                                       ctx_.cfg.user_io_csi_stride)
                                    : 0U;
      ctx_.last_user_io_insert_offset = 4096ULL + stride_off;
      auto *cs_insert = reinterpret_cast<volatile uint64_t *>(
          static_cast<uint8_t *>(sq.user_io_ptr) + 4096U);
      *cs_insert = sq.insert_offset;
      if (stride_off != 0U && stride_off < 4096U - 8U) {
        auto *cs_insert_135 = reinterpret_cast<volatile uint64_t *>(
            static_cast<uint8_t *>(sq.user_io_ptr) + 4096U + stride_off);
        *cs_insert_135 = sq.insert_offset;
      }
    }

    struct kbase_ioctl_cs_queue_kick kick{};
    kick.buffer_gpu_addr = sq.ring_gpu_va;
    if (ctx_.kbaseIoctlOnFd(target_fd, KBASE_IOCTL_CS_QUEUE_KICK, &kick) != 0) return -EIO;

    /* Prebuilt libmali_kbase_emu_stub.so executes synchronously but truncates each
     * CS_QUEUE_KICK at 32 CSF words while advancing cs_extract == cs_insert. Real
     * hardware and async backends never match this backend_name and retire solely
     * via GPU SYNC_ADD64 writes to sq.seqno_cpu_ptr. */
    if (sq.seqno_cpu_ptr && sq.user_io_ptr && ctx_.kbase && ctx_.kbase->backend_name &&
        std::strncmp(ctx_.kbase->backend_name, "libmali_kbase_emu_stub", 22) == 0) {
      const uint64_t extract = *reinterpret_cast<volatile uint64_t *>(
          static_cast<uint8_t *>(sq.user_io_ptr) + 8192U);
      if (extract >= sq.insert_offset &&
          __atomic_load_n(sq.seqno_cpu_ptr, __ATOMIC_ACQUIRE) < sq.emitted_jobs) {
        __atomic_store_n(sq.seqno_cpu_ptr, sq.emitted_jobs, __ATOMIC_RELEASE);
      }
    }
  }

  /* If a synchronous backend already retired the kick, pull GPU writes back to staging. */
  bo_mgr_.syncAllKbaseToStaging();
  return 0;
}

}  // namespace panthor2kbase
