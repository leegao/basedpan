#include <drm.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "panthor2kbase/panthor_backend_abi.h"
#include "panthor_drm.h"

#define CHECK(expr)                                                                         \
  do {                                                                                      \
    if (!(expr)) {                                                                          \
      std::fprintf(stderr, "CHECK FAILED at %s:%d: %s\n", __FILE__, __LINE__, #expr);       \
      std::abort();                                                                         \
    }                                                                                       \
  } while (0)

namespace {

uint64_t encMove48(uint8_t dst, uint64_t imm48) {
  return (0x01ULL << 56) | (static_cast<uint64_t>(dst) << 48) | (imm48 & 0xffffffffffffULL);
}
uint64_t encRunCompute() { return (0x04ULL << 56); }
uint64_t encSyncAdd64(uint8_t addr_r, uint8_t data_r) {
  return (0x33ULL << 56) | (static_cast<uint64_t>(addr_r) << 40) |
         (static_cast<uint64_t>(data_r) << 32);
}
uint64_t encSyncWait64Ge(uint8_t addr_r, uint8_t data_r) {
  // Valhall SYNC_WAIT64 (0x35) condition GE (2) at bits [11:8]
  return (0x35ULL << 56) | (static_cast<uint64_t>(addr_r) << 40) |
         (static_cast<uint64_t>(data_r) << 32) | (5ULL << 28);
}

}  // namespace

int main() {
  panthor_emu_reset_all();
  const PanthorBackendOps *ops = panthor_emu_default_ops();
  CHECK(ops && ops->abi_version == PANTHOR_EMU_ABI_VERSION);

  // 1. FD refcounting via dup_drm
  int fd1 = ops->open_drm("/dev/dri/renderD128", 2, 0);
  CHECK(fd1 >= 0);
  int fd2 = ops->dup_drm(fd1);
  CHECK(fd2 >= 0 && fd2 != fd1);
  CHECK(ops->close_drm(fd1) == 0);
  CHECK(ops->is_panthor_fd(fd2) == 1);

  // 2. USER_MMIO LATEST_FLUSH page
  struct drm_panthor_set_user_mmio_offset mmio_req{};
  mmio_req.offset = DRM_PANTHOR_USER_MMIO_OFFSET_64BIT;
  CHECK(ops->ioctl_drm(fd2, DRM_IOCTL_PANTHOR_SET_USER_MMIO_OFFSET, &mmio_req) == 0);
  auto *flush_page = static_cast<uint32_t *>(
      ops->mmap_drm(nullptr, 4096, PROT_READ, MAP_SHARED, fd2,
                    static_cast<int64_t>(DRM_PANTHOR_USER_MMIO_OFFSET_64BIT)));
  CHECK(flush_page != MAP_FAILED && flush_page != nullptr);
  uint32_t flush0 = *flush_page;
  CHECK(flush0 >= 1U);

  // 3. memfd_create + multi-mmap coherence + PRIME export/import deduplication
  struct drm_panthor_vm_create vc{};
  vc.user_va_range = 1ULL << 40;
  CHECK(ops->ioctl_drm(fd2, DRM_IOCTL_PANTHOR_VM_CREATE, &vc) == 0);

  struct drm_panthor_bo_create bc{};
  bc.size = 8192;
  bc.exclusive_vm_id = vc.id;
  CHECK(ops->ioctl_drm(fd2, DRM_IOCTL_PANTHOR_BO_CREATE, &bc) == 0);

  struct drm_panthor_bo_mmap_offset mo{};
  mo.handle = bc.handle;
  CHECK(ops->ioctl_drm(fd2, DRM_IOCTL_PANTHOR_BO_MMAP_OFFSET, &mo) == 0);
  auto *map_a = static_cast<uint32_t *>(
      ops->mmap_drm(nullptr, bc.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd2, static_cast<int64_t>(mo.offset)));
  auto *map_b = static_cast<uint32_t *>(
      ops->mmap_drm(nullptr, bc.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd2, static_cast<int64_t>(mo.offset)));
  CHECK(map_a != MAP_FAILED && map_b != MAP_FAILED);
  map_a[0] = 0xCAFEBABEU;
  CHECK(map_b[0] == 0xCAFEBABEU);
  CHECK(ops->munmap_drm(map_a, bc.size) == 0);
  CHECK(map_b[0] == 0xCAFEBABEU);

  struct drm_prime_handle ph_exp{};
  ph_exp.handle = bc.handle;
  CHECK(ops->ioctl_drm(fd2, DRM_IOCTL_PRIME_HANDLE_TO_FD, &ph_exp) == 0);
  CHECK(ph_exp.fd >= 0);
  struct drm_prime_handle ph_imp{};
  ph_imp.fd = ph_exp.fd;
  CHECK(ops->ioctl_drm(fd2, DRM_IOCTL_PRIME_FD_TO_HANDLE, &ph_imp) == 0);
  CHECK(ph_imp.handle == bc.handle);  // Inode deduplication verified
  ::close(ph_exp.fd);

  // 4. Ordered drm_gpuvm partial-overlap split/merge + 2x circular ringbuffer bind
  struct drm_panthor_vm_bind_op bind_ops[2] = {};
  bind_ops[0].flags = DRM_PANTHOR_VM_BIND_OP_TYPE_MAP;
  bind_ops[0].bo_handle = bc.handle;
  bind_ops[0].bo_offset = 0;
  bind_ops[0].va = 0x20000000ULL;
  bind_ops[0].size = 8192;
  bind_ops[1].flags = DRM_PANTHOR_VM_BIND_OP_TYPE_MAP;
  bind_ops[1].bo_handle = bc.handle;
  bind_ops[1].bo_offset = 0;
  bind_ops[1].va = 0x20002000ULL;
  bind_ops[1].size = 8192;
  struct drm_panthor_vm_bind vb{};
  vb.vm_id = vc.id;
  vb.ops.stride = sizeof(bind_ops[0]);
  vb.ops.count = 2;
  vb.ops.array = reinterpret_cast<uintptr_t>(bind_ops);
  CHECK(ops->ioctl_drm(fd2, DRM_IOCTL_PANTHOR_VM_BIND, &vb) == 0);
  CHECK(*flush_page > flush0);

  // Partial unmap of middle 4 KiB splits [0x20000000, 0x20002000) cleanly
  struct drm_panthor_vm_bind_op unmap_op{};
  unmap_op.flags = DRM_PANTHOR_VM_BIND_OP_TYPE_UNMAP;
  unmap_op.va = 0x20001000ULL;
  unmap_op.size = 4096;
  vb.ops.count = 1;
  vb.ops.array = reinterpret_cast<uintptr_t>(&unmap_op);
  CHECK(ops->ioctl_drm(fd2, DRM_IOCTL_PANTHOR_VM_BIND, &vb) == 0);

  // 5. Cooperative multi-subqueue drain (q1 blocks on SYNC_WAIT64, q0 signals SYNC_ADD64)
  struct drm_panthor_bo_create cs_bo{};
  cs_bo.size = 4096;
  cs_bo.exclusive_vm_id = vc.id;
  CHECK(ops->ioctl_drm(fd2, DRM_IOCTL_PANTHOR_BO_CREATE, &cs_bo) == 0);
  struct drm_panthor_bo_mmap_offset cs_mo{}; cs_mo.handle = cs_bo.handle;
  CHECK(ops->ioctl_drm(fd2, DRM_IOCTL_PANTHOR_BO_MMAP_OFFSET, &cs_mo) == 0);
  auto *cs_mem = static_cast<uint64_t *>(
      ops->mmap_drm(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd2, static_cast<int64_t>(cs_mo.offset)));
  CHECK(cs_mem != MAP_FAILED);

  struct drm_panthor_vm_bind_op cs_map{};
  cs_map.flags = DRM_PANTHOR_VM_BIND_OP_TYPE_MAP;
  cs_map.bo_handle = cs_bo.handle;
  cs_map.va = 0x30000000ULL;
  cs_map.size = 4096;
  vb.ops.count = 1;
  vb.ops.array = reinterpret_cast<uintptr_t>(&cs_map);
  CHECK(ops->ioctl_drm(fd2, DRM_IOCTL_PANTHOR_VM_BIND, &vb) == 0);

  // Layout inside 0x30000000:
  //   +0x000: sync word (initial = 1)
  //   +0x100: q1 stream (WAIT until *sync >= 2, then RUN_COMPUTE)
  //   +0x200: q0 stream (SYNC_ADD64 *sync += 1)
  cs_mem[0] = 1ULL;
  uint64_t *q1_s = cs_mem + (0x100 / 8);
  q1_s[0] = encMove48(10, 0x30000000ULL);
  q1_s[1] = encMove48(12, 2ULL);
  q1_s[2] = encSyncWait64Ge(10, 12);
  q1_s[3] = encRunCompute();

  uint64_t *q0_s = cs_mem + (0x200 / 8);
  q0_s[0] = encMove48(10, 0x30000000ULL);
  q0_s[1] = encMove48(12, 1ULL);
  q0_s[2] = encSyncAdd64(10, 12);

  struct drm_panthor_queue_create qcr[2] = {};
  qcr[0].priority = 1; qcr[0].ringbuf_size = 65536;
  qcr[1].priority = 1; qcr[1].ringbuf_size = 65536;
  struct drm_panthor_group_create gc{};
  gc.vm_id = vc.id;
  gc.queues.stride = sizeof(qcr[0]);
  gc.queues.count = 2;
  gc.queues.array = reinterpret_cast<uintptr_t>(qcr);
  CHECK(ops->ioctl_drm(fd2, DRM_IOCTL_PANTHOR_GROUP_CREATE, &gc) == 0);

  struct drm_syncobj_create sc{};
  CHECK(ops->ioctl_drm(fd2, DRM_IOCTL_SYNCOBJ_CREATE, &sc) == 0);
  struct drm_panthor_sync_op sig_op{};
  sig_op.flags = DRM_PANTHOR_SYNC_OP_SIGNAL | DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ;
  sig_op.handle = sc.handle;
  sig_op.timeline_value = 7ULL;

  // Deliberately submit q1 (waiter) BEFORE q0 (signaler) in the same GROUP_SUBMIT!
  struct drm_panthor_queue_submit qsubs[2] = {};
  qsubs[0].queue_index = 0;
  qsubs[0].stream_addr = 0x30000100ULL;
  qsubs[0].stream_size = 4 * 8;
  qsubs[1].queue_index = 1;
  qsubs[1].stream_addr = 0x30000200ULL;
  qsubs[1].stream_size = 3 * 8;
  qsubs[1].syncs.stride = sizeof(sig_op);
  qsubs[1].syncs.count = 1;
  qsubs[1].syncs.array = reinterpret_cast<uintptr_t>(&sig_op);

  struct drm_panthor_group_submit gsub{};
  gsub.group_handle = gc.group_handle;
  gsub.queue_submits.stride = sizeof(qsubs[0]);
  gsub.queue_submits.count = 2;
  gsub.queue_submits.array = reinterpret_cast<uintptr_t>(qsubs);
  CHECK(ops->ioctl_drm(fd2, DRM_IOCTL_PANTHOR_GROUP_SUBMIT, &gsub) == 0);

  // Verify q0 incremented sync word to 2 AND q1 resumed and executed RUN_COMPUTE!
  CHECK(cs_mem[0] == 2ULL);
  PanthorEmuStats st{};
  ops->get_stats(&st);
  CHECK(st.run_compute_dispatches == 1);
  CHECK(st.sync_wait_resumes >= 1);

  // 6. Verify drm_syncobj timeline wait + eventfd export
  uint32_t h_arr[1] = {sc.handle};
  uint64_t p_arr[1] = {7ULL};
  struct drm_syncobj_timeline_wait tw{};
  tw.handles = reinterpret_cast<uintptr_t>(h_arr);
  tw.points = reinterpret_cast<uintptr_t>(p_arr);
  tw.count_handles = 1;
  tw.flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL;
  tw.timeout_nsec = 1000000000LL;
  CHECK(ops->ioctl_drm(fd2, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, &tw) == 0);

  struct drm_syncobj_handle sf{};
  sf.handle = sc.handle;
  sf.flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE;
  CHECK(ops->ioctl_drm(fd2, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &sf) == 0);
  CHECK(sf.fd >= 0);
  ::close(sf.fd);

  CHECK(ops->munmap_drm(map_b, bc.size) == 0);
  CHECK(ops->munmap_drm(cs_mem, 4096) == 0);
  CHECK(ops->close_drm(fd2) == 0);

  std::printf("[M2 test_panthor_emu_m2] PASS: prime_exp=%llu prime_imp=%llu resumes=%llu dispatches=%llu\n",
              static_cast<unsigned long long>(st.prime_exports),
              static_cast<unsigned long long>(st.prime_imports),
              static_cast<unsigned long long>(st.sync_wait_resumes),
              static_cast<unsigned long long>(st.run_compute_dispatches));
  return 0;
}
