"""Versioned Mali Kbase CSF capability lattice, quirk vectors, and adapter degrees of freedom.

Grounded in:
  - husky_gpu_src/common/include/uapi/gpu/arm/midgard/csf/mali_kbase_csf_ioctl.h (UK 1.0..1.33)
  - v60_repo/docs/CSF-Kernel-ABI-Matrix.md (GS201 r47p0 UK 1.24, Husky r54p1 UK 1.38)
  - legacy_reference_src/src/adapter/mali_kbase_caps.cpp (cap table thresholds)
"""

from __future__ import annotations

from dataclasses import dataclass
from enum import Enum
from typing import Dict, Tuple


class VaStrategy(Enum):
    """Strategy for mapping Panthor explicit GPU VAs onto Kbase."""

    FIXED_VA = "FIXED_VA"
    SAME_VA_MAP_FIXED = "SAME_VA_MAP_FIXED"
    HYBRID_SAME_VA_EXEC_FIXED = "HYBRID_SAME_VA_EXEC_FIXED"
    SHADOW_VA_REWRITE = "SHADOW_VA_REWRITE"


class CsgTopologyPolicy(Enum):
    """How Panthor subqueues within a group map onto Kbase CSGs."""

    SINGLE_SHARED_CSG = "SINGLE_SHARED_CSG"
    SPLIT_CSG_PER_SUBQUEUE = "SPLIT_CSG_PER_SUBQUEUE"
    AUTO_BY_QUIRK = "AUTO_BY_QUIRK"


class SyncobjBackingPolicy(Enum):
    """How drm_syncobj timelines map onto Kbase synchronization primitives."""

    EVENT_BO_SEQNO = "EVENT_BO_SEQNO"
    KCPU_CQS_QUEUE = "KCPU_CQS_QUEUE"


@dataclass(frozen=True)
class KbaseVersion:
    major: int
    minor: int

    def as_u32(self) -> int:
        return (self.major << 16) | self.minor

    def at_least(self, major: int, minor: int) -> bool:
        return (self.major, self.minor) >= (major, minor)

    def __str__(self) -> str:
        return f"{self.major}.{self.minor}"


@dataclass(frozen=True)
class KbaseQuirks:
    """Hardware and kernel-version quirk vector kappa."""

    broken_shared_csg: bool
    non_coherent_l2: bool
    strict_oom_vt_end_check: bool
    forbids_dmabuf_coherent_sys_change: bool
    same_va_munmap_destroys_gpu_va: bool
    requires_deferred_sync_drain: bool


@dataclass(frozen=True)
class AdapterDegreesOfFreedom:
    """Performance and correctness tuning knobs delta exposed by the DSL."""

    va_strategy: VaStrategy = VaStrategy.HYBRID_SAME_VA_EXEC_FIXED
    csg_topology: CsgTopologyPolicy = CsgTopologyPolicy.AUTO_BY_QUIRK
    syncobj_backing: SyncobjBackingPolicy = SyncobjBackingPolicy.EVENT_BO_SEQNO
    enable_grow_on_gpf: bool = True
    enable_shadow_cs_snapshot: bool = True
    enable_breadcrumbs: bool = False
    enable_nop_stream_elision: bool = True


@dataclass(frozen=True)
class KbaseProfile:
    """Concrete parameterized Kbase target profile (v, kappa)."""

    name: str
    ddk_release: str
    soc_example: str
    version: KbaseVersion
    quirks: KbaseQuirks
    group_create_ioctl_sizes: Tuple[int, ...]
    tiler_heap_init_ioctl_size: int
    user_io_csi_stride: int

    @property
    def supports_mem_alloc_ex(self) -> bool:
        return self.version.at_least(1, 9)

    @property
    def supports_fixed_va(self) -> bool:
        return self.version.at_least(1, 9)

    @property
    def supports_read_user_page(self) -> bool:
        return self.version.at_least(1, 13)

    @property
    def supports_tiler_heap_buf_desc_va(self) -> bool:
        return self.version.at_least(1, 14)

    @property
    def supports_csg_user_io_1_35(self) -> bool:
        return self.version.at_least(1, 35)

    @property
    def supports_shared_csg_sync_scope(self) -> bool:
        return self.version.at_least(1, 37)

    def effective_single_csg(self, dof: AdapterDegreesOfFreedom) -> bool:
        if dof.csg_topology == CsgTopologyPolicy.SINGLE_SHARED_CSG:
            return True
        if dof.csg_topology == CsgTopologyPolicy.SPLIT_CSG_PER_SUBQUEUE:
            return False
        return not self.quirks.broken_shared_csg


PROFILES: Dict[str, KbaseProfile] = {
    "csf_v1_6_baseline": KbaseProfile(
        name="csf_v1_6_baseline",
        ddk_release="r38p0",
        soc_example="Early Valhall CSF bringup",
        version=KbaseVersion(1, 6),
        quirks=KbaseQuirks(
            broken_shared_csg=True,
            non_coherent_l2=True,
            strict_oom_vt_end_check=True,
            forbids_dmabuf_coherent_sys_change=False,
            same_va_munmap_destroys_gpu_va=True,
            requires_deferred_sync_drain=True,
        ),
        group_create_ioctl_sizes=(32,),
        tiler_heap_init_ioctl_size=16,
        user_io_csi_stride=0,
    ),
    "mt6878_r44p1_v1_21": KbaseProfile(
        name="mt6878_r44p1_v1_21",
        ddk_release="r44p1",
        soc_example="MediaTek Dimensity 7300 [synthetic profile; bundled .ko is GS201 r47p0 UK 1.24]",
        version=KbaseVersion(1, 21),
        quirks=KbaseQuirks(
            broken_shared_csg=True,
            non_coherent_l2=True,
            strict_oom_vt_end_check=True,
            forbids_dmabuf_coherent_sys_change=False,
            same_va_munmap_destroys_gpu_va=True,
            requires_deferred_sync_drain=True,
        ),
        group_create_ioctl_sizes=(40, 64, 32),
        tiler_heap_init_ioctl_size=24,
        user_io_csi_stride=0,
    ),
    "gs201_r47p0_v1_24": KbaseProfile(
        name="gs201_r47p0_v1_24",
        ddk_release="r47p0-01eac0",
        soc_example="Google Pixel 7 (Tensor G2, Mali-G710 MC7)",
        version=KbaseVersion(1, 24),
        quirks=KbaseQuirks(
            broken_shared_csg=False,
            non_coherent_l2=False,
            strict_oom_vt_end_check=True,
            forbids_dmabuf_coherent_sys_change=True,
            same_va_munmap_destroys_gpu_va=True,
            requires_deferred_sync_drain=True,
        ),
        group_create_ioctl_sizes=(40, 64, 112, 32),
        tiler_heap_init_ioctl_size=24,
        user_io_csi_stride=0,
    ),
    "husky_r54p1_v1_38": KbaseProfile(
        name="husky_r54p1_v1_38",
        ddk_release="r54p1-11eac0",
        soc_example="Google Pixel 8 Pro (Tensor G3, Mali-G715 MC7; headers UK 1.33, lifted .ko UK 1.38)",
        version=KbaseVersion(1, 38),
        quirks=KbaseQuirks(
            broken_shared_csg=False,
            non_coherent_l2=False,
            strict_oom_vt_end_check=True,
            forbids_dmabuf_coherent_sys_change=True,
            same_va_munmap_destroys_gpu_va=True,
            requires_deferred_sync_drain=True,
        ),
        group_create_ioctl_sizes=(40, 64, 112, 32),
        tiler_heap_init_ioctl_size=24,
        user_io_csi_stride=0x10,
    ),
}
