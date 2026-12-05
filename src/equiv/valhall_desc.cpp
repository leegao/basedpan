#include "panthor2kbase/valhall_desc.h"

#include <cstring>
#include <vector>

#include "lifted_csffw.h"

namespace {

constexpr const char *kZeroSha256 =
    "0000000000000000000000000000000000000000000000000000000000000000";

/* Legacy synthetic 64-byte test SPD layout (matches mali_kbase_emu.h). */
struct SyntheticValhallSpd {
  uint64_t shader_va;
  uint32_t shader_size;
  uint32_t nr_registers;
  uint64_t fau_va;
  uint64_t resources_va;
  uint64_t output_va;
  uint32_t workgroup_x;
  uint32_t workgroup_y;
  uint32_t workgroup_z;
  uint32_t flags;
};

inline uint64_t readCsfReg64(const struct csffw_emu_state *st, uint32_t reg) {
  if (!st || reg + 1U >= 96U) return 0ULL;
  return static_cast<uint64_t>(st->cshwif_regs[reg]) |
         (static_cast<uint64_t>(st->cshwif_regs[reg + 1U]) << 32);
}

/* Walks a Valhall v11 Draw Call Descriptor (DCD, v11.xml:2455) to locate the
 * embedded Shader Environment (offset +64 B) -> Shader SPD pointer (+40 B = +104 B). */
uint64_t extractSpdFromDcd(uint64_t dcd_va, ValhallReadMemFn read_fn, void *ud) {
  if (dcd_va == 0ULL || !read_fn) return 0ULL;
  uint64_t spd_va = 0ULL;
  if (!read_fn(dcd_va + 104ULL, &spd_va, sizeof(spd_va), ud)) return 0ULL;
  return spd_va;
}

/* Walks a Valhall v11 Framebuffer Descriptor (FBD) to locate the Frame Shader DCD
 * pointer (offset +56 B in v11 Framebuffer Parameters, or direct SPD fallback). */
uint64_t extractSpdFromFbd(uint64_t fbd_va, ValhallReadMemFn read_fn, void *ud) {
  const uint64_t aligned_fbd = fbd_va & ~0x3FULL;
  if (aligned_fbd == 0ULL || !read_fn) return 0ULL;
  /* FBD Frame Shader DCD pointer is at byte offset 56 (word 14) in v11.xml. */
  uint64_t dcd_va = 0ULL;
  if (read_fn(aligned_fbd + 56ULL, &dcd_va, sizeof(dcd_va), ud) && dcd_va != 0ULL) {
    uint64_t spd_va = extractSpdFromDcd(dcd_va, read_fn, ud);
    if (spd_va != 0ULL) return spd_va;
  }
  return 0ULL;
}

}  // namespace

extern "C" {

bool valhall_extract_spd_shader(uint64_t spd_va, ValhallReadMemFn read_fn, void *user_data,
                                ValhallSpdResult *out) {
  if (!out) return false;
  std::memset(out, 0, sizeof(*out));
  std::strcpy(out->shader_isa_sha256, kZeroSha256);
  out->spd_va = spd_va;
  if (spd_va == 0ULL || !read_fn) return false;

  uint8_t raw_spd[64]{};
  const bool read32 = read_fn(spd_va, raw_spd, 32U, user_data);
  if (!read32) return false;

  uint32_t word0 = 0;
  std::memcpy(&word0, raw_spd, sizeof(word0));
  if ((word0 & 0xFU) == 8U) {
    /* Real 32-byte Valhall Shader Program Descriptor (v11.xml:1775):
     * word 0 bits[3:0] == 8 (Shader), word 2:0 (byte offset +8) == 64-bit Binary VA. */
    uint64_t binary_va = 0;
    std::memcpy(&binary_va, raw_spd + 8U, sizeof(binary_va));
    out->valid = true;
    out->is_real_v11_spd = true;
    out->shader_va = binary_va;
    if (binary_va != 0ULL) {
      std::vector<uint8_t> isa;
      constexpr size_t kMaxScanBytes = 64U * 1024U;
      for (size_t off = 0; off < kMaxScanBytes; off += 8U) {
        uint64_t instr = 0;
        if (!read_fn(binary_va + off, &instr, sizeof(instr), user_data)) break;
        /* Stop on zero-padding tail (after at least 1 insn) so shader length never
         * depends on BO size or adjacent mmap layout. */
        if (instr == 0ULL && !isa.empty()) break;
        const auto *p = reinterpret_cast<const uint8_t *>(&instr);
        isa.insert(isa.end(), p, p + 8U);
        if (((instr >> 59) & 0xFU) == 0x8U) break;
      }
      out->shader_size_bytes = static_cast<uint32_t>(isa.size());
      if (!isa.empty()) {
        output_trace_sha256_hex(isa.data(), isa.size(), out->shader_isa_sha256);
      }
    }
    return true;
  }

  /* Fallback: legacy synthetic 64-byte unit-test SPD layout. */
  if (read_fn(spd_va, raw_spd, sizeof(SyntheticValhallSpd), user_data)) {
    SyntheticValhallSpd spd{};
    std::memcpy(&spd, raw_spd, sizeof(spd));
    if (spd.shader_va != 0ULL && spd.shader_size > 0U && spd.shader_size <= (4U << 20)) {
      std::vector<uint8_t> isa(spd.shader_size);
      if (read_fn(spd.shader_va, isa.data(), isa.size(), user_data)) {
        out->valid = true;
        out->is_real_v11_spd = false;
        out->shader_va = spd.shader_va;
        out->shader_size_bytes = spd.shader_size;
        out->wg_x = spd.workgroup_x;
        out->wg_y = spd.workgroup_y;
        out->wg_z = spd.workgroup_z;
        output_trace_sha256_hex(isa.data(), isa.size(), out->shader_isa_sha256);
        return true;
      }
    }
  }
  return false;
}

void valhall_populate_dispatch_record(const struct csffw_emu_state *st,
                                      const struct MaliCsfGpuRunInfo *info,
                                      ValhallReadMemFn read_fn, void *user_data,
                                      uint64_t seq_id, uint32_t group_id, uint32_t queue_index,
                                      OutputShaderDispatchRecord *out) {
  if (!out || !info) return;
  std::memset(out, 0, sizeof(*out));
  std::strcpy(out->shader_isa_sha256, kZeroSha256);

  out->seq_id = seq_id;
  out->group_id = group_id;
  out->queue_index = queue_index;
  out->opcode = info->opcode;
  out->raw_insn = info->insn;
  out->wg_x = info->wg_x ? info->wg_x : 1U;
  out->wg_y = info->wg_y ? info->wg_y : 1U;
  out->wg_z = info->wg_z ? info->wg_z : 1U;
  out->task_axis_or_cfg = info->r33_task_axis_or_cfg;
  out->srdt_va = info->srdt_va;
  out->spd_va = info->spd_va;
  out->fbd_va = info->fbd_va;

  /* Resolve SRDT across v11 SRT_0..SRT_3 (PanVK uses SRT_0=r0:r1, DDK/tests use SRT_3=r6:r7). */
  if (out->srdt_va == 0ULL && st) {
    static constexpr uint32_t kSrtRegs[4] = {0U, 2U, 4U, 6U};
    for (uint32_t r : kSrtRegs) {
      uint64_t v = readCsfReg64(st, r);
      if (v != 0ULL) {
        out->srdt_va = v;
        break;
      }
    }
  }

  /* Build candidate SPD VA list according to opcode and v11 register conventions:
   *  - RUN_COMPUTE / RUN_COMPUTE_INDIRECT: info->spd_va (r22:r23), then SPD_0 (r16:r17), SPD_1 (r18:r19), SPD_2 (r20:r21)
   *  - RUN_IDVS: SPD_0 (r16:r17, vertex/position), SPD_1 (r18:r19, varying), SPD_2 (r20:r21, fragment), info->spd_va (r22:r23)
   *  - RUN_FRAGMENT / RUN_FULLSCREEN: FBD -> Frame Shader DCD -> SPD, then SPD_2 (r20:r21), info->spd_va (r22:r23), SPD_0 (r16:r17)
   */
  uint64_t candidates[6] = {0};
  size_t num_cand = 0;
  auto pushCand = [&](uint64_t va) {
    if (va == 0ULL || num_cand >= 6U) return;
    for (size_t i = 0; i < num_cand; ++i) {
      if (candidates[i] == va) return;
    }
    candidates[num_cand++] = va;
  };

  if (info->opcode == 0x06U) {
    /* RUN_IDVS: Position/Vertex SPD is in SPD_0 (r16:r17), Varying in SPD_1, Fragment in SPD_2. */
    if (st) {
      pushCand(readCsfReg64(st, 16U));
      pushCand(readCsfReg64(st, 18U));
      pushCand(readCsfReg64(st, 20U));
    }
    pushCand(info->spd_va);
  } else if (info->opcode == 0x07U || info->opcode == 0x08U) {
    /* RUN_FRAGMENT / RUN_FULLSCREEN: walk FBD -> Frame Shader DCD -> SPD first. */
    if (out->fbd_va != 0ULL) {
      pushCand(extractSpdFromFbd(out->fbd_va, read_fn, user_data));
    }
    if (st) {
      pushCand(readCsfReg64(st, 20U));
      pushCand(readCsfReg64(st, 16U));
    }
    pushCand(info->spd_va);
  } else {
    /* RUN_COMPUTE (0x04) / RUN_COMPUTE_INDIRECT (0x2C): check r22:r23 then PanVK SPD_0/SPD_1. */
    pushCand(info->spd_va);
    if (st) {
      pushCand(readCsfReg64(st, 16U));
      pushCand(readCsfReg64(st, 18U));
      pushCand(readCsfReg64(st, 20U));
    }
  }

  for (size_t i = 0; i < num_cand; ++i) {
    ValhallSpdResult res{};
    if (valhall_extract_spd_shader(candidates[i], read_fn, user_data, &res) && res.valid) {
      out->spd_va = res.spd_va;
      out->shader_va = res.shader_va;
      out->shader_size_bytes = res.shader_size_bytes;
      if (res.wg_x) out->wg_x = res.wg_x;
      if (res.wg_y) out->wg_y = res.wg_y;
      if (res.wg_z) out->wg_z = res.wg_z;
      std::memcpy(out->shader_isa_sha256, res.shader_isa_sha256, sizeof(out->shader_isa_sha256));
      break;
    }
  }
}

}  // extern "C"
