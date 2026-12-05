#pragma once

#include <cstdint>

namespace panthor2kbase {

enum class VaStrategy : uint32_t {
  kFixedVa = 0,
  kSameVaMapFixed = 1,
  kShadowVaRewrite = 2,
  kHybridSameVaExecFixed = 3,
};

enum class CsgTopologyPolicy : uint32_t {
  kSingleSharedCsg = 0,
  kSplitCsgPerSubqueue = 1,
  kAutoByQuirk = 2,
};

enum class SyncobjBackingPolicy : uint32_t {
  kEventBoSeqno = 0,
  kKcpuCqsQueue = 1,
};

struct KbaseVersion {
  uint16_t major = 1;
  uint16_t minor = 38;

  constexpr bool atLeast(uint16_t req_major, uint16_t req_minor) const {
    return (major > req_major) || (major == req_major && minor >= req_minor);
  }
};

struct KbaseQuirks {
  bool broken_shared_csg = false;
  bool non_coherent_l2 = false;
  bool strict_oom_vt_end_check = true;
  bool forbids_dmabuf_coherent_sys_change = true;
  bool same_va_munmap_destroys_gpu_va = true;
  bool requires_deferred_sync_drain = true;
};

struct AdapterDegreesOfFreedom {
  VaStrategy va_strategy = VaStrategy::kHybridSameVaExecFixed;
  CsgTopologyPolicy csg_topology = CsgTopologyPolicy::kAutoByQuirk;
  SyncobjBackingPolicy syncobj_backing = SyncobjBackingPolicy::kEventBoSeqno;
  bool enable_grow_on_gpf = true;
  bool enable_shadow_cs_snapshot = true;
  bool enable_breadcrumbs = false;
  bool enable_nop_stream_elision = true;
};

struct TargetConfig {
  const char *profile_name = "husky_r54p1_v1_38";
  KbaseVersion version{};
  KbaseQuirks quirks{};
  AdapterDegreesOfFreedom dof{};
  uint32_t user_io_csi_stride = 0x10;

  constexpr bool supportsMemAllocEx() const { return version.atLeast(1, 9); }
  constexpr bool supportsFixedVa() const { return version.atLeast(1, 9); }
  constexpr bool supportsReadUserPage() const { return version.atLeast(1, 13); }
  constexpr bool supportsTilerHeapBufDescVa() const { return version.atLeast(1, 14); }
  constexpr bool supportsCsgUserIo135() const { return version.atLeast(1, 35); }
  constexpr bool supportsSharedCsgSyncScope() const { return version.atLeast(1, 37); }

  constexpr bool effectiveSingleCsg() const {
    if (dof.csg_topology == CsgTopologyPolicy::kSingleSharedCsg) return true;
    if (dof.csg_topology == CsgTopologyPolicy::kSplitCsgPerSubqueue) return false;
    return !quirks.broken_shared_csg;
  }
};

}  // namespace panthor2kbase
