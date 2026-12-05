#include "syncobj_scheduler.h"

#include <drm.h>
#include <sys/eventfd.h>
#include <time.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <climits>

#include "bo_manager.h"

namespace panthor2kbase {

namespace {

int64_t monotonicNowNs() {
  struct timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + static_cast<int64_t>(ts.tv_nsec);
}

}  // namespace

bool SyncobjScheduler::isSyncobjReadyLocked(const AdapterSyncobj &so,
                                            uint64_t needed_point) const {
  if (so.value < needed_point) return false;
  if (so.dep_group != 0U && !so.dep_subq_seqno.empty()) {
    auto git = ctx_.groups.find(so.dep_group);
    if (git != ctx_.groups.end()) {
      for (size_t q = 0; q < std::min(so.dep_subq_seqno.size(), git->second.subqueues.size());
           ++q) {
        const auto &sq = git->second.subqueues[q];
        if (sq.seqno_cpu_ptr && so.dep_subq_seqno[q] > 0ULL) {
          /* V3-02: Gate strictly on GPU-written event_bo seqno without short-circuiting
           * on sq.emitted_jobs. */
          const uint64_t retired = __atomic_load_n(sq.seqno_cpu_ptr, __ATOMIC_ACQUIRE);
          if (retired < so.dep_subq_seqno[q]) {
            return false;
          }
        }
      }
    }
  }
  return true;
}

int SyncobjScheduler::handleSyncobjIoctl(unsigned int nr, void *arg,
                                         std::unique_lock<std::mutex> &lk) {
  if (nr == 0xbfU) { /* DRM_IOCTL_SYNCOBJ_CREATE */
    auto *sc = static_cast<struct drm_syncobj_create *>(arg);
    const uint32_t h = ctx_.next_syncobj_handle++;
    const uint64_t init_v = (sc->flags & DRM_SYNCOBJ_CREATE_SIGNALED) ? 1ULL : 0ULL;
    ctx_.syncobjs[h] = AdapterSyncobj{h, init_v, init_v, 0U, {}};
    sc->handle = h;
    return 0;
  }
  if (nr == 0xc0U) { /* DRM_IOCTL_SYNCOBJ_DESTROY */
    auto *sd = static_cast<struct drm_syncobj_destroy *>(arg);
    ctx_.syncobjs.erase(sd->handle);
    return 0;
  }
  if (nr == 0xc1U) { /* DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD */
    auto *sa = static_cast<struct drm_syncobj_handle *>(arg);
    auto sit = ctx_.syncobjs.find(sa->handle);
    const unsigned int init_cnt =
        (sit != ctx_.syncobjs.end() && isSyncobjReadyLocked(sit->second, 1ULL)) ? 1U : 0U;
    sa->fd = ::eventfd(init_cnt, EFD_NONBLOCK | EFD_CLOEXEC);
    return (sa->fd >= 0) ? 0 : -1;
  }
  if (nr == 0xc2U) { /* DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE */
    auto *sa = static_cast<struct drm_syncobj_handle *>(arg);
    if (auto sit = ctx_.syncobjs.find(sa->handle); sit != ctx_.syncobjs.end()) {
      sit->second.value = std::max<uint64_t>(sit->second.value, 1ULL);
      sit->second.submitted = std::max<uint64_t>(sit->second.submitted, 1ULL);
      ctx_.sync_cv.notify_all();
    }
    return 0;
  }
  if (nr == 0xc3U || nr == 0xcaU) { /* SYNCOBJ_WAIT / TIMELINE_WAIT (V3-02) */
    const bool is_timeline = (nr == 0xcaU);
    uint32_t count = 0;
    uint32_t flags = 0;
    int64_t timeout_nsec = 0;
    const uint32_t *handles = nullptr;
    const uint64_t *points = nullptr;
    uint32_t *first_signaled_out = nullptr;
    if (is_timeline) {
      auto *tw = static_cast<struct drm_syncobj_timeline_wait *>(arg);
      count = tw->count_handles;
      flags = tw->flags;
      timeout_nsec = tw->timeout_nsec;
      handles = reinterpret_cast<const uint32_t *>(static_cast<uintptr_t>(tw->handles));
      points = reinterpret_cast<const uint64_t *>(static_cast<uintptr_t>(tw->points));
      first_signaled_out = &tw->first_signaled;
    } else {
      auto *sw = static_cast<struct drm_syncobj_wait *>(arg);
      count = sw->count_handles;
      flags = sw->flags;
      timeout_nsec = sw->timeout_nsec;
      handles = reinterpret_cast<const uint32_t *>(static_cast<uintptr_t>(sw->handles));
      first_signaled_out = &sw->first_signaled;
    }
    const bool wait_all = (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) != 0U;
    uint32_t first_idx = 0U;
    auto checkReady = [&]() -> bool {
      if (count == 0U) return true;
      for (uint32_t i = 0; i < count; ++i) {
        auto sit = ctx_.syncobjs.find(handles[i]);
        const uint64_t need = (is_timeline && points && points[i]) ? points[i] : 1ULL;
        const bool ok =
            (sit != ctx_.syncobjs.end() && isSyncobjReadyLocked(sit->second, need));
        if (wait_all && !ok) return false;
        if (!wait_all && ok) {
          first_idx = i;
          return true;
        }
      }
      return wait_all;
    };

    if (!checkReady()) {
      const bool infinite = (timeout_nsec == INT64_MAX);
      int64_t now_ns = monotonicNowNs();
      if (!infinite && (timeout_nsec <= 0 || timeout_nsec <= now_ns)) {
        errno = ETIME;
        return -1;
      }
      while (!checkReady()) {
        now_ns = monotonicNowNs();
        if (!infinite && now_ns >= timeout_nsec) {
          errno = ETIME;
          return -1;
        }
        int64_t slice_us = 500;
        if (!infinite) {
          int64_t rem_us = (timeout_nsec - now_ns + 999LL) / 1000LL;
          if (rem_us < slice_us) slice_us = std::max<int64_t>(1, rem_us);
        }
        ctx_.sync_cv.wait_for(lk, std::chrono::microseconds(slice_us), checkReady);
      }
    }

    /* V3-06: Pull GPU-written pages into any pre-bind-mmapped staging BOs on retirement. */
    bo_mgr_.syncAllKbaseToStaging();
    if (first_signaled_out) *first_signaled_out = first_idx;
    return 0;
  }
  if (nr == 0xc4U) { /* DRM_IOCTL_SYNCOBJ_RESET */
    auto *sa = static_cast<struct drm_syncobj_array *>(arg);
    const auto *handles = reinterpret_cast<const uint32_t *>(static_cast<uintptr_t>(sa->handles));
    for (uint32_t i = 0; i < sa->count_handles; ++i) {
      if (auto sit = ctx_.syncobjs.find(handles[i]); sit != ctx_.syncobjs.end()) {
        sit->second.value = 0ULL;
        sit->second.submitted = 0ULL;
        sit->second.dep_subq_seqno.clear();
      }
    }
    return 0;
  }
  if (nr == 0xc5U) { /* DRM_IOCTL_SYNCOBJ_SIGNAL */
    auto *sa = static_cast<struct drm_syncobj_array *>(arg);
    const auto *handles = reinterpret_cast<const uint32_t *>(static_cast<uintptr_t>(sa->handles));
    for (uint32_t i = 0; i < sa->count_handles; ++i) {
      if (auto sit = ctx_.syncobjs.find(handles[i]); sit != ctx_.syncobjs.end()) {
        sit->second.value = 1ULL;
        sit->second.submitted = 1ULL;
      }
    }
    ctx_.sync_cv.notify_all();
    return 0;
  }
  if (nr == 0xcbU) { /* DRM_IOCTL_SYNCOBJ_QUERY */
    auto *ta = static_cast<struct drm_syncobj_timeline_array *>(arg);
    const auto *handles = reinterpret_cast<const uint32_t *>(static_cast<uintptr_t>(ta->handles));
    auto *points = reinterpret_cast<uint64_t *>(static_cast<uintptr_t>(ta->points));
    const bool last_sub = (ta->flags & DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED) != 0U;
    for (uint32_t i = 0; i < ta->count_handles; ++i) {
      auto it = ctx_.syncobjs.find(handles[i]);
      if (it == ctx_.syncobjs.end()) {
        points[i] = 0ULL;
      } else if (last_sub) {
        points[i] = it->second.submitted;
      } else {
        points[i] = isSyncobjReadyLocked(it->second, it->second.value) ? it->second.value : 0ULL;
      }
    }
    return 0;
  }
  if (nr == 0xccU) { /* DRM_IOCTL_SYNCOBJ_TRANSFER */
    auto *tr = static_cast<struct drm_syncobj_transfer *>(arg);
    auto sit = ctx_.syncobjs.find(tr->src_handle);
    auto dit = ctx_.syncobjs.find(tr->dst_handle);
    if (dit != ctx_.syncobjs.end()) {
      uint64_t v = tr->dst_point
                       ? tr->dst_point
                       : ((sit != ctx_.syncobjs.end()) ? sit->second.value : 0ULL);
      dit->second.value = std::max(dit->second.value, v);
      dit->second.submitted = std::max(dit->second.submitted, v);
      if (sit != ctx_.syncobjs.end()) {
        dit->second.dep_group = sit->second.dep_group;
        dit->second.dep_subq_seqno = sit->second.dep_subq_seqno;
      }
      ctx_.sync_cv.notify_all();
    }
    return 0;
  }
  if (nr == 0xcdU) { /* DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL */
    auto *ta = static_cast<struct drm_syncobj_timeline_array *>(arg);
    const auto *handles = reinterpret_cast<const uint32_t *>(static_cast<uintptr_t>(ta->handles));
    const auto *points = reinterpret_cast<const uint64_t *>(static_cast<uintptr_t>(ta->points));
    for (uint32_t i = 0; i < ta->count_handles; ++i) {
      if (auto sit = ctx_.syncobjs.find(handles[i]); sit != ctx_.syncobjs.end()) {
        sit->second.value = std::max(sit->second.value, points[i]);
        sit->second.submitted = std::max(sit->second.submitted, points[i]);
      }
    }
    ctx_.sync_cv.notify_all();
    return 0;
  }
  return -ENOSYS;
}

int SyncobjScheduler::prescanWaits(void *req) {
  auto *gs = static_cast<struct drm_panthor_group_submit *>(req);
  auto git = ctx_.groups.find(gs->group_handle);
  if (git == ctx_.groups.end()) return -EINVAL;
  ctx_.pending_dep_group_handle = gs->group_handle;
  ctx_.pending_group_dep_seqno.assign(git->second.subqueues.size(), 0ULL);
  for (size_t q = 0; q < git->second.subqueues.size(); ++q) {
    ctx_.pending_group_dep_seqno[q] = git->second.subqueues[q].emitted_jobs;
  }
  const auto *qsubs = reinterpret_cast<const struct drm_panthor_queue_submit *>(
      static_cast<uintptr_t>(gs->queue_submits.array));
  for (uint32_t i = 0; i < gs->queue_submits.count; ++i) {
    const auto *sops = reinterpret_cast<const struct drm_panthor_sync_op *>(
        static_cast<uintptr_t>(qsubs[i].syncs.array));
    for (uint32_t s = 0; s < qsubs[i].syncs.count; ++s) {
      if ((sops[s].flags & DRM_PANTHOR_SYNC_OP_SIGNAL) == 0U) {
        if (auto sit = ctx_.syncobjs.find(sops[s].handle);
            sit != ctx_.syncobjs.end() && sit->second.dep_group == gs->group_handle) {
          for (size_t q = 0; q < std::min(ctx_.pending_group_dep_seqno.size(),
                                          sit->second.dep_subq_seqno.size());
               ++q) {
            ctx_.pending_group_dep_seqno[q] =
                std::max(ctx_.pending_group_dep_seqno[q], sit->second.dep_subq_seqno[q]);
          }
        }
      }
    }
  }
  return 0;
}

int SyncobjScheduler::propagateSignals(void *req) {
  auto *gs = static_cast<struct drm_panthor_group_submit *>(req);
  const auto *qsubs = reinterpret_cast<const struct drm_panthor_queue_submit *>(
      static_cast<uintptr_t>(gs->queue_submits.array));
  for (uint32_t i = 0; i < gs->queue_submits.count; ++i) {
    const auto *sops = reinterpret_cast<const struct drm_panthor_sync_op *>(
        static_cast<uintptr_t>(qsubs[i].syncs.array));
    for (uint32_t s = 0; s < qsubs[i].syncs.count; ++s) {
      if (sops[s].flags & DRM_PANTHOR_SYNC_OP_SIGNAL) {
        if (auto sit = ctx_.syncobjs.find(sops[s].handle); sit != ctx_.syncobjs.end()) {
          uint64_t tv = sops[s].timeline_value ? sops[s].timeline_value : 1ULL;
          sit->second.value = std::max(sit->second.value, tv);
          sit->second.submitted = std::max(sit->second.submitted, tv);
          sit->second.dep_group = ctx_.pending_dep_group_handle;
          sit->second.dep_subq_seqno = ctx_.pending_group_dep_seqno;
        }
      }
    }
  }
  ctx_.sync_cv.notify_all();
  return 0;
}

}  // namespace panthor2kbase
