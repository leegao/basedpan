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

  struct SpdCandidate {
    uint32_t reg_index;
    uint64_t va;
  };
  SpdCandidate candidates[6]{};
  size_t num_cand = 0;
  auto pushCand = [&](uint32_t reg_idx, uint64_t va) {
    if (va == 0ULL || num_cand >= 6U) return;
    for (size_t i = 0; i < num_cand; ++i) {
      if (candidates[i].va == va) return;
    }
    candidates[num_cand++] = SpdCandidate{reg_idx, va};
  };

  if (info->opcode == 0x06U) {
    /* RUN_IDVS: record all active SPD_0..SPD_3 stages (position, varying, fragment, aux). */
    if (st) {
      pushCand(16U, readCsfReg64(st, 16U));
      pushCand(18U, readCsfReg64(st, 18U));
      pushCand(20U, readCsfReg64(st, 20U));
    }
    pushCand(22U, info->spd_va);
  } else if (info->opcode == 0x07U || info->opcode == 0x08U) {
    if (out->fbd_va != 0ULL) {
      pushCand(40U, extractSpdFromFbd(out->fbd_va, read_fn, user_data));
    }
    if (st) {
      pushCand(20U, readCsfReg64(st, 20U));
      pushCand(16U, readCsfReg64(st, 16U));
    }
    pushCand(22U, info->spd_va);
  } else {
    pushCand(22U, info->spd_va);
    if (st) {
      pushCand(16U, readCsfReg64(st, 16U));
      pushCand(18U, readCsfReg64(st, 18U));
      pushCand(20U, readCsfReg64(st, 20U));
    }
  }

  bool primary_set = false;
  for (size_t i = 0; i < num_cand; ++i) {
    ValhallSpdResult res{};
    if (valhall_extract_spd_shader(candidates[i].va, read_fn, user_data, &res) && res.valid) {
      if (!primary_set) {
        out->spd_va = res.spd_va;
        out->shader_va = res.shader_va;
        out->shader_size_bytes = res.shader_size_bytes;
        if (res.wg_x) out->wg_x = res.wg_x;
        if (res.wg_y) out->wg_y = res.wg_y;
        if (res.wg_z) out->wg_z = res.wg_z;
        std::memcpy(out->shader_isa_sha256, res.shader_isa_sha256, sizeof(out->shader_isa_sha256));
        primary_set = true;
      }
      if (out->stage_count < 4U) {
        auto &stg = out->stages[out->stage_count++];
        stg.reg_index = candidates[i].reg_index;
        stg.spd_va = res.spd_va;
        stg.shader_va = res.shader_va;
        stg.shader_size_bytes = res.shader_size_bytes;
        std::memcpy(stg.shader_isa_sha256, res.shader_isa_sha256, sizeof(stg.shader_isa_sha256));
      }
      /* For single-stage compute dispatches, stop after the primary SPD. */
      if (info->opcode != 0x06U && info->opcode != 0x07U && info->opcode != 0x08U) {
        break;
      }
    }
  }
}

}  // extern "C"
