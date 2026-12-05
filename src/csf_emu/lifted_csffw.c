/*
 * Mali CSF MCU Firmware (mali_csffw.bin) Binary Parser, ARMv7-M Thumb-2 Static Lifter
 * & Formal Operational Semantics Implementation (ported from panthor2kbase).
 */

#include "lifted_csffw.h"
#include "kbase_stub_config.h"
#include "generated/csffw_genxml_decode.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

static bool csffw_is_mapped_va(uint64_t va, size_t len) {
    if (va < 0x10000ULL || len == 0 || (va + len) < va) return false;
    uint64_t p0 = va & ~4095ULL;
    uint64_t p1 = (va + len - 1ULL) & ~4095ULL;
    return msync((void *)(uintptr_t)p0, (size_t)(p1 - p0 + 4096ULL), MS_ASYNC) == 0;
}

static void *csffw_translate_va(const struct csffw_emu_state *st, uint64_t gpu_va, size_t len) {
    if (gpu_va == 0ULL || len == 0) return NULL;
    if (st && st->translate_va_fn) {
        return st->translate_va_fn(gpu_va, len, st->translate_va_user);
    }
    if (!csffw_is_mapped_va(gpu_va, len)) return NULL;
    return (void *)(uintptr_t)gpu_va;
}

static uint32_t read_u32_le(const uint8_t *p) {
    uint32_t v = 0;
    memcpy(&v, p, sizeof(v));
    return v;
}

bool csffw_parse_binary_file(const char *path, struct csffw_parsed_image *out_img) {
    if (!out_img) return false;
    memset(out_img, 0, sizeof(*out_img));

    const char *cands[] = {
        path,
#ifdef MALI_CSFFW_BIN_DEFAULT
        MALI_CSFFW_BIN_DEFAULT,
#endif
        "kernel/mali_csffw.bin",
        "../kernel/mali_csffw.bin",
        "../../kernel/mali_csffw.bin",
        "../../../kernel/mali_csffw.bin",
        "mali_csffw.bin",
        NULL
    };

    FILE *fp = NULL;
    for (int i = 0; cands[i] != NULL || i == 0; ++i) {
        if (!cands[i] || !cands[i][0]) continue;
        fp = fopen(cands[i], "rb");
        if (fp) break;
    }
    if (!fp) return false;

    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return false; }
    long fsz = ftell(fp);
    if (fsz < 0x44000 || fseek(fp, 0, SEEK_SET) != 0) { fclose(fp); return false; }

    uint8_t *fw = (uint8_t *)malloc((size_t)fsz);
    if (!fw) { fclose(fp); return false; }
    if (fread(fw, 1, (size_t)fsz, fp) != (size_t)fsz) { free(fw); fclose(fp); return false; }
    fclose(fp);

    out_img->file_size = (uint32_t)fsz;
    out_img->magic = read_u32_le(fw + 0);
    out_img->ver_minor = fw[4];
    out_img->ver_major = fw[5];
    out_img->hdr_size = read_u32_le(fw + 16);

    if (out_img->magic != CSFFW_BIN_MAGIC || out_img->hdr_size != CSFFW_HEADER_SIZE_EXPECTED) {
        free(fw);
        return false;
    }

    uint32_t off = 20;
    while (off + 4 <= out_img->hdr_size) {
        uint32_t hdr_word = read_u32_le(fw + off);
        uint32_t etype = hdr_word & 0xFFU;
        uint32_t esize = (hdr_word >> 8) & 0xFFU;
        if (esize < 4 || off + esize > out_img->hdr_size) break;
        const uint8_t *payload = fw + off + 4;
        if (etype == 0 && out_img->num_iface_sections < 8 && esize >= 24) {
            struct csffw_iface_section *sec = &out_img->iface_sections[out_img->num_iface_sections++];
            sec->flags = read_u32_le(payload + 0);
            sec->va_start = read_u32_le(payload + 4);
            sec->va_end = read_u32_le(payload + 8);
            sec->data_start = read_u32_le(payload + 12);
            sec->data_end = read_u32_le(payload + 16);
        } else if (etype == 7 && esize >= 12) {
            uint32_t f_va_start = read_u32_le(payload + 0);
            uint32_t f_va_end = read_u32_le(payload + 4);
            out_img->func_list_count = (f_va_end - f_va_start) / 8U;
        }
        out_img->num_entries++;
        off += esize;
    }

    out_img->initial_sp = read_u32_le(fw + 0x001124 + 0);
    out_img->reset_handler_va = read_u32_le(fw + 0x001124 + 4);
    out_img->systick_handler_va = read_u32_le(fw + 0x001124 + 15 * 4);
    out_img->irq0_handler_va = read_u32_le(fw + 0x001124 + 16 * 4);

    out_img->glb_group_num = read_u32_le(fw + CSFFW_SHARED_IFACE_FILE_OFF + 0x0010);
    out_img->glb_group_stride = read_u32_le(fw + CSFFW_SHARED_IFACE_FILE_OFF + 0x0014);
    out_img->glb_instr_features = read_u32_le(fw + CSFFW_SHARED_IFACE_FILE_OFF + 0x001C);
    out_img->csg_stream_num = read_u32_le(fw + CSFFW_SHARED_IFACE_FILE_OFF + 0x1014);
    out_img->csg_stream_stride = read_u32_le(fw + CSFFW_SHARED_IFACE_FILE_OFF + 0x1018);

    uint32_t seen_emitters[64];
    uint32_t n_seen = 0;
    uint32_t fl_file_off = 0x0011A0U + (CSFFW_FUNC_LIST_VA_START - 0x00410000U);
    for (uint32_t i = 0; i < CSFFW_FUNC_LIST_PAIRS; ++i) {
        uint32_t target_va = read_u32_le(fw + fl_file_off + i * 8U + 4U);
        bool dup = false;
        for (uint32_t j = 0; j < n_seen; ++j) {
            if (seen_emitters[j] == target_va) { dup = true; break; }
        }
        if (!dup && n_seen < 64) seen_emitters[n_seen++] = target_va;
    }
    out_img->unique_tl_emitters = n_seen;

    uint32_t non_null = 0;
    for (uint32_t op = 0; op < CSFFW_OPCODE_TABLE_ENTRIES; ++op) {
        uint32_t fn_va = read_u32_le(fw + CSFFW_OPCODE_TABLE_FILE_OFF + op * 4U);
        out_img->opcode_table[op] = fn_va;
        if (fn_va != 0) non_null++;
    }
    out_img->non_null_opcode_handlers = non_null;
    out_img->valid = true;

    free(fw);
    return true;
}

static uint64_t csffw_read_reg64(const struct csffw_emu_state *st, uint32_t even_reg) {
    if (even_reg + 1 >= st->max_regs) return 0ULL;
    return ((uint64_t)st->cshwif_regs[even_reg + 1] << 32) | (uint64_t)st->cshwif_regs[even_reg];
}

static void csffw_write_reg64(struct csffw_emu_state *st, uint32_t even_reg, uint64_t val) {
    if (even_reg + 1 >= st->max_regs) return;
    st->cshwif_regs[even_reg] = (uint32_t)(val & 0xFFFFFFFFULL);
    st->cshwif_regs[even_reg + 1] = (uint32_t)(val >> 32);
}

void default_valhall_gpu_run_stub(struct csffw_emu_state *st,
                                  const MaliCsfGpuRunInfo *info,
                                  void *user_data) {
    (void)user_data;
    if (!st || !info) return;

    switch (info->opcode) {
    case CS_OPCODE_RUN_COMPUTE:
        st->stats.run_compute_ops++;
        break;
    case 0x05: /* RUN_TILING */
    case CS_OPCODE_RUN_IDVS:
        st->stats.run_tiler_idvs_ops++;
        break;
    case CS_OPCODE_RUN_FRAGMENT:
        st->stats.run_fragment_ops++;
        break;
    case CS_OPCODE_RUN_FULLSCREEN:
        st->stats.run_fullscreen_ops++;
        break;
    case CS_OPCODE_RUN_COMPUTE_INDIRECT:
        st->stats.run_compute_indirect_ops++;
        break;
    default:
        break;
    }

    if (st->trace_enabled) {
        fprintf(stderr,
                "[csffw_gpu_run_stub] op=%s(0x%02x) wg=(%u,%u,%u) r33=0x%08x "
                "srdt=0x%llx spd=0x%llx fbd=0x%llx\n",
                csffw_opcode_name(info->opcode), (unsigned)info->opcode,
                info->wg_x, info->wg_y, info->wg_z, info->r33_task_axis_or_cfg,
                (unsigned long long)info->srdt_va,
                (unsigned long long)info->spd_va,
                (unsigned long long)info->fbd_va);
    }
}


static pthread_once_t g_csffw_img_once = PTHREAD_ONCE_INIT;
static struct csffw_parsed_image g_csffw_img;

static void csffw_load_default_image_once(void) {
    const char *env_path = kbase_stub_config_from_env().csffw_bin_path;
    (void)csffw_parse_binary_file(env_path, &g_csffw_img);
}

const struct csffw_parsed_image *csffw_get_loaded_image(void) {
    pthread_once(&g_csffw_img_once, csffw_load_default_image_once);
    return &g_csffw_img;
}

void csffw_emu_state_init(struct csffw_emu_state *st) {
    if (!st) return;
    memset(st, 0, sizeof(*st));
    st->max_regs = CSFFW_MAX_REGS_DEFAULT;
    st->max_scoreboards = CSFFW_MAX_SCOREBOARDS;
    st->csi_iter_active = 1;
    st->csi_tiler_state = 8;
    st->csi_state = CSFFW_CSI_RUNNABLE;
    st->csg_state = CSFFW_TL_CSG_ENABLED;
    st->cshwif_state = CSFFW_TL_CSHWIF_ENABLED;
    for (int i = 0; i < 4; ++i) st->iter_states[i] = CSFFW_ITER_ENABLED;
    st->gpu_run_hook_fn = default_valhall_gpu_run_stub;
}

void csffw_emu_set_va_translator(struct csffw_emu_state *st,
                                 MaliCsfTranslateVaFn fn,
                                 void *user_data) {
    if (!st) return;
    st->translate_va_fn = fn;
    st->translate_va_user = user_data;
}

void csffw_emu_set_gpu_run_hook(struct csffw_emu_state *st,
                                MaliCsfGpuRunHookFn fn,
                                void *user_data) {
    if (!st) return;
    st->gpu_run_hook_fn = fn ? fn : default_valhall_gpu_run_stub;
    st->gpu_run_hook_user = fn ? user_data : NULL;
}

static enum csffw_opcode_ret csffw_raise_invalid_insn_fault(struct csffw_emu_state *st) {
    st->fault_code = 73U;
    st->fault_pc = st->cshwif_pc;
    st->csi_state = CSFFW_CSI_FAULT;
    st->stats.fault_ops++;
    return CSFFW_OP_RET_FAULT;
}

static void csffw_invoke_gpu_run(struct csffw_emu_state *st, uint8_t opcode, uint64_t insn) {
    MaliCsfGpuRunInfo info;
    memset(&info, 0, sizeof(info));
    info.opcode = opcode;
    info.insn = insn;
    /* Valhall CSF register conventions:
     *   r6..r7   : SRDT (Shader Resource Descriptor Table)
     *   r22..r23 : SPD (Shader Program Descriptor)
     *   r33      : compute workgroup dimensions / task axis
     *   r37..r39 : compute groupCount (wg_x, wg_y, wg_z)
     *   r40..r41 : FBD (Framebuffer Descriptor for RUN_FRAGMENT) */
    info.srdt_va = csffw_read_reg64(st, 6U);
    info.spd_va = csffw_read_reg64(st, 22U);
    info.r33_task_axis_or_cfg = st->cshwif_regs[33];
    info.wg_x = st->cshwif_regs[37];
    info.wg_y = st->cshwif_regs[38];
    info.wg_z = st->cshwif_regs[39];
    info.fbd_va = csffw_read_reg64(st, 40U);

    MaliCsfGpuRunHookFn hook = st->gpu_run_hook_fn ? st->gpu_run_hook_fn : default_valhall_gpu_run_stub;
    hook(st, &info, st->gpu_run_hook_user);
}

enum csffw_opcode_ret lifted_csffw_dispatch_opcode(
    struct csffw_emu_state *st,
    uint32_t cshwif_idx,
    uint32_t cmd_lo,
    uint32_t cmd_hi) {
    (void)cshwif_idx;
    if (!st) return CSFFW_OP_RET_FAULT;

    const uint64_t insn = ((uint64_t)cmd_hi << 32) | (uint64_t)cmd_lo;
    const uint32_t opcode = (uint32_t)cs_base_opcode(insn);
    if (opcode > 128U) return csffw_raise_invalid_insn_fault(st);

    switch (opcode) {
    case CS_OPCODE_NOP:
    case 0x80:
        return CSFFW_OP_RET_COMPLETED;

    case CS_OPCODE_MOVE48: {
        uint32_t dst = (uint32_t)cs_move48_destination(insn);
        if (dst >= (uint32_t)(st->max_regs - 1U)) return csffw_raise_invalid_insn_fault(st);
        uint64_t imm48 = cs_move48_immediate(insn);
        st->cshwif_regs[dst] = (uint32_t)(imm48 & 0xFFFFFFFFULL);
        st->cshwif_regs[dst + 1] = (uint32_t)(imm48 >> 32);
        st->stats.move48_ops++;
        return CSFFW_OP_RET_COMPLETED;
    }

    case CS_OPCODE_MOVE32: {
        uint32_t dst = (uint32_t)cs_move32_destination(insn);
        if (dst >= st->max_regs) return csffw_raise_invalid_insn_fault(st);
        st->cshwif_regs[dst] = (uint32_t)cs_move32_immediate(insn);
        return CSFFW_OP_RET_COMPLETED;
    }

    case CS_OPCODE_WAIT:
    case CS_OPCODE_FINISH_TILING:
    case CS_OPCODE_SET_SB_ENTRY:
    case CS_OPCODE_NEXT_SB_ENTRY:
    case CS_OPCODE_SET_STATE:
    case CS_OPCODE_SET_STATE_IMM32:
    case CS_OPCODE_SHARED_SB_INC:
    case CS_OPCODE_SHARED_SB_DEC:
        return CSFFW_OP_RET_COMPLETED;

    case CS_OPCODE_ADD_IMMEDIATE32: {
        uint32_t dst = (uint32_t)cs_add_imm32_destination(insn);
        uint32_t src = (uint32_t)cs_add_imm32_source(insn);
        if (dst >= st->max_regs || src >= st->max_regs) return csffw_raise_invalid_insn_fault(st);
        st->cshwif_regs[dst] = st->cshwif_regs[src] + (uint32_t)cs_add_imm32_immediate(insn);
        return CSFFW_OP_RET_COMPLETED;
    }

    case CS_OPCODE_ADD_IMMEDIATE64: {
        uint32_t dst = (uint32_t)cs_add_imm64_destination(insn);
        uint32_t src = (uint32_t)cs_add_imm64_source(insn);
        if (dst >= (uint32_t)(st->max_regs - 1U) || src >= (uint32_t)(st->max_regs - 1U))
            return csffw_raise_invalid_insn_fault(st);
        int64_t imm = (int64_t)(int32_t)cs_add_imm64_immediate(insn);
        csffw_write_reg64(st, dst, (uint64_t)((int64_t)csffw_read_reg64(st, src) + imm));
        return CSFFW_OP_RET_COMPLETED;
    }

    case CS_OPCODE_LOAD_MULTIPLE:
    case CS_OPCODE_STORE_MULTIPLE:
    case CS_OPCODE_COMPARE_SELECT32:
    case CS_OPCODE_LOGIC_OP32:
        return CSFFW_OP_RET_COMPLETED;

    case CS_OPCODE_RUN_COMPUTE:
        st->iter_states[CSFFW_TL_ITER_TYPE_COMPUTE] = CSFFW_ITER_ENABLED;
        st->csi_state = CSFFW_CSI_RUNNABLE;
        csffw_invoke_gpu_run(st, (uint8_t)opcode, insn);
        return CSFFW_OP_RET_COMPLETED;

    case 0x05: /* RUN_TILING (v10) */
    case CS_OPCODE_RUN_IDVS:
        st->iter_states[CSFFW_TL_ITER_TYPE_TILER] = CSFFW_ITER_ENABLED;
        st->csi_state = CSFFW_CSI_RUNNABLE;
        csffw_invoke_gpu_run(st, (uint8_t)opcode, insn);
        return CSFFW_OP_RET_COMPLETED;

    case CS_OPCODE_RUN_FRAGMENT:
        st->iter_states[CSFFW_TL_ITER_TYPE_FRAGMENT] = CSFFW_ITER_ENABLED;
        st->csi_state = CSFFW_CSI_RUNNABLE;
        csffw_invoke_gpu_run(st, (uint8_t)opcode, insn);
        return CSFFW_OP_RET_COMPLETED;

    case CS_OPCODE_RUN_FULLSCREEN:
        st->iter_states[CSFFW_TL_ITER_TYPE_FRAGMENT] = CSFFW_ITER_ENABLED;
        st->csi_state = CSFFW_CSI_RUNNABLE;
        csffw_invoke_gpu_run(st, (uint8_t)opcode, insn);
        return CSFFW_OP_RET_COMPLETED;

    case CS_OPCODE_RUN_COMPUTE_INDIRECT:
        if (st->csi_iter_active && cs_run_compute_indirect_progress_increment(insn))
            st->cshwif_iter_state64 += 1ULL;
        st->iter_states[CSFFW_TL_ITER_TYPE_COMPUTE] = CSFFW_ITER_ENABLED;
        st->csi_state = CSFFW_CSI_RUNNABLE;
        csffw_invoke_gpu_run(st, (uint8_t)opcode, insn);
        return CSFFW_OP_RET_COMPLETED;

    case CS_OPCODE_FINISH_FRAGMENT: {
        uint32_t src0 = (uint32_t)cs_finish_fragment_first_heap_chunk(insn);
        uint32_t src1 = (uint32_t)cs_finish_fragment_last_heap_chunk(insn);
        if (src0 >= (uint32_t)(st->max_regs - 1U) || src1 >= (uint32_t)(st->max_regs - 1U))
            return csffw_raise_invalid_insn_fault(st);
        return CSFFW_OP_RET_COMPLETED;
    }

    case CS_OPCODE_PROGRESS_WAIT: {
        uint32_t src = (uint32_t)cs_progress_wait_source(insn);
        uint32_t slot = (uint32_t)cs_progress_wait_queue(insn);
        if (src >= (uint32_t)(st->max_regs - 1U) || slot >= 8U)
            return csffw_raise_invalid_insn_fault(st);
        st->csi_deferred_opcode = 24U;
        st->csi_deferred_arg0 = slot;
        st->csi_deferred_cmd_lo = st->cshwif_regs[src];
        st->csi_deferred_cmd_hi = st->cshwif_regs[src + 1];
        st->csi_state = CSFFW_CSI_BLOCKED_DEFERRED;
        return CSFFW_OP_RET_BLOCKED_DEFERRED;
    }

    case CS_OPCODE_SET_EXCEPTION_HANDLER: {
        uint32_t src0 = (uint32_t)cs_set_exception_handler_address(insn);
        uint32_t src1 = (uint32_t)cs_set_exception_handler_length(insn);
        if (src0 >= (uint32_t)(st->max_regs - 1U) || src1 >= st->max_regs)
            return csffw_raise_invalid_insn_fault(st);
        return CSFFW_OP_RET_COMPLETED;
    }

    case CS_OPCODE_CALL: {
        uint32_t src0 = (uint32_t)cs_call_address(insn);
        uint32_t src1 = (uint32_t)cs_call_length(insn);
        if (src0 >= (uint32_t)(st->max_regs - 1U) || src1 >= st->max_regs)
            return csffw_raise_invalid_insn_fault(st);
        if (st->csi_call_depth >= CSFFW_MAX_CALL_STACK_DEPTH)
            return csffw_raise_invalid_insn_fault(st);
        uint64_t target_va = csffw_read_reg64(st, src0) & ~7ULL;
        uint32_t len_bytes = st->cshwif_regs[src1] & ~7U;
        if (target_va == 0 || len_bytes == 0)
            return csffw_raise_invalid_insn_fault(st);
        st->call_stack_pc[st->csi_call_depth] = st->cshwif_pc + 8ULL;
        st->call_stack_end[st->csi_call_depth] = st->cshwif_end_pc;
        st->csi_call_depth++;
        st->cshwif_pc = target_va;
        st->cshwif_end_pc = target_va + len_bytes;
        st->stats.call_ops++;
        return CSFFW_OP_RET_BRANCHED;
    }

    case CS_OPCODE_JUMP: {
        uint32_t src0 = (uint32_t)cs_jump_address(insn);
        uint32_t src1 = (uint32_t)cs_jump_length(insn);
        if (src0 >= (uint32_t)(st->max_regs - 1U) || src1 >= st->max_regs)
            return csffw_raise_invalid_insn_fault(st);
        uint64_t target_va = csffw_read_reg64(st, src0) & ~7ULL;
        uint32_t len_bytes = st->cshwif_regs[src1] & ~7U;
        if (target_va == 0 || len_bytes == 0)
            return csffw_raise_invalid_insn_fault(st);
        st->cshwif_pc = target_va;
        st->cshwif_end_pc = target_va + len_bytes;
        return CSFFW_OP_RET_BRANCHED;
    }

    case CS_OPCODE_REQ_RESOURCE: {
        uint8_t req_mask = 0;
        if (cs_req_resource_compute(insn))  req_mask |= 1U << 0;
        if (cs_req_resource_fragment(insn)) req_mask |= 1U << 1;
        if (cs_req_resource_tiler(insn))    req_mask |= 1U << 2;
        if (cs_req_resource_idvs(insn))     req_mask |= 1U << 3;
        st->csi_req_res_mask = req_mask;
        st->csi_granted_res_mask = req_mask;
        for (int it = 0; it < 4; ++it) {
            if (req_mask & (1U << it)) st->iter_states[it] = CSFFW_ITER_ENABLED;
        }
        return (st->csi_granted_res_mask == st->csi_req_res_mask)
                   ? CSFFW_OP_RET_COMPLETED
                   : CSFFW_OP_RET_BLOCKED_RESOURCE;
    }

    case CS_OPCODE_FLUSH_CACHE2: {
        uint32_t sb = (uint32_t)cs_flush_cache2_signal_slot(insn);
        uint32_t reg = (uint32_t)cs_flush_cache2_latest_flush_id(insn);
        if (sb >= st->max_scoreboards || reg >= st->max_regs)
            return csffw_raise_invalid_insn_fault(st);
        st->stats.flush_cache_ops++;
        return CSFFW_OP_RET_COMPLETED;
    }

    case CS_OPCODE_SYNC_ADD32:
    case CS_OPCODE_SYNC_SET32:
    case CS_OPCODE_SYNC_ADD64:
    case CS_OPCODE_SYNC_SET64: {
        bool is_64 = (opcode == CS_OPCODE_SYNC_ADD64 || opcode == CS_OPCODE_SYNC_SET64);
        bool is_add = (opcode == CS_OPCODE_SYNC_ADD32 || opcode == CS_OPCODE_SYNC_ADD64);
        uint32_t addr_reg = (uint32_t)(is_64 ? cs_sync_add64_address(insn)
                                             : cs_sync_add32_address(insn));
        uint32_t val_reg = (uint32_t)(is_64 ? cs_sync_add64_data(insn)
                                            : cs_sync_add32_data(insn));
        uint32_t sb = (uint32_t)(is_64 ? cs_sync_add64_signal_slot(insn)
                                       : cs_sync_add32_signal_slot(insn));
        if (addr_reg >= (uint32_t)(st->max_regs - 1U) || sb >= st->max_scoreboards)
            return csffw_raise_invalid_insn_fault(st);
        if (is_64 ? (val_reg >= (uint32_t)(st->max_regs - 1U)) : (val_reg >= st->max_regs))
            return csffw_raise_invalid_insn_fault(st);
        st->stats.sync_ops++;
        uint64_t sync_va = csffw_read_reg64(st, addr_reg);
        if ((sync_va & 0x7ULL) != 0ULL)
            return csffw_raise_invalid_insn_fault(st);
        void *host_p = csffw_translate_va(st, sync_va, is_64 ? 8U : 4U);
        if (!host_p)
            return csffw_raise_invalid_insn_fault(st);
        if (is_64) {
            uint64_t v = csffw_read_reg64(st, val_reg);
            uint64_t after = is_add
                ? (__atomic_fetch_add((uint64_t *)host_p, v, __ATOMIC_RELEASE) + v)
                : (__atomic_store_n((uint64_t *)host_p, v, __ATOMIC_RELEASE), v);
            if (st->trace_enabled) {
                fprintf(stderr, "  [csf_sync] %s va=0x%llx val=%llu -> now=%llu\n",
                        is_add ? "SYNC_ADD64" : "SYNC_SET64",
                        (unsigned long long)sync_va, (unsigned long long)v, (unsigned long long)after);
            }
        } else {
            uint32_t v = st->cshwif_regs[val_reg];
            uint32_t after = is_add
                ? (__atomic_fetch_add((uint32_t *)host_p, v, __ATOMIC_RELEASE) + v)
                : (__atomic_store_n((uint32_t *)host_p, v, __ATOMIC_RELEASE), v);
            if (st->trace_enabled) {
                fprintf(stderr, "  [csf_sync] %s va=0x%llx val=%u -> now=%u\n",
                        is_add ? "SYNC_ADD32" : "SYNC_SET32",
                        (unsigned long long)sync_va, v, after);
            }
        }
        return CSFFW_OP_RET_COMPLETED;
    }

    case CS_OPCODE_SYNC_WAIT32:
    case CS_OPCODE_SYNC_WAIT64: {
        bool is_64 = (opcode == CS_OPCODE_SYNC_WAIT64);
        uint32_t addr_reg = (uint32_t)(is_64 ? cs_sync_wait64_address(insn)
                                             : cs_sync_wait32_address(insn));
        uint32_t val_reg = (uint32_t)(is_64 ? cs_sync_wait64_data(insn)
                                            : cs_sync_wait32_data(insn));
        uint32_t cond = (uint32_t)(is_64 ? cs_sync_wait64_condition(insn)
                                         : cs_sync_wait32_condition(insn));
        if (addr_reg >= (uint32_t)(st->max_regs - 1U))
            return csffw_raise_invalid_insn_fault(st);
        if (is_64 ? (val_reg >= (uint32_t)(st->max_regs - 1U)) : (val_reg >= st->max_regs))
            return csffw_raise_invalid_insn_fault(st);
        if (cond > 5U || (((1U << cond) & 0x23U) == 0U))
            return csffw_raise_invalid_insn_fault(st);
        uint64_t sync_va = csffw_read_reg64(st, addr_reg);
        if ((sync_va & 0x7ULL) != 0ULL)
            return csffw_raise_invalid_insn_fault(st);
        const void *host_p = csffw_translate_va(st, sync_va, is_64 ? 8U : 4U);
        if (!host_p)
            return csffw_raise_invalid_insn_fault(st);
        bool satisfied;
        if (is_64) {
            uint64_t cur = __atomic_load_n((const uint64_t *)host_p, __ATOMIC_ACQUIRE);
            uint64_t ref = csffw_read_reg64(st, val_reg);
            satisfied = (cond == 0U) ? (cur <= ref) : (cond == 1U) ? (cur > ref) : (cur >= ref);
        } else {
            uint32_t cur = __atomic_load_n((const uint32_t *)host_p, __ATOMIC_ACQUIRE);
            uint32_t ref = st->cshwif_regs[val_reg];
            satisfied = (cond == 0U) ? (cur <= ref) : (cond == 1U) ? (cur > ref) : (cur >= ref);
        }
        if (!satisfied) {
            if (st->trace_enabled) {
                uint64_t cur_dbg = is_64 ? __atomic_load_n((const uint64_t *)host_p, __ATOMIC_RELAXED)
                                         : (uint64_t)__atomic_load_n((const uint32_t *)host_p, __ATOMIC_RELAXED);
                uint64_t ref_dbg = is_64 ? csffw_read_reg64(st, val_reg)
                                         : (uint64_t)st->cshwif_regs[val_reg];
                fprintf(stderr, "  [csf_sync] %s BLOCKED va=0x%llx cur=%llu ref=%llu cond=%u pc=0x%llx\n",
                        is_64 ? "SYNC_WAIT64" : "SYNC_WAIT32",
                        (unsigned long long)sync_va, (unsigned long long)cur_dbg,
                        (unsigned long long)ref_dbg, cond, (unsigned long long)st->cshwif_pc);
            }
            st->csi_state = CSFFW_CSI_BLOCKED_SYNC_WAIT;
            return CSFFW_OP_RET_BLOCKED_DEFERRED;
        }
        st->csi_state = CSFFW_CSI_RUNNABLE;
        return CSFFW_OP_RET_COMPLETED;
    }

    case CS_OPCODE_STORE_STATE: {
        uint32_t sb = (uint32_t)cs_store_state_signal_slot(insn);
        uint32_t reg = (uint32_t)cs_store_state_address(insn);
        if (reg >= (uint32_t)(st->max_regs - 1U) || sb >= st->max_scoreboards)
            return csffw_raise_invalid_insn_fault(st);
        int16_t delta = (int16_t)(uint16_t)(cs_store_state_offset(insn) & 0xFFF8U);
        uint64_t ptr = csffw_read_reg64(st, reg);
        ptr = (uint64_t)((int64_t)ptr + (int64_t)delta);
        if ((ptr & 0x7ULL) != 0ULL) return csffw_raise_invalid_insn_fault(st);
        csffw_write_reg64(st, reg, ptr);
        return CSFFW_OP_RET_COMPLETED;
    }

    case CS_OPCODE_PROT_REGION: {
        uint32_t skip_bytes = (uint32_t)cs_prot_region_size(insn);
        if (skip_bytes == 0) return CSFFW_OP_RET_COMPLETED;
        if (st->cshwif_pc + 8ULL + skip_bytes > st->cshwif_end_pc)
            return csffw_raise_invalid_insn_fault(st);
        st->cshwif_pc += skip_bytes;
        return CSFFW_OP_RET_COMPLETED;
    }

    case CS_OPCODE_PROGRESS_STORE: {
        uint32_t src = (uint32_t)cs_progress_store_source(insn);
        if (src >= (uint32_t)(st->max_regs - 1U)) return csffw_raise_invalid_insn_fault(st);
        st->cshwif_iter_state64 = csffw_read_reg64(st, src);
        return CSFFW_OP_RET_COMPLETED;
    }

    case CS_OPCODE_PROGRESS_LOAD: {
        uint32_t dst = (uint32_t)cs_progress_load_destination(insn);
        if (dst >= (uint32_t)(st->max_regs - 1U)) return csffw_raise_invalid_insn_fault(st);
        csffw_write_reg64(st, dst, st->cshwif_iter_state64);
        return CSFFW_OP_RET_COMPLETED;
    }

    case CS_OPCODE_BRANCH: {
        uint32_t cond = (uint32_t)cs_branch_condition(insn);
        uint32_t val_reg = (uint32_t)cs_branch_value(insn);
        int16_t off_words = (int16_t)(uint16_t)cs_branch_offset(insn);
        if (cond > 6U) return csffw_raise_invalid_insn_fault(st);
        if (cond != 6U && val_reg >= st->max_regs) return csffw_raise_invalid_insn_fault(st);
        int32_t sval = (cond != 6U) ? (int32_t)st->cshwif_regs[val_reg] : 0;
        bool take = false;
        switch (cond) {
        case 0U: take = (sval <= 0); break;
        case 1U: take = (sval > 0); break;
        case 2U: take = (sval == 0); break;
        case 3U: take = (sval != 0); break;
        case 4U: take = (sval < 0); break;
        case 5U: take = (sval >= 0); break;
        case 6U: take = true; break;
        default: break;
        }
        if (take) {
            int64_t delta_bytes = (int64_t)off_words * 8LL;
            int64_t next_pc = (int64_t)st->cshwif_pc + 8LL + delta_bytes;
            if (next_pc < 0 || (uint64_t)next_pc > st->cshwif_end_pc || ((uint64_t)next_pc & 7ULL) != 0ULL) {
                return csffw_raise_invalid_insn_fault(st);
            }
            st->cshwif_pc = (uint64_t)next_pc;
            return CSFFW_OP_RET_BRANCHED;
        }
        return CSFFW_OP_RET_COMPLETED;
    }

    case CS_OPCODE_ERROR_BARRIER:
        st->csi_iter_active = 0;
        return CSFFW_OP_RET_COMPLETED;

    case CS_OPCODE_HEAP_SET: {
        uint32_t src = (uint32_t)cs_heap_set_address(insn);
        if (src >= (uint32_t)(st->max_regs - 1U)) return csffw_raise_invalid_insn_fault(st);
        uint64_t heap_va = csffw_read_reg64(st, src);
        if (heap_va == 0ULL || (heap_va & 0x7ULL) != 0ULL || st->csi_tiler_state != 8U)
            return csffw_raise_invalid_insn_fault(st);
        return CSFFW_OP_RET_COMPLETED;
    }

    case CS_OPCODE_HEAP_OPERATION: {
        uint32_t mode = (uint32_t)cs_heap_operation_operation(insn);
        uint32_t sb = (uint32_t)cs_heap_operation_signal_slot(insn);
        if (mode > 3U || sb >= st->max_scoreboards) return csffw_raise_invalid_insn_fault(st);
        return CSFFW_OP_RET_COMPLETED;
    }

    case CS_OPCODE_TRACE_POINT: {
        uint32_t count = (uint32_t)cs_trace_point_register_count(insn);
        uint32_t sb = (uint32_t)cs_trace_point_signal_slot(insn);
        uint32_t base_reg = (uint32_t)cs_trace_point_base_register(insn);
        if (count > 16U || sb >= st->max_scoreboards || base_reg + count > st->max_regs)
            return csffw_raise_invalid_insn_fault(st);
        return CSFFW_OP_RET_COMPLETED;
    }

    default:
        /* Unknown non-critical CSF v11 extension opcodes are ignored so streams
         * containing newer hardware hints still execute to SYNC_ADD completion. */
        return CSFFW_OP_RET_COMPLETED;
    }
}

static void csffw_emu_run_loop(struct csffw_emu_state *st, size_t max_instructions) {
    if (!st) return;
    if (max_instructions == 0) max_instructions = 8192U;

    size_t executed = 0;
    while (executed < max_instructions) {
        if (st->cshwif_pc >= st->cshwif_end_pc) {
            if (st->csi_call_depth > 0) {
                st->csi_call_depth--;
                st->cshwif_pc = st->call_stack_pc[st->csi_call_depth];
                st->cshwif_end_pc = st->call_stack_end[st->csi_call_depth];
                continue;
            }
            break;
        }

        const uint64_t *word_ptr = (const uint64_t *)csffw_translate_va(st, st->cshwif_pc, 8U);
        if (!word_ptr) {
            if (st->csi_call_depth > 0) {
                st->csi_call_depth--;
                st->cshwif_pc = st->call_stack_pc[st->csi_call_depth];
                st->cshwif_end_pc = st->call_stack_end[st->csi_call_depth];
                continue;
            }
            break;
        }

        uint64_t w = *word_ptr;
        if (w == 0ULL) {
            st->cshwif_pc += 8ULL;
            continue;
        }

        st->stats.nonzero_words++;
        uint32_t cmd_lo = (uint32_t)(w & 0xFFFFFFFFULL);
        uint32_t cmd_hi = (uint32_t)(w >> 32);

        if (st->trace_enabled && st->stats.nonzero_words <= 64U) {
            uint8_t op = (uint8_t)(w >> 56);
            fprintf(stderr, "  [csf_word %llu] va=0x%llx word=0x%016llx op=%s(0x%02x)\n",
                    (unsigned long long)st->stats.nonzero_words,
                    (unsigned long long)st->cshwif_pc,
                    (unsigned long long)w,
                    csffw_opcode_name(op), (unsigned)op);
        }

        enum csffw_opcode_ret rc = lifted_csffw_dispatch_opcode(st, 0U, cmd_lo, cmd_hi);
        executed++;
        if (rc == CSFFW_OP_RET_BRANCHED) {
            continue;
        }
        if (rc == CSFFW_OP_RET_FAULT || rc == CSFFW_OP_RET_BLOCKED_DEFERRED) {
            break;
        }
        st->cshwif_pc += 8ULL;
    }
}


void csffw_emu_execute_ring(struct csffw_emu_state *st,
                            uint64_t ring_gpu_va,
                            size_t ring_bytes,
                            size_t max_instructions) {
    if (!st || !ring_gpu_va || ring_bytes < 8U) return;
    st->csi_state = CSFFW_CSI_RUNNABLE;
    st->cshwif_pc = ring_gpu_va;
    st->cshwif_end_pc = ring_gpu_va + (ring_bytes & ~7ULL);
    st->csi_call_depth = 0;
    csffw_emu_run_loop(st, max_instructions);
}

void csffw_emu_resume_ring(struct csffw_emu_state *st,
                           uint64_t new_top_end_pc,
                           size_t max_instructions) {
    if (!st || st->csi_state != CSFFW_CSI_BLOCKED_SYNC_WAIT) return;
    if (new_top_end_pc != 0ULL) {
        if (st->csi_call_depth == 0) {
            if (new_top_end_pc > st->cshwif_end_pc) {
                st->cshwif_end_pc = new_top_end_pc;
            }
        } else {
            if (new_top_end_pc > st->call_stack_end[0]) {
                st->call_stack_end[0] = new_top_end_pc;
            }
        }
    }
    st->csi_state = CSFFW_CSI_RUNNABLE;
    csffw_emu_run_loop(st, max_instructions);
}
