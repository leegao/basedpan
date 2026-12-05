"""Versioned Mali Kbase CSF UAPI configuration space.

Grounded in:
  - husky_gpu_src/common/include/uapi/gpu/arm/midgard/mali_kbase_ioctl.h
  - husky_gpu_src/common/include/uapi/gpu/arm/midgard/csf/mali_kbase_csf_ioctl.h
  - v60_repo/docs/CSF-Kernel-ABI-Matrix.md
"""

from __future__ import annotations

from dataclasses import dataclass
from typing import Dict, Tuple


@dataclass(frozen=True)
class KbaseIoctlSpec:
    name: str
    nr: int
    size_bytes: int
    min_version: Tuple[int, int]
    direction: str
    kernel_handler: str


KBASE_IOCTLS: Dict[str, KbaseIoctlSpec] = {
    "VERSION_CHECK": KbaseIoctlSpec("KBASE_IOCTL_VERSION_CHECK", 52, 4, (1, 0), "IOWR", "kbase_api_handshake"),
    "SET_FLAGS": KbaseIoctlSpec("KBASE_IOCTL_SET_FLAGS", 1, 4, (1, 0), "IOW", "kbase_api_set_flags"),
    "GET_GPUPROPS": KbaseIoctlSpec("KBASE_IOCTL_GET_GPUPROPS", 3, 16, (1, 0), "IOW", "kbase_api_get_gpuprops"),
    "MEM_ALLOC": KbaseIoctlSpec("KBASE_IOCTL_MEM_ALLOC", 5, 48, (1, 0), "IOWR", "kbase_api_mem_alloc"),
    "MEM_ALLOC_EX": KbaseIoctlSpec("KBASE_IOCTL_MEM_ALLOC_EX", 59, 64, (1, 9), "IOWR", "kbase_api_mem_alloc_ex"),
    "MEM_QUERY": KbaseIoctlSpec("KBASE_IOCTL_MEM_QUERY", 6, 24, (1, 0), "IOWR", "kbase_api_mem_query"),
    "MEM_FREE": KbaseIoctlSpec("KBASE_IOCTL_MEM_FREE", 7, 8, (1, 0), "IOW", "kbase_api_mem_free"),
    "MEM_SYNC": KbaseIoctlSpec("KBASE_IOCTL_MEM_SYNC", 15, 32, (1, 0), "IOW", "kbase_api_mem_sync"),
    "MEM_COMMIT": KbaseIoctlSpec("KBASE_IOCTL_MEM_COMMIT", 20, 16, (1, 0), "IOW", "kbase_api_mem_commit"),
    "MEM_ALIAS": KbaseIoctlSpec("KBASE_IOCTL_MEM_ALIAS", 21, 32, (1, 0), "IOWR", "kbase_api_mem_alias"),
    "MEM_IMPORT": KbaseIoctlSpec("KBASE_IOCTL_MEM_IMPORT", 22, 32, (1, 0), "IOWR", "kbase_api_mem_import"),
    "MEM_FLAGS_CHANGE": KbaseIoctlSpec("KBASE_IOCTL_MEM_FLAGS_CHANGE", 23, 24, (1, 0), "IOW", "kbase_api_mem_flags_change"),
    "MEM_EXEC_INIT": KbaseIoctlSpec("KBASE_IOCTL_MEM_EXEC_INIT", 38, 8, (1, 0), "IOW", "kbase_api_mem_exec_init"),
    "GET_CPU_GPU_TIMEINFO": KbaseIoctlSpec("KBASE_IOCTL_GET_CPU_GPU_TIMEINFO", 50, 32, (1, 0), "IOWR", "kbase_api_get_cpu_gpu_timeinfo"),
    "CONTEXT_PRIORITY_CHECK": KbaseIoctlSpec("KBASE_IOCTL_CONTEXT_PRIORITY_CHECK", 54, 4, (1, 1), "IOWR", "kbase_api_context_priority_check"),
    "CS_QUEUE_REGISTER": KbaseIoctlSpec("KBASE_IOCTL_CS_QUEUE_REGISTER", 36, 16, (1, 0), "IOW", "kbase_csf_queue_register"),
    "CS_QUEUE_REGISTER_EX": KbaseIoctlSpec("KBASE_IOCTL_CS_QUEUE_REGISTER_EX", 40, 40, (1, 5), "IOW", "kbase_csf_queue_register_ex"),
    "CS_QUEUE_KICK": KbaseIoctlSpec("KBASE_IOCTL_CS_QUEUE_KICK", 37, 8, (1, 0), "IOW", "kbase_csf_queue_kick"),
    "CS_QUEUE_BIND": KbaseIoctlSpec("KBASE_IOCTL_CS_QUEUE_BIND", 39, 16, (1, 0), "IOWR", "kbase_csf_queue_bind"),
    "CS_QUEUE_TERMINATE": KbaseIoctlSpec("KBASE_IOCTL_CS_QUEUE_TERMINATE", 41, 8, (1, 0), "IOW", "kbase_csf_queue_terminate"),
    "CS_QUEUE_GROUP_CREATE_1_6": KbaseIoctlSpec("KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_1_6", 42, 32, (1, 0), "IOWR", "kbasep_cs_queue_group_create_1_6"),
    "CS_QUEUE_GROUP_CREATE_1_18": KbaseIoctlSpec("KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_1_18", 58, 40, (1, 18), "IOWR", "kbasep_cs_queue_group_create_1_18"),
    "CS_QUEUE_GROUP_CREATE_64": KbaseIoctlSpec("KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_64", 58, 64, (1, 19), "IOWR", "kbase_csf_queue_group_create"),
    "CS_QUEUE_GROUP_CREATE_112": KbaseIoctlSpec("KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_112", 58, 112, (1, 22), "IOWR", "kbase_csf_queue_group_create"),
    "CS_QUEUE_GROUP_TERMINATE": KbaseIoctlSpec("KBASE_IOCTL_CS_QUEUE_GROUP_TERMINATE", 43, 8, (1, 0), "IOW", "kbase_csf_queue_group_terminate"),
    "CS_EVENT_SIGNAL": KbaseIoctlSpec("KBASE_IOCTL_CS_EVENT_SIGNAL", 44, 0, (1, 0), "IO", "kbase_csf_event_signal"),
    "KCPU_QUEUE_CREATE": KbaseIoctlSpec("KBASE_IOCTL_KCPU_QUEUE_CREATE", 45, 1, (1, 0), "IOR", "kbase_csf_kcpu_queue_new"),
    "KCPU_QUEUE_DELETE": KbaseIoctlSpec("KBASE_IOCTL_KCPU_QUEUE_DELETE", 46, 1, (1, 0), "IOW", "kbase_csf_kcpu_queue_delete"),
    "KCPU_QUEUE_ENQUEUE": KbaseIoctlSpec("KBASE_IOCTL_KCPU_QUEUE_ENQUEUE", 47, 16, (1, 0), "IOW", "kbase_csf_kcpu_queue_enqueue"),
    "CS_TILER_HEAP_INIT_1_13": KbaseIoctlSpec("KBASE_IOCTL_CS_TILER_HEAP_INIT_1_13", 48, 16, (1, 0), "IOWR", "kbasep_cs_tiler_heap_init_1_13"),
    "CS_TILER_HEAP_INIT": KbaseIoctlSpec("KBASE_IOCTL_CS_TILER_HEAP_INIT", 48, 24, (1, 14), "IOWR", "kbase_csf_tiler_heap_init"),
    "CS_TILER_HEAP_TERM": KbaseIoctlSpec("KBASE_IOCTL_CS_TILER_HEAP_TERM", 49, 8, (1, 0), "IOW", "kbase_csf_tiler_heap_term"),
    "CS_GET_GLB_IFACE": KbaseIoctlSpec("KBASE_IOCTL_CS_GET_GLB_IFACE", 51, 24, (1, 0), "IOWR", "kbase_csf_get_glb_iface"),
    "READ_USER_PAGE": KbaseIoctlSpec("KBASE_IOCTL_READ_USER_PAGE", 60, 8, (1, 13), "IOWR", "kbase_ioctl_read_user_page"),
}
