"""Complete Panthor DRM UAPI configuration space.

Grounded in:
  - panthor-drm-next/include/uapi/drm/panthor_drm.h (driver v1.9)
  - panthor-drm-next/drivers/gpu/drm/panthor/panthor_drv.c:1647-1668
"""

from __future__ import annotations

from dataclasses import dataclass
from typing import Dict, Tuple


@dataclass(frozen=True)
class IoctlSpec:
    name: str
    nr: int
    direction: str
    in_fields: Tuple[str, ...]
    out_fields: Tuple[str, ...]
    kernel_handler: str
    kernel_source: str


PANTHOR_IOCTLS: Dict[str, IoctlSpec] = {
    "DEV_QUERY": IoctlSpec(
        name="DRM_IOCTL_PANTHOR_DEV_QUERY",
        nr=0x00,
        direction="IOWR",
        in_fields=("type", "size", "pointer"),
        out_fields=("size", "user_buf[pointer]"),
        kernel_handler="panthor_ioctl_dev_query",
        kernel_source="panthor_drv.c:949",
    ),
    "VM_CREATE": IoctlSpec(
        name="DRM_IOCTL_PANTHOR_VM_CREATE",
        nr=0x01,
        direction="IOWR",
        in_fields=("flags", "user_va_range"),
        out_fields=("id", "user_va_range"),
        kernel_handler="panthor_ioctl_vm_create",
        kernel_source="panthor_drv.c:1009",
    ),
    "VM_DESTROY": IoctlSpec(
        name="DRM_IOCTL_PANTHOR_VM_DESTROY",
        nr=0x02,
        direction="IOWR",
        in_fields=("id",),
        out_fields=(),
        kernel_handler="panthor_ioctl_vm_destroy",
        kernel_source="panthor_drv.c:1032",
    ),
    "VM_BIND": IoctlSpec(
        name="DRM_IOCTL_PANTHOR_VM_BIND",
        nr=0x03,
        direction="IOWR",
        in_fields=("vm_id", "flags", "ops[op_flags,bo_handle,bo_offset,va,size,syncs]"),
        out_fields=(),
        kernel_handler="panthor_ioctl_vm_bind",
        kernel_source="panthor_drv.c:1168",
    ),
    "VM_GET_STATE": IoctlSpec(
        name="DRM_IOCTL_PANTHOR_VM_GET_STATE",
        nr=0x04,
        direction="IOWR",
        in_fields=("vm_id",),
        out_fields=("state",),
        kernel_handler="panthor_ioctl_vm_get_state",
        kernel_source="panthor_drv.c:1196",
    ),
    "BO_CREATE": IoctlSpec(
        name="DRM_IOCTL_PANTHOR_BO_CREATE",
        nr=0x05,
        direction="IOWR",
        in_fields=("size", "flags", "exclusive_vm_id"),
        out_fields=("size", "handle"),
        kernel_handler="panthor_ioctl_bo_create",
        kernel_source="panthor_drv.c:1221",
    ),
    "BO_MMAP_OFFSET": IoctlSpec(
        name="DRM_IOCTL_PANTHOR_BO_MMAP_OFFSET",
        nr=0x06,
        direction="IOWR",
        in_fields=("handle",),
        out_fields=("offset",),
        kernel_handler="panthor_ioctl_bo_mmap_offset",
        kernel_source="panthor_drv.c:1254",
    ),
    "GROUP_CREATE": IoctlSpec(
        name="DRM_IOCTL_PANTHOR_GROUP_CREATE",
        nr=0x07,
        direction="IOWR",
        in_fields=(
            "queues[priority,ringbuf_size]",
            "max_compute_cores",
            "max_fragment_cores",
            "max_tiler_cores",
            "priority",
            "compute_core_mask",
            "fragment_core_mask",
            "tiler_core_mask",
            "vm_id",
        ),
        out_fields=("group_handle",),
        kernel_handler="panthor_ioctl_group_create",
        kernel_source="panthor_drv.c:1303",
    ),
    "GROUP_DESTROY": IoctlSpec(
        name="DRM_IOCTL_PANTHOR_GROUP_DESTROY",
        nr=0x08,
        direction="IOWR",
        in_fields=("group_handle",),
        out_fields=(),
        kernel_handler="panthor_ioctl_group_destroy",
        kernel_source="panthor_drv.c:1346",
    ),
    "GROUP_SUBMIT": IoctlSpec(
        name="DRM_IOCTL_PANTHOR_GROUP_SUBMIT",
        nr=0x09,
        direction="IOWR",
        in_fields=("group_handle", "queue_submits[queue_index,stream_size,stream_addr,latest_flush,syncs]"),
        out_fields=(),
        kernel_handler="panthor_ioctl_group_submit",
        kernel_source="panthor_drv.c:1427",
    ),
    "GROUP_GET_STATE": IoctlSpec(
        name="DRM_IOCTL_PANTHOR_GROUP_GET_STATE",
        nr=0x0A,
        direction="IOWR",
        in_fields=("group_handle",),
        out_fields=("state", "fatal_queues"),
        kernel_handler="panthor_ioctl_group_get_state",
        kernel_source="panthor_drv.c:1497",
    ),
    "TILER_HEAP_CREATE": IoctlSpec(
        name="DRM_IOCTL_PANTHOR_TILER_HEAP_CREATE",
        nr=0x0B,
        direction="IOWR",
        in_fields=("vm_id", "initial_chunk_count", "chunk_size", "max_chunks", "target_in_flight"),
        out_fields=("handle", "tiler_heap_ctx_gpu_va", "first_heap_chunk_gpu_va"),
        kernel_handler="panthor_ioctl_tiler_heap_create",
        kernel_source="panthor_drv.c:1525",
    ),
    "TILER_HEAP_DESTROY": IoctlSpec(
        name="DRM_IOCTL_PANTHOR_TILER_HEAP_DESTROY",
        nr=0x0C,
        direction="IOWR",
        in_fields=("handle",),
        out_fields=(),
        kernel_handler="panthor_ioctl_tiler_heap_destroy",
        kernel_source="panthor_drv.c:1553",
    ),
    "BO_SET_LABEL": IoctlSpec(
        name="DRM_IOCTL_PANTHOR_BO_SET_LABEL",
        nr=0x0D,
        direction="IOWR",
        in_fields=("handle", "label"),
        out_fields=(),
        kernel_handler="panthor_ioctl_bo_set_label",
        kernel_source="panthor_drv.c:1572",
    ),
    "SET_USER_MMIO_OFFSET": IoctlSpec(
        name="DRM_IOCTL_PANTHOR_SET_USER_MMIO_OFFSET",
        nr=0x0E,
        direction="IOWR",
        in_fields=("offset",),
        out_fields=(),
        kernel_handler="panthor_ioctl_set_user_mmio_offset",
        kernel_source="panthor_drv.c:1596",
    ),
    "BO_SYNC": IoctlSpec(
        name="DRM_IOCTL_PANTHOR_BO_SYNC",
        nr=0x0F,
        direction="IOWR",
        in_fields=("ops[type,handle,offset,size]",),
        out_fields=(),
        kernel_handler="panthor_ioctl_bo_sync",
        kernel_source="panthor_drv.c:1615",
    ),
    "BO_QUERY_INFO": IoctlSpec(
        name="DRM_IOCTL_PANTHOR_BO_QUERY_INFO",
        nr=0x10,
        direction="IOWR",
        in_fields=("handle",),
        out_fields=("extra_flags",),
        kernel_handler="panthor_ioctl_bo_query_info",
        kernel_source="panthor_drv.c:1636",
    ),
}
