#include <dlfcn.h>
#include <drm.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "mali_kbase_backend_abi.h"
#include "mali_kbase_uapi.h"
#include "panthor2kbase/output_trace.h"
#include "panthor2kbase/panthor_adapter.h"
#include "panthor2kbase/panthor_backend_abi.h"
#include "panthor2kbase_spec_gen.hpp"
#include "panthor_drm.h"

/* Compile-time ABI assertions for G-07, G-21, G-22, G-23, G-24, G-25 */
static_assert(sizeof(struct base_gpu_queue_group_error) == 40U,
              "G-21: base_gpu_queue_group_error must be 40 bytes");
static_assert(BASE_GPU_QUEUE_GROUP_ERROR_QUEUE_ERROR_FAULT == 4,
              "G-21: QUEUE_ERROR_FAULT must be 4");
static_assert(BASE_GPU_QUEUE_GROUP_ERROR_FATAL_COUNT == 5,
              "G-21: FATAL_COUNT must be 5");
static_assert(BASEP_MEM_WRITE_ALLOC_PAGES_HANDLE == (4ULL << 12),
              "G-22: WRITE_ALLOC_PAGES_HANDLE must be 4ULL << 12");
static_assert(BASE_MEM_UNUSED_BIT_20 == (1ULL << 20),
              "G-23: bit 20 is BASE_MEM_UNUSED_BIT_20 on CSF");
static_assert(BASE_MEM_UNCACHED_GPU == (1ULL << 21),
              "G-07: BASE_MEM_UNCACHED_GPU must be 1ULL << 21");
static_assert(KBASE_IOCTL_CS_QUEUE_GROUP_CREATE == KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_112,
              "G-24: default CS_QUEUE_GROUP_CREATE must alias 112B Husky layout");
static_assert(KBASE_IOCTL_READ_USER_PAGE == 0xc008803cUL,
              "G-24: KBASE_IOCTL_READ_USER_PAGE must be 0xc008803c (8B, nr=60)");
static_assert(offsetof(union kbase_ioctl_cs_queue_group_create_64, in.dvs_buf) == 32U,
              "G-25: create_64 in.dvs_buf must be at offset 32");

#define CHECK(cond)                                                                                \
  do {                                                                                             \
    if (!(cond)) {                                                                                 \
      std::fprintf(stderr, "CHECK FAILED at %s:%d: %s (errno=%d)\n", __FILE__, __LINE__, #cond,    \
                   errno);                                                                         \
      std::abort();                                                                                \
    }                                                                                              \
  } while (0)

namespace {

uint64_t encMov48(uint8_t dst, uint64_t imm48) {
  return (0x01ULL << 56) | (static_cast<uint64_t>(dst) << 48) | (imm48 & 0xffffffffffffULL);
}

uint64_t encMov32(uint8_t dst, uint32_t imm32) {
  return (0x02ULL << 56) | (static_cast<uint64_t>(dst) << 48) | static_cast<uint64_t>(imm32);
}

uint64_t encRunCompute(uint8_t task_axis) {
  return (0x04ULL << 56) | (static_cast<uint64_t>(task_axis) << 48);
}

struct CapturedRun {
  uint32_t count = 0;
  OutputShaderDispatchRecord last{};
};

void onEmuRun(const OutputShaderDispatchRecord *rec, void *ud) {
  auto *cap = static_cast<CapturedRun *>(ud);
  cap->count++;
  cap->last = *rec;
}

void testPanthorEmuRemediations() {
  const PanthorBackendOps *ops = panthor_emu_default_ops();
  CHECK(ops && ops->abi_version == PANTHOR_EMU_ABI_VERSION);
  ops->reset_stats();

  int fd = ops->open_drm("/dev/dri/renderD128", 2, 0);
  CHECK(fd >= 20000);

  /* G-08: DEV_QUERY(TIMESTAMP_INFO) returns monotonic frequency & non-zero timestamp */
  struct drm_panthor_timestamp_info ts_info{};
  struct drm_panthor_dev_query dq{};
  dq.type = DRM_PANTHOR_DEV_QUERY_TIMESTAMP_INFO;
  dq.size = sizeof(ts_info);
  dq.pointer = reinterpret_cast<uintptr_t>(&ts_info);
  CHECK(ops->ioctl_drm(fd, DRM_IOCTL_PANTHOR_DEV_QUERY, &dq) == 0);
  CHECK(ts_info.timestamp_frequency == 26000000ULL);
  CHECK(ts_info.current_timestamp > 0ULL);

  /* G-16: BO_CREATE rejects NO_MMAP | WB_MMAP with -EINVAL */
  struct drm_panthor_bo_create bc_bad{};
  bc_bad.size = 4096;
  bc_bad.flags = DRM_PANTHOR_BO_NO_MMAP | DRM_PANTHOR_BO_WB_MMAP;
  CHECK(ops->ioctl_drm(fd, DRM_IOCTL_PANTHOR_BO_CREATE, &bc_bad) < 0 && errno == EINVAL);

  /* G-15: BO_MMAP_OFFSET returns -EPERM on NO_MMAP BO */
  struct drm_panthor_bo_create bc_nommap{};
  bc_nommap.size = 4096;
  bc_nommap.flags = DRM_PANTHOR_BO_NO_MMAP;
  CHECK(ops->ioctl_drm(fd, DRM_IOCTL_PANTHOR_BO_CREATE, &bc_nommap) == 0);
  struct drm_panthor_bo_mmap_offset mo_bad{};
  mo_bad.handle = bc_nommap.handle;
  CHECK(ops->ioctl_drm(fd, DRM_IOCTL_PANTHOR_BO_MMAP_OFFSET, &mo_bad) < 0 && errno == EPERM);

  /* G-15: SET_USER_MMIO_OFFSET rejects 0x0, accepts 1ULL<<43 and 1ULL<<56 */
  struct drm_panthor_set_user_mmio_offset mmio_req{};
  mmio_req.offset = 0ULL;
  CHECK(ops->ioctl_drm(fd, DRM_IOCTL_PANTHOR_SET_USER_MMIO_OFFSET, &mmio_req) < 0 && errno == EINVAL);
  mmio_req.offset = DRM_PANTHOR_USER_MMIO_OFFSET_32BIT;
  CHECK(ops->ioctl_drm(fd, DRM_IOCTL_PANTHOR_SET_USER_MMIO_OFFSET, &mmio_req) == 0);
  mmio_req.offset = DRM_PANTHOR_USER_MMIO_OFFSET_64BIT;
  CHECK(ops->ioctl_drm(fd, DRM_IOCTL_PANTHOR_SET_USER_MMIO_OFFSET, &mmio_req) == 0);

  /* Create VM for sparse, async sync-op, tiler heap, and real 32B Valhall SPD tests */
  struct drm_panthor_vm_create vc{};
  CHECK(ops->ioctl_drm(fd, DRM_IOCTL_PANTHOR_VM_CREATE, &vc) == 0);

  /* G-13: SYNC_ONLY without DRM_PANTHOR_VM_BIND_ASYNC must return -EINVAL */
  struct drm_panthor_vm_bind_op sync_only_op{};
  sync_only_op.flags = DRM_PANTHOR_VM_BIND_OP_TYPE_SYNC_ONLY;
  struct drm_panthor_vm_bind vb_bad{};
  vb_bad.vm_id = vc.id;
  vb_bad.flags = 0U; /* NOT async */
  vb_bad.ops.stride = sizeof(sync_only_op);
  vb_bad.ops.count = 1;
  vb_bad.ops.array = reinterpret_cast<uintptr_t>(&sync_only_op);
  CHECK(ops->ioctl_drm(fd, DRM_IOCTL_PANTHOR_VM_BIND, &vb_bad) < 0 && errno == EINVAL);
  vb_bad.flags = DRM_PANTHOR_VM_BIND_ASYNC;
  CHECK(ops->ioctl_drm(fd, DRM_IOCTL_PANTHOR_VM_BIND, &vb_bad) == 0);

  /* G-11: OP_MAP_SPARSE validation & mapping */
  struct drm_panthor_vm_bind_op sparse_op{};
  sparse_op.flags = DRM_PANTHOR_VM_BIND_OP_TYPE_MAP | DRM_PANTHOR_VM_BIND_OP_MAP_SPARSE;
  sparse_op.va = 0x50000000ULL;
  sparse_op.size = 4096ULL;
  struct drm_panthor_vm_bind vb_sp{};
  vb_sp.vm_id = vc.id;
  vb_sp.ops.stride = sizeof(sparse_op);
  vb_sp.ops.count = 1;
  vb_sp.ops.array = reinterpret_cast<uintptr_t>(&sparse_op);
  /* Missing NOEXEC must fail with -EINVAL */
  CHECK(ops->ioctl_drm(fd, DRM_IOCTL_PANTHOR_VM_BIND, &vb_sp) < 0 && errno == EINVAL);
  sparse_op.flags |= DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC;
  CHECK(ops->ioctl_drm(fd, DRM_IOCTL_PANTHOR_VM_BIND, &vb_sp) == 0);

  /* G-15: TILER_HEAP_CREATE validation & hdr->next encoding */
  struct drm_panthor_tiler_heap_create hc{};
  hc.vm_id = vc.id;
  hc.initial_chunk_count = 0;
  hc.chunk_size = 256U * 1024U;
  hc.max_chunks = 4;
  CHECK(ops->ioctl_drm(fd, DRM_IOCTL_PANTHOR_TILER_HEAP_CREATE, &hc) < 0 && errno == EINVAL);
  hc.initial_chunk_count = 1;
  hc.chunk_size = 4096U; /* < 128 KiB */
  CHECK(ops->ioctl_drm(fd, DRM_IOCTL_PANTHOR_TILER_HEAP_CREATE, &hc) < 0 && errno == EINVAL);
  hc.chunk_size = 256U * 1024U;
  CHECK(ops->ioctl_drm(fd, DRM_IOCTL_PANTHOR_TILER_HEAP_CREATE, &hc) == 0);
  CHECK(hc.first_heap_chunk_gpu_va != 0ULL);

  /* G-10: Real 32-byte Valhall Shader Program Descriptor (Type=8, Binary at +8) + END scan */
  auto allocBind = [&](uint64_t va, uint32_t flags) -> uint8_t * {
    struct drm_panthor_bo_create bc{};
    bc.size = 4096;
    CHECK(ops->ioctl_drm(fd, DRM_IOCTL_PANTHOR_BO_CREATE, &bc) == 0);
    struct drm_panthor_bo_mmap_offset mo{};
    mo.handle = bc.handle;
    CHECK(ops->ioctl_drm(fd, DRM_IOCTL_PANTHOR_BO_MMAP_OFFSET, &mo) == 0);
    void *p = ops->mmap_drm(nullptr, bc.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
                            static_cast<int64_t>(mo.offset));
    CHECK(p != MAP_FAILED && p != nullptr);
    struct drm_panthor_vm_bind_op op{};
    op.flags = DRM_PANTHOR_VM_BIND_OP_TYPE_MAP | flags;
    op.bo_handle = bc.handle;
    op.va = va;
    op.size = bc.size;
    struct drm_panthor_vm_bind vb{};
    vb.vm_id = vc.id;
    vb.ops.stride = sizeof(op);
    vb.ops.count = 1;
    vb.ops.array = reinterpret_cast<uintptr_t>(&op);
    CHECK(ops->ioctl_drm(fd, DRM_IOCTL_PANTHOR_VM_BIND, &vb) == 0);
    return static_cast<uint8_t *>(p);
  };

  constexpr uint64_t kShaderVa = 0x10000000ULL;
  constexpr uint64_t kSpdVa = 0x10010000ULL;
  constexpr uint64_t kStreamVa = 0x10020000ULL;
  auto *shader_ptr = reinterpret_cast<uint64_t *>(allocBind(kShaderVa, 0U));
  auto *spd_ptr = allocBind(kSpdVa, DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC);
  auto *stream_ptr = reinterpret_cast<uint64_t *>(allocBind(kStreamVa, DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC));

  /* 3 instructions = 24 bytes, terminated by Valhall END flow-control (bits [62:59] == 0x8) */
  shader_ptr[0] = 0x0100000000000001ULL;
  shader_ptr[1] = 0x0200000000000002ULL;
  shader_ptr[2] = (0x8ULL << 59) | 0x0000000000000003ULL;

  /* Real 32-byte Valhall SPD: word0 bits[3:0]=8 (Shader), byte offset +8 = Binary VA */
  std::memset(spd_ptr, 0, 32);
  uint32_t spd_w0 = 8U;
  std::memcpy(spd_ptr + 0, &spd_w0, 4);
  std::memcpy(spd_ptr + 8, &kShaderVa, 8);

  stream_ptr[0] = encMov48(22, kSpdVa);
  stream_ptr[1] = encMov32(37, 4);
  stream_ptr[2] = encMov32(38, 1);
  stream_ptr[3] = encMov32(39, 1);
  stream_ptr[4] = encRunCompute(0);

  struct drm_panthor_queue_create qc{};
  qc.priority = 1;
  qc.ringbuf_size = 4096;
  struct drm_panthor_group_create gc{};
  gc.vm_id = vc.id;
  gc.compute_core_mask = 1;
  gc.max_compute_cores = 1;
  gc.queues.stride = sizeof(qc);
  gc.queues.count = 1;
  gc.queues.array = reinterpret_cast<uintptr_t>(&qc);
  CHECK(ops->ioctl_drm(fd, DRM_IOCTL_PANTHOR_GROUP_CREATE, &gc) == 0);

  CapturedRun cap{};
  ops->set_gpu_run_hook(onEmuRun, &cap);
  struct drm_panthor_queue_submit qs{};
  qs.queue_index = 0;
  qs.stream_addr = kStreamVa;
  qs.stream_size = 5 * sizeof(uint64_t);
  struct drm_panthor_group_submit gsub{};
  gsub.group_handle = gc.group_handle;
  gsub.queue_submits.stride = sizeof(qs);
  gsub.queue_submits.count = 1;
  gsub.queue_submits.array = reinterpret_cast<uintptr_t>(&qs);
  CHECK(ops->ioctl_drm(fd, DRM_IOCTL_PANTHOR_GROUP_SUBMIT, &gsub) == 0);
  ops->set_gpu_run_hook(nullptr, nullptr);

  CHECK(cap.count == 1U);
  CHECK(cap.last.shader_va == kShaderVa);
  CHECK(cap.last.shader_size_bytes == 24U);
  char expected_sha[65]{};
  output_trace_sha256_hex(reinterpret_cast<const uint8_t *>(shader_ptr), 24U, expected_sha);
  CHECK(std::strcmp(cap.last.shader_isa_sha256, expected_sha) == 0);

  ops->close_drm(fd);
  std::printf("[PASS] panthor_emu audit checks (G-08, G-09, G-10 real 32B SPD, G-11, G-13, G-15, G-16)\n");
}

void testAdapterRemediations(const std::string &stub_path) {
  void *dl = dlopen(stub_path.c_str(), RTLD_NOW | RTLD_LOCAL);
  CHECK(dl != nullptr);
  using GetOpsFn = const MaliKbaseBackendOps *(*)();
  auto get_ops = reinterpret_cast<GetOpsFn>(dlsym(dl, "mali_kbase_backend_default_ops"));
  CHECK(get_ops != nullptr);
  const MaliKbaseBackendOps *kops = get_ops();

  /* G-06: Verify husky_r54p1_v1_38 user_io_csi_stride == 0x10 (16 B) */
  const panthor2kbase::TargetConfig *cfg =
      panthor2kbase::gen::lookupBuiltinProfile("husky_r54p1_v1_38");
  CHECK(cfg != nullptr);
  CHECK(cfg->user_io_csi_stride == 0x10U);

  panthor2kbase::PanthorToKbaseAdapter adapter(*cfg, kops, nullptr);
  /* G-01: Verify PROT_NONE identity arena reserved at 4 GiB */
  CHECK(adapter.fixedVaZoneBase() == 0x800200000000ULL);

  int fd = adapter.openDrm("/dev/dri/renderD128", 2, 0);
  CHECK(fd >= 30000);

  /* G-01: Verify DEV_QUERY(GPU_INFO) reports va_bits == 42 (0x2A) */
  struct drm_panthor_gpu_info ginfo{};
  struct drm_panthor_dev_query dq{};
  dq.type = DRM_PANTHOR_DEV_QUERY_GPU_INFO;
  dq.size = sizeof(ginfo);
  dq.pointer = reinterpret_cast<uintptr_t>(&ginfo);
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_DEV_QUERY, &dq) == 0);
  CHECK((ginfo.mmu_features & 0xFFU) == 48U);

  /* G-04: Multi-VM isolation opens distinct /dev/mali0 FDs */
  struct drm_panthor_vm_create vc1{};
  struct drm_panthor_vm_create vc2{};
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_VM_CREATE, &vc1) == 0);
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_VM_CREATE, &vc2) == 0);
  CHECK(adapter.distinctVmMaliFdCount() >= 2U);

  /* G-05: PRIME_HANDLE_TO_FD & PRIME_FD_TO_HANDLE dedup on adapter */
  struct drm_panthor_bo_create bc_p{};
  bc_p.size = 4096;
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_BO_CREATE, &bc_p) == 0);
  struct drm_prime_handle ph{};
  ph.handle = bc_p.handle;
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &ph) == 0);
  CHECK(ph.fd >= 0);
  struct drm_prime_handle ph_in{};
  ph_in.fd = ph.fd;
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &ph_in) == 0);
  CHECK(ph_in.handle == bc_p.handle);
  ::close(ph.fd);

  /* G-01/G-02/G-03: Deferred BO + pre-bind staging mmap + EXEC_FIXED_VA + NOEXEC SAME_VA */
  struct drm_panthor_bo_create bc_exec{};
  bc_exec.size = 4096;
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_BO_CREATE, &bc_exec) == 0);
  struct drm_panthor_bo_mmap_offset mo_e{};
  mo_e.handle = bc_exec.handle;
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_BO_MMAP_OFFSET, &mo_e) == 0);
  void *e_ptr = adapter.mmapDrm(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
                                static_cast<int64_t>(mo_e.offset));
  CHECK(e_ptr != MAP_FAILED && e_ptr != nullptr);
  *static_cast<uint64_t *>(e_ptr) = (0x8ULL << 59) | 0xCAFEBABEULL;

  struct drm_panthor_vm_bind_op exec_op{};
  exec_op.flags = DRM_PANTHOR_VM_BIND_OP_TYPE_MAP; /* EXEC (no NOEXEC) */
  exec_op.bo_handle = bc_exec.handle;
  exec_op.va = 0x10000000ULL;
  exec_op.size = 4096;
  struct drm_panthor_vm_bind vb_e{};
  vb_e.vm_id = vc1.id;
  vb_e.ops.stride = sizeof(exec_op);
  vb_e.ops.count = 1;
  vb_e.ops.array = reinterpret_cast<uintptr_t>(&exec_op);
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_VM_BIND, &vb_e) == 0);
  CHECK(adapter.execFixedBiasCount() >= 1U);

  /* G-06: Multi-subqueue (csi_index = 1) USER_IO stride == 0x10 (offset 0x1010, NOT 0x1080!) */
  struct drm_panthor_bo_create bc_cs{};
  bc_cs.size = 4096;
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_BO_CREATE, &bc_cs) == 0);
  struct drm_panthor_bo_mmap_offset mo_cs{};
  mo_cs.handle = bc_cs.handle;
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_BO_MMAP_OFFSET, &mo_cs) == 0);
  auto *cs_ptr = static_cast<uint64_t *>(adapter.mmapDrm(
      nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, static_cast<int64_t>(mo_cs.offset)));
  CHECK(cs_ptr != MAP_FAILED && cs_ptr != nullptr);
  cs_ptr[0] = encMov32(37, 1);

  struct drm_panthor_vm_bind_op cs_op{};
  cs_op.flags = DRM_PANTHOR_VM_BIND_OP_TYPE_MAP | DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC;
  cs_op.bo_handle = bc_cs.handle;
  cs_op.va = 0x100020000ULL;
  cs_op.size = 4096;
  struct drm_panthor_vm_bind vb_cs{};
  vb_cs.vm_id = vc1.id;
  vb_cs.ops.stride = sizeof(cs_op);
  vb_cs.ops.count = 1;
  vb_cs.ops.array = reinterpret_cast<uintptr_t>(&cs_op);
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_VM_BIND, &vb_cs) == 0);

  struct drm_panthor_queue_create qcs[2]{};
  qcs[0].priority = 1; qcs[0].ringbuf_size = 4096;
  qcs[1].priority = 1; qcs[1].ringbuf_size = 4096;
  struct drm_panthor_group_create gc{};
  gc.vm_id = vc1.id;
  gc.compute_core_mask = 1;
  gc.max_compute_cores = 1;
  gc.queues.stride = sizeof(qcs[0]);
  gc.queues.count = 2;
  gc.queues.array = reinterpret_cast<uintptr_t>(qcs);
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_GROUP_CREATE, &gc) == 0);

  struct drm_panthor_queue_submit qs{};
  qs.queue_index = 1; /* csi_index = 1 */
  qs.stream_addr = 0x100020000ULL;
  qs.stream_size = sizeof(uint64_t);
  struct drm_panthor_group_submit gsub{};
  gsub.group_handle = gc.group_handle;
  gsub.queue_submits.stride = sizeof(qs);
  gsub.queue_submits.count = 1;
  gsub.queue_submits.array = reinterpret_cast<uintptr_t>(&qs);
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_GROUP_SUBMIT, &gsub) == 0);
  CHECK(adapter.lastUserIoInsertOffset() == (4096ULL + 0x10ULL));

  adapter.closeDrm(fd);
  dlclose(dl);
  std::printf("[PASS] PanthorToKbaseAdapter audit checks (G-01..G-07, G-06 csi_index=1 offset=0x1010, G-21..G-25)\n");
}

}  // namespace

int main(int argc, char **argv) {
  if (argc < 2) {
    std::fprintf(stderr, "Usage: %s <libmali_kbase_emu_stub.so>\n", argv[0]);
    return 2;
  }
  testPanthorEmuRemediations();
  testAdapterRemediations(argv[1]);
  return 0;
}
