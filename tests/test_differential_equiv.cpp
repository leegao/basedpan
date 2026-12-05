#include <dlfcn.h>
#include "drm.h"
#include <sys/mman.h>

#include <cstdlib>
#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "CHECK FAILED at %s:%d: %s\n", __FILE__, __LINE__, #expr); std::abort(); } } while (0)

#include <cstdio>
#include <cstring>
#include <string>

#include "lifted_csffw.h"
#include "mali_kbase_backend_abi.h"
#include "panthor2kbase/output_trace.h"
#include "panthor2kbase/valhall_desc.h"
#include "panthor2kbase/panthor_adapter.h"
#include "panthor2kbase/panthor_backend_abi.h"
#include "panthor2kbase_spec_gen.hpp"
#include "panthor_drm.h"

namespace {

struct ValhallSpd {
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

constexpr uint64_t kMove48 = 0x01ULL;
constexpr uint64_t kMove32 = 0x02ULL;
constexpr uint64_t kWait = 0x03ULL;
constexpr uint64_t kRunCompute = 0x04ULL;
constexpr uint64_t kFinishFragment = 0x0bULL;
constexpr uint64_t kFlushCache2 = 0x24ULL;
constexpr uint64_t kSyncAdd64 = 0x33ULL;
constexpr uint64_t kSyncWait64 = 0x35ULL;
constexpr uint64_t kHeapOp = 0x31ULL;

uint64_t encMove48(uint8_t dst, uint64_t imm48) {
  return (kMove48 << 56) | (static_cast<uint64_t>(dst) << 48) | (imm48 & 0xffffffffffffULL);
}
uint64_t encMove32(uint8_t dst, uint32_t imm32) {
  return (kMove32 << 56) | (static_cast<uint64_t>(dst) << 48) | static_cast<uint64_t>(imm32);
}
uint64_t encWait(uint16_t mask) { return (kWait << 56) | (static_cast<uint64_t>(mask) << 16); }
uint64_t encRunCompute() { return (kRunCompute << 56); }
uint64_t encSyncAdd64Csg(uint8_t addr_r, uint8_t data_r) {
  return (kSyncAdd64 << 56) | (static_cast<uint64_t>(addr_r) << 40) |
         (static_cast<uint64_t>(data_r) << 32) | (2ULL << 1);  // scope = CSG (2)
}
uint64_t encSyncWait64(uint8_t addr_r, uint8_t data_r) {
  return (kSyncWait64 << 56) | (static_cast<uint64_t>(addr_r) << 40) |
         (static_cast<uint64_t>(data_r) << 32);
}
uint64_t encHeapOpVtEnd() { return (kHeapOp << 56) | (1ULL << 32); }
uint64_t encFinishFragInc() { return (kFinishFragment << 56) | 1ULL; }

struct KbaseHookCtx {
  OutputTraceRecorder *rec = nullptr;
  uint64_t seq = 0;
};

bool kbaseDiffReadMemCb(uint64_t gpu_va, void *dst, size_t len, void *ud) {
  auto *st = static_cast<const struct csffw_emu_state *>(ud);
  if (!st || !st->translate_va_fn || !dst || len == 0U) return false;
  const void *src = st->translate_va_fn(gpu_va, len, st->translate_va_user);
  if (!src) return false;
  std::memcpy(dst, src, len);
  return true;
}

void kbaseGpuRunHook(struct csffw_emu_state *st, const MaliCsfGpuRunInfo *info, void *ud) {
  auto *ctx = static_cast<KbaseHookCtx *>(ud);
  if (!ctx || !ctx->rec || !info) return;
  OutputShaderDispatchRecord rec{};
  valhall_populate_dispatch_record(st, info, kbaseDiffReadMemCb, st, ++ctx->seq, 1U, 0U, &rec);
  output_trace_record_dispatch(ctx->rec, &rec);
}

template <typename Backend>
void runPanthorWorkload(Backend &b) {
  int fd = b.openDrm("/dev/dri/renderD128", 2, 0);
  CHECK(fd >= 0);

  struct drm_panthor_gpu_info gpu_info{};
  struct drm_panthor_dev_query dq{};
  dq.type = DRM_PANTHOR_DEV_QUERY_GPU_INFO;
  dq.size = sizeof(gpu_info);
  dq.pointer = reinterpret_cast<uintptr_t>(&gpu_info);
  CHECK(b.ioctlDrm(fd, DRM_IOCTL_PANTHOR_DEV_QUERY, &dq) == 0);
  CHECK(gpu_info.gpu_id != 0);

  struct drm_panthor_vm_create vc{};
  vc.user_va_range = 1ULL << 40;
  CHECK(b.ioctlDrm(fd, DRM_IOCTL_PANTHOR_VM_CREATE, &vc) == 0);

  // Allocate 3 BOs: BO1 = Valhall ISA shader, BO2 = SPD descriptor, BO3 = CSF command stream.
  auto allocAndBind = [&](uint64_t size, uint64_t va, uint32_t *out_handle) -> void * {
    struct drm_panthor_bo_create bc{};
    bc.size = size;
    bc.exclusive_vm_id = vc.id;
    CHECK(b.ioctlDrm(fd, DRM_IOCTL_PANTHOR_BO_CREATE, &bc) == 0);
    *out_handle = bc.handle;

    struct drm_panthor_bo_mmap_offset mo{};
    mo.handle = bc.handle;
    CHECK(b.ioctlDrm(fd, DRM_IOCTL_PANTHOR_BO_MMAP_OFFSET, &mo) == 0);
    void *ptr = b.mmapDrm(nullptr, bc.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, static_cast<int64_t>(mo.offset));
    CHECK(ptr != MAP_FAILED && ptr != nullptr);

    struct drm_panthor_vm_bind_op op{};
    op.flags = DRM_PANTHOR_VM_BIND_OP_TYPE_MAP;
    op.bo_handle = bc.handle;
    op.bo_offset = 0;
    op.va = va;
    op.size = bc.size;
    struct drm_panthor_vm_bind vb{};
    vb.vm_id = vc.id;
    vb.flags = DRM_PANTHOR_VM_BIND_ASYNC;
    vb.ops.stride = sizeof(op);
    vb.ops.count = 1;
    vb.ops.array = reinterpret_cast<uintptr_t>(&op);
    CHECK(b.ioctlDrm(fd, DRM_IOCTL_PANTHOR_VM_BIND, &vb) == 0);
    return ptr;
  };

  constexpr uint64_t kShaderVa = 0x10000000ULL;
  constexpr uint64_t kSpdVa = 0x10010000ULL;
  constexpr uint64_t kStreamVa = 0x10020000ULL;

  uint32_t bo_shader = 0, bo_spd = 0, bo_stream = 0;
  auto *shader_cpu = static_cast<uint64_t *>(allocAndBind(4096, kShaderVa, &bo_shader));
  auto *spd_cpu = static_cast<ValhallSpd *>(allocAndBind(4096, kSpdVa, &bo_spd));
  auto *stream_cpu = static_cast<uint64_t *>(allocAndBind(4096, kStreamVa, &bo_stream));

  // Populate realistic 64-bit Valhall ISA object code (4 instructions = 32 bytes).
  shader_cpu[0] = 0x9100000000000001ULL;  // MOV.i32 r0, #1
  shader_cpu[1] = 0x9800000000000002ULL;  // IADD_IMM.i32 r0, r0, #2
  shader_cpu[2] = 0xb000000000000003ULL;  // FMA.f32 r1, r0, r0, r1
  shader_cpu[3] = 0x6900000000000000ULL;  // ST_BUFFER.i32 [out], r0

  std::memset(spd_cpu, 0, sizeof(ValhallSpd));
  spd_cpu->shader_va = kShaderVa;
  spd_cpu->shader_size = 32U;
  spd_cpu->nr_registers = 16U;
  spd_cpu->workgroup_x = 8U;
  spd_cpu->workgroup_y = 4U;
  spd_cpu->workgroup_z = 1U;

  // Build CSF stream exercising: MOVE48(SPD), WG dims, RUN_COMPUTE, MOVE32+FLUSH_CACHE2,
  // HEAP_OPERATION(VT_END), FINISH_FRAGMENT(inc=1), WAIT+SYNC_WAIT64, SYNC_ADD64(CSG).
  size_t n = 0;
  stream_cpu[n++] = encMove48(22, kSpdVa);
  stream_cpu[n++] = encMove32(37, 8);
  stream_cpu[n++] = encMove32(38, 4);
  stream_cpu[n++] = encMove32(39, 1);
  stream_cpu[n++] = encRunCompute();
  stream_cpu[n++] = encMove32(66, 0);
  stream_cpu[n++] = (kFlushCache2 << 56) | (66ULL << 40);
  stream_cpu[n++] = encHeapOpVtEnd();
  stream_cpu[n++] = encFinishFragInc();
  stream_cpu[n++] = encWait(0x0001);
  stream_cpu[n++] = encSyncWait64(8, 34);
  stream_cpu[n++] = encSyncAdd64Csg(8, 34);

  struct drm_panthor_tiler_heap_create hc{};
  hc.vm_id = vc.id;
  hc.initial_chunk_count = 2;
  hc.chunk_size = 1048576;
  hc.max_chunks = 16;
  hc.target_in_flight = 65535;
  CHECK(b.ioctlDrm(fd, DRM_IOCTL_PANTHOR_TILER_HEAP_CREATE, &hc) == 0);

  struct drm_panthor_queue_create qcreate[2] = {};
  qcreate[0].priority = 1; qcreate[0].ringbuf_size = 65536;
  qcreate[1].priority = 1; qcreate[1].ringbuf_size = 65536;
  struct drm_panthor_group_create gc{};
  gc.vm_id = vc.id;
  gc.queues.stride = sizeof(qcreate[0]);
  gc.queues.count = 2;
  gc.queues.array = reinterpret_cast<uintptr_t>(qcreate);
  gc.max_compute_cores = 7;
  gc.max_fragment_cores = 7;
  gc.max_tiler_cores = 1;
  gc.compute_core_mask = 0x7f;
  gc.fragment_core_mask = 0x7f;
  gc.tiler_core_mask = 0x1;
  CHECK(b.ioctlDrm(fd, DRM_IOCTL_PANTHOR_GROUP_CREATE, &gc) == 0);

  struct drm_syncobj_create sc{};
  CHECK(b.ioctlDrm(fd, DRM_IOCTL_SYNCOBJ_CREATE, &sc) == 0);

  struct drm_panthor_sync_op sop{};
  sop.flags = DRM_PANTHOR_SYNC_OP_SIGNAL | DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_SYNCOBJ;
  sop.handle = sc.handle;
  struct drm_panthor_queue_submit qsub{};
  qsub.queue_index = 0;
  qsub.stream_size = static_cast<uint32_t>(n * sizeof(uint64_t));
  qsub.stream_addr = kStreamVa;
  qsub.syncs.stride = sizeof(sop);
  qsub.syncs.count = 1;
  qsub.syncs.array = reinterpret_cast<uintptr_t>(&sop);

  struct drm_panthor_group_submit gsub{};
  gsub.group_handle = gc.group_handle;
  gsub.queue_submits.stride = sizeof(qsub);
  gsub.queue_submits.count = 1;
  gsub.queue_submits.array = reinterpret_cast<uintptr_t>(&qsub);
  CHECK(b.ioctlDrm(fd, DRM_IOCTL_PANTHOR_GROUP_SUBMIT, &gsub) == 0);

  struct drm_panthor_group_destroy gd{gc.group_handle, 0};
  CHECK(b.ioctlDrm(fd, DRM_IOCTL_PANTHOR_GROUP_DESTROY, &gd) == 0);
  struct drm_panthor_tiler_heap_destroy hd{hc.handle, 0};
  CHECK(b.ioctlDrm(fd, DRM_IOCTL_PANTHOR_TILER_HEAP_DESTROY, &hd) == 0);
  struct drm_panthor_vm_destroy vd{vc.id, 0};
  CHECK(b.ioctlDrm(fd, DRM_IOCTL_PANTHOR_VM_DESTROY, &vd) == 0);
  CHECK(b.closeDrm(fd) == 0);
}

struct PanthorEmuWrapper {
  const PanthorBackendOps *ops;
  int openDrm(const char *p, int f, unsigned int m) { return ops->open_drm(p, f, m); }
  int closeDrm(int fd) { return ops->close_drm(fd); }
  int ioctlDrm(int fd, unsigned long r, void *a) { return ops->ioctl_drm(fd, r, a); }
  void *mmapDrm(void *a, size_t l, int pr, int fl, int fd, int64_t o) { return ops->mmap_drm(a, l, pr, fl, fd, o); }
};

}  // namespace

int main(int argc, char **argv) {
  if (argc < 3) {
    std::fprintf(stderr, "Usage: %s <libmali_kbase_emu_stub.so> <out_dir>\n", argv[0]);
    return 2;
  }
  const std::string stub_path = argv[1];
  const std::string out_dir = argv[2];

  // Path 1: panthor_emu
  panthor_emu_reset_all();
  const PanthorBackendOps *pops = panthor_emu_default_ops();
  OutputTraceRecorder *rec_p = output_trace_create("path1_panthor_emu", pops->backend_name);
  pops->attach_trace_recorder(rec_p);
  PanthorEmuWrapper pwrap{pops};
  runPanthorWorkload(pwrap);
  PanthorEmuStats pstats{};
  pops->get_stats(&pstats);
  CHECK(pstats.run_compute_dispatches == 1);
  const std::string p_trace = out_dir + "/trace_panthor.jsonl";
  CHECK(output_trace_flush_jsonl(rec_p, p_trace.c_str()) == 0);
  output_trace_destroy(rec_p);
  std::printf("[Path 1: panthor_emu] ioctls=%llu compute_dispatches=%llu csf_insns=%llu\n",
              static_cast<unsigned long long>(pstats.ioctl_calls),
              static_cast<unsigned long long>(pstats.run_compute_dispatches),
              static_cast<unsigned long long>(pstats.csf_insns_executed));

  // Path 2: panthor2kbase(profile) -> libmali_kbase_emu_stub.so
  void *dl = dlopen(stub_path.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (!dl) {
    std::fprintf(stderr, "dlopen(%s) failed: %s\n", stub_path.c_str(), dlerror());
    return 1;
  }
  using GetOpsFn = const MaliKbaseBackendOps *(*)();
  using SetHookFn = void (*)(MaliCsfGpuRunHookFn, void *);
  auto get_ops = reinterpret_cast<GetOpsFn>(dlsym(dl, "mali_kbase_backend_default_ops"));
  auto set_hook = reinterpret_cast<SetHookFn>(dlsym(dl, "mali_kbase_stub_rt_set_gpu_run_hook"));
  CHECK(get_ops && set_hook);
  const MaliKbaseBackendOps *kops = get_ops();

  for (const char *prof_name : {"mt6878_r44p1_v1_21", "gs201_r47p0_v1_24", "husky_r54p1_v1_38"}) {
    const panthor2kbase::TargetConfig *cfg = panthor2kbase::gen::lookupBuiltinProfile(prof_name);
    CHECK(cfg != nullptr);
    OutputTraceRecorder *rec_k = output_trace_create("path2_panthor2kbase", prof_name);
    KbaseHookCtx hctx{rec_k, 0};
    set_hook(kbaseGpuRunHook, &hctx);

    panthor2kbase::PanthorToKbaseAdapter adapter(*cfg, kops, rec_k);
    runPanthorWorkload(adapter);

    const std::string k_trace = out_dir + "/trace_kbase_" + prof_name + ".jsonl";
    CHECK(output_trace_flush_jsonl(rec_k, k_trace.c_str()) == 0);
    std::printf("[Path 2: %s] kbase_ioctls=%llu sync_upgrades=%llu heap_rewrites=%llu dispatches=%llu\n",
                prof_name,
                static_cast<unsigned long long>(adapter.totalKbaseIoctls()),
                static_cast<unsigned long long>(adapter.totalCsfSyncUpgrades()),
                static_cast<unsigned long long>(adapter.totalTilerHeapRewrites()),
                static_cast<unsigned long long>(hctx.seq));
    CHECK(hctx.seq == 1);
    output_trace_destroy(rec_k);
  }
  set_hook(nullptr, nullptr);
  dlclose(dl);
  return 0;
}
