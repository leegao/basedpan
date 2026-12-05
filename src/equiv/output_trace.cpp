#include "panthor2kbase/output_trace.h"

#include <sys/stat.h>

#include <cstdio>
#include <cstring>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

namespace {

inline uint32_t rotr32(uint32_t x, uint32_t n) { return (x >> n) | (x << (32U - n)); }

void sha256_bytes(const uint8_t *data, size_t len, uint8_t out[32]) {
  static constexpr uint32_t kK[64] = {
      0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
      0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
      0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
      0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
      0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
      0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
      0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
      0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U,
  };
  uint32_t h[8] = {
      0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
      0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U,
  };

  size_t bit_len = len * 8U;
  size_t padded_len = ((len + 9U + 63U) / 64U) * 64U;
  std::vector<uint8_t> buf(padded_len, 0U);
  if (data && len > 0) std::memcpy(buf.data(), data, len);
  buf[len] = 0x80U;
  for (int i = 0; i < 8; ++i) {
    buf[padded_len - 1U - static_cast<size_t>(i)] = static_cast<uint8_t>((bit_len >> (i * 8)) & 0xffU);
  }

  for (size_t off = 0; off < padded_len; off += 64U) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
      w[i] = (static_cast<uint32_t>(buf[off + i * 4 + 0]) << 24) |
             (static_cast<uint32_t>(buf[off + i * 4 + 1]) << 16) |
             (static_cast<uint32_t>(buf[off + i * 4 + 2]) << 8) |
             (static_cast<uint32_t>(buf[off + i * 4 + 3]));
    }
    for (int i = 16; i < 64; ++i) {
      uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
      uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
    uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 64; ++i) {
      uint32_t s1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
      uint32_t ch = (e & f) ^ ((~e) & g);
      uint32_t t1 = hh + s1 + ch + kK[i] + w[i];
      uint32_t s0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
      uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
      uint32_t t2 = s0 + maj;
      hh = g; g = f; f = e; e = d + t1;
      d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d;
    h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
  }
  for (int i = 0; i < 8; ++i) {
    out[i * 4 + 0] = static_cast<uint8_t>((h[i] >> 24) & 0xffU);
    out[i * 4 + 1] = static_cast<uint8_t>((h[i] >> 16) & 0xffU);
    out[i * 4 + 2] = static_cast<uint8_t>((h[i] >> 8) & 0xffU);
    out[i * 4 + 3] = static_cast<uint8_t>(h[i] & 0xffU);
  }
}

}  // namespace

struct OutputTraceRecorder {
  std::string path_name;
  std::string backend_label;
  mutable std::mutex mu;
  std::vector<std::string> lines;
};

extern "C" {

void output_trace_sha256_hex(const uint8_t *data, size_t len, char out_hex[65]) {
  static constexpr char kHex[] = "0123456789abcdef";
  uint8_t digest[32];
  sha256_bytes(data, len, digest);
  for (int i = 0; i < 32; ++i) {
    out_hex[i * 2] = kHex[(digest[i] >> 4) & 0xfU];
    out_hex[i * 2 + 1] = kHex[digest[i] & 0xfU];
  }
  out_hex[64] = '\0';
}

OutputTraceRecorder *output_trace_create(const char *path_name, const char *backend_label) {
  auto *rec = new OutputTraceRecorder();
  rec->path_name = path_name ? path_name : "unknown";
  rec->backend_label = backend_label ? backend_label : "unknown";
  std::ostringstream oss;
  oss << "{\"event\":\"header\",\"path\":\"" << rec->path_name
      << "\",\"backend\":\"" << rec->backend_label << "\"}";
  rec->lines.push_back(oss.str());
  return rec;
}

void output_trace_destroy(OutputTraceRecorder *rec) { delete rec; }

void output_trace_record_va_binding(OutputTraceRecorder *rec, const OutputVaBindingRecord *b) {
  if (!rec || !b) return;
  char buf[256];
  std::snprintf(buf, sizeof(buf),
                "{\"event\":\"va_bind\",\"logical_bo_id\":%llu,\"gpu_va\":\"0x%llx\","
                "\"size_bytes\":%llu,\"flags\":%u}",
                static_cast<unsigned long long>(b->logical_bo_id),
                static_cast<unsigned long long>(b->gpu_va),
                static_cast<unsigned long long>(b->size_bytes), b->flags);
  std::lock_guard<std::mutex> lk(rec->mu);
  rec->lines.emplace_back(buf);
}

void output_trace_record_dispatch(OutputTraceRecorder *rec, const OutputShaderDispatchRecord *d) {
  if (!rec || !d) return;
  char head[640];
  std::snprintf(
      head, sizeof(head),
      "{\"event\":\"dispatch\",\"seq_id\":%llu,\"group_id\":%u,\"queue_index\":%u,"
      "\"opcode\":%u,\"raw_insn\":\"0x%016llx\",\"wg\":[%u,%u,%u],"
      "\"task_cfg\":%u,\"srdt_va\":\"0x%llx\",\"spd_va\":\"0x%llx\","
      "\"fbd_va\":\"0x%llx\",\"shader_va\":\"0x%llx\",\"shader_size\":%u,"
      "\"shader_isa_sha256\":\"%s\",\"stages\":[",
      static_cast<unsigned long long>(d->seq_id), d->group_id, d->queue_index,
      static_cast<unsigned>(d->opcode), static_cast<unsigned long long>(d->raw_insn),
      d->wg_x, d->wg_y, d->wg_z, d->task_axis_or_cfg,
      static_cast<unsigned long long>(d->srdt_va),
      static_cast<unsigned long long>(d->spd_va),
      static_cast<unsigned long long>(d->fbd_va),
      static_cast<unsigned long long>(d->shader_va),
      d->shader_size_bytes, d->shader_isa_sha256);
  std::string line(head);
  const uint32_t sc = (d->stage_count <= 4U) ? d->stage_count : 4U;
  for (uint32_t i = 0; i < sc; ++i) {
    char sbuf[320];
    std::snprintf(
        sbuf, sizeof(sbuf),
        "%s{\"reg\":%u,\"spd_va\":\"0x%llx\",\"shader_va\":\"0x%llx\","
        "\"shader_size\":%u,\"shader_isa_sha256\":\"%s\"}",
        (i > 0U ? "," : ""), d->stages[i].reg_index,
        static_cast<unsigned long long>(d->stages[i].spd_va),
        static_cast<unsigned long long>(d->stages[i].shader_va),
        d->stages[i].shader_size_bytes, d->stages[i].shader_isa_sha256);
    line += sbuf;
  }
  line += "]}";
  std::lock_guard<std::mutex> lk(rec->mu);
  rec->lines.push_back(std::move(line));
}

void output_trace_record_sync(OutputTraceRecorder *rec, uint32_t group_id, uint32_t queue_index,
                              uint64_t addr_va, uint64_t value, uint8_t scope, const char *kind) {
  if (!rec) return;
  char buf[320];
  std::snprintf(buf, sizeof(buf),
                "{\"event\":\"sync\",\"group_id\":%u,\"queue_index\":%u,\"kind\":\"%s\","
                "\"addr_va\":\"0x%llx\",\"value\":%llu,\"scope\":%u}",
                group_id, queue_index, kind ? kind : "unknown",
                static_cast<unsigned long long>(addr_va),
                static_cast<unsigned long long>(value), static_cast<unsigned>(scope));
  std::lock_guard<std::mutex> lk(rec->mu);
  rec->lines.emplace_back(buf);
}

void output_trace_record_kcpu(OutputTraceRecorder *rec, uint8_t kcpu_id, uint32_t cmd_type) {
  if (!rec) return;
  char buf[160];
  std::snprintf(buf, sizeof(buf), "{\"event\":\"kcpu\",\"kcpu_id\":%u,\"cmd_type\":%u}",
                static_cast<unsigned>(kcpu_id), cmd_type);
  std::lock_guard<std::mutex> lk(rec->mu);
  rec->lines.emplace_back(buf);
}

int output_trace_flush_jsonl(const OutputTraceRecorder *rec, const char *file_path) {
  if (!rec || !file_path) return -1;
  std::string fp_str(file_path);
  for (size_t pos = 1; pos < fp_str.size(); ++pos) {
    if (fp_str[pos] == '/') {
      std::string dir = fp_str.substr(0, pos);
      ::mkdir(dir.c_str(), 0755);
    }
  }
  std::FILE *fp = std::fopen(file_path, "w");
  if (!fp) return -1;
  std::lock_guard<std::mutex> lk(rec->mu);
  for (const auto &line : rec->lines) {
    std::fputs(line.c_str(), fp);
    std::fputc('\n', fp);
  }
  std::fclose(fp);
  return 0;
}

}  // extern "C"
