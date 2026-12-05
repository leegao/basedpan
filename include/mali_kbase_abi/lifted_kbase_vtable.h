/*
 * SPDX-License-Identifier: MIT
 *
 * Canonical per-.ko lifted function vtable and registry (pure C11 / C++20).
 * Replaces hardcoded single-profile lifted_husky_r54p1_* calls in
 * stub_ioctl_router.cpp so any lifted mali_kbase.ko profile registers its
 * entrypoints once and is dispatched uniformly by profile_name.
 */
#ifndef LIFTED_KBASE_VTABLE_H
#define LIFTED_KBASE_VTABLE_H

#include "lifted_kbase_cpu.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef int64_t (*LiftedKoEntryFn)(LiftedKbaseCPU *cpu);

typedef struct LiftedKbaseKoVtable {
    const char *profile_name;
    LiftedKoEntryFn kbase_check_flags;
    LiftedKoEntryFn kbase_check_alloc_flags;
    LiftedKoEntryFn kbase_check_alloc_sizes;
    LiftedKoEntryFn kbase_gpuprops_parse_gpu_id;
    LiftedKoEntryFn kbase_gpuprops_populate_user_buffer;
    LiftedKoEntryFn kbase_api_mem_alloc;
    LiftedKoEntryFn kbase_api_mem_alloc_ex;
    LiftedKoEntryFn kbase_api_get_cpu_gpu_timeinfo;
    LiftedKoEntryFn kbase_ioctl_cs_get_glb_iface;
    LiftedKoEntryFn kbase_csf_queue_register;
    LiftedKoEntryFn kbase_csf_queue_register_ex;
    LiftedKoEntryFn kbase_csf_queue_bind;
    LiftedKoEntryFn kbase_csf_queue_kick;
    LiftedKoEntryFn kbase_csf_queue_terminate;
    LiftedKoEntryFn kbasep_cs_queue_group_create_1_6;
    LiftedKoEntryFn kbasep_cs_queue_group_create_1_18;
    LiftedKoEntryFn kbase_csf_queue_group_terminate;
    LiftedKoEntryFn kbasep_cs_tiler_heap_init;
    LiftedKoEntryFn kbasep_cs_tiler_heap_init_1_13;
    LiftedKoEntryFn kbase_ioctl;
} LiftedKbaseKoVtable;

/* Registers or updates a per-.ko vtable keyed by vt->profile_name. Returns 0 on success, -1 on error/full. */
int lifted_kbase_register_ko_vtable(const LiftedKbaseKoVtable *vt);

/* Looks up a registered vtable by profile_name (e.g. "husky_r54p1", "mt6878_r44p1"). Returns NULL if absent. */
const LiftedKbaseKoVtable *lifted_kbase_find_ko_vtable(const char *profile_name);

#ifdef __cplusplus
}
#endif

#endif /* LIFTED_KBASE_VTABLE_H */
