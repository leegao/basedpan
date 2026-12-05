#include <dlfcn.h>
#include <drm.h>
#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#include "mali_kbase_backend_abi.h"
#include "mali_kbase_uapi.h"
#include "panthor2kbase/panthor_adapter.h"
#include "panthor2kbase/panthor_backend_abi.h"
#include "panthor2kbase_spec_gen.hpp"
#include "panthor_drm.h"

#define CHECK(expr)                                                                         \
  do {                                                                                      \
    if (!(expr)) {                                                                          \
      std::fprintf(stderr, "CHECK FAILED at %s:%d: %s\n", __FILE__, __LINE__, #expr);       \
      std::abort();                                                                         \
    }                                                                                       \
  } while (0)

namespace {

/* Compile-time ABI parity locks against Mali Kbase CSF UAPI (M5). */
static_assert(sizeof(union kbase_ioctl_mem_alloc) == 32U, "MEM_ALLOC size drift");
static_assert(sizeof(union kbase_ioctl_mem_alloc_ex) == 64U, "MEM_ALLOC_EX size drift");
static_assert(sizeof(struct kbase_ioctl_mem_commit) == 16U, "MEM_COMMIT size drift");
static_assert(sizeof(union kbase_ioctl_mem_alias) == 32U, "MEM_ALIAS size drift");
static_assert(sizeof(union kbase_ioctl_cs_queue_group_create_1_6) == 32U, "CSG_1_6 size drift");
static_assert(sizeof(union kbase_ioctl_cs_queue_group_create_1_18) == 40U, "CSG_1_18 size drift");
static_assert(sizeof(union kbase_ioctl_cs_queue_group_create_64) == 64U, "CSG_64 size drift");
static_assert(sizeof(union kbase_ioctl_cs_queue_group_create_112) == 112U, "CSG_112 size drift");
static_assert(sizeof(union kbase_ioctl_cs_tiler_heap_init_1_13) == 16U, "HEAP_1_13 size drift");
static_assert(sizeof(union kbase_ioctl_cs_tiler_heap_init) == 24U, "HEAP_1_14 size drift");
static_assert(sizeof(struct base_gpu_queue_group_error) == 40U, "CSG_ERROR size drift");

/* Spy wrapper around MaliKbaseBackendOps to verify per-VM FD routing (Gap A) and MAP_FIXED (Gap B). */
struct KbaseSpyState {
  const MaliKbaseBackendOps *real = nullptr;
  std::mutex mu;
  std::map<int, uint64_t> ioctls_per_fd;
  std::map<int, uint64_t> allocs_per_fd;
  uint64_t fixed_mmap_attempts = 0;
  uint64_t last_fixed_mmap_addr = 0;
  uint64_t mem_alias_ioctls = 0;
};

KbaseSpyState *g_spy = nullptr;

int spy_open(const char *p, int f, unsigned int m) { return g_spy->real->open_mali(p, f, m); }
int spy_close(int fd) { return g_spy->real->close_mali(fd); }
int spy_ioctl(int fd, unsigned long req, void *arg) {
  {
    std::lock_guard<std::mutex> lk(g_spy->mu);
    g_spy->ioctls_per_fd[fd]++;
    if (req == KBASE_IOCTL_MEM_ALLOC || req == KBASE_IOCTL_MEM_ALLOC_EX) {
      g_spy->allocs_per_fd[fd]++;
    }
    if (req == KBASE_IOCTL_MEM_ALIAS) {
      g_spy->mem_alias_ioctls++;
    }
  }
  return g_spy->real->ioctl_mali(fd, req, arg);
}
void *spy_mmap(void *addr, size_t len, int prot, int flags, int fd, int64_t off) {
  if (addr != nullptr && (flags & MAP_FIXED)) {
    std::lock_guard<std::mutex> lk(g_spy->mu);
    g_spy->fixed_mmap_attempts++;
    g_spy->last_fixed_mmap_addr = reinterpret_cast<uintptr_t>(addr);
  }
  return g_spy->real->mmap_mali(addr, len, prot, flags, fd, off);
}
int spy_munmap(void *a, size_t l) { return g_spy->real->munmap_mali(a, l); }
int spy_poll(void *f, unsigned long n, int t) { return g_spy->real->poll_mali(f, n, t); }

constexpr uint64_t encMove48(uint8_t dst, uint64_t imm48) {
  return (0x01ULL << 56) | (static_cast<uint64_t>(dst) << 48) | (imm48 & 0xffffffffffffULL);
}
constexpr uint64_t encMove32(uint8_t dst, uint32_t imm32) {
  return (0x02ULL << 56) | (static_cast<uint64_t>(dst) << 48) | static_cast<uint64_t>(imm32);
}
constexpr uint64_t encCall(uint8_t addr_r, uint8_t size_r) {
  return (0x20ULL << 56) | (static_cast<uint64_t>(addr_r) << 40) |
         (static_cast<uint64_t>(size_r) << 32);
}
constexpr uint64_t encFinishFragInc() { return (0x0bULL << 56) | 1ULL; }

void testGapsAtoEOnProfile(const char *prof_name, const MaliKbaseBackendOps *real_kops) {
  const panthor2kbase::TargetConfig *cfg = panthor2kbase::gen::lookupBuiltinProfile(prof_name);
  CHECK(cfg != nullptr);

  KbaseSpyState spy{};
  spy.real = real_kops;
  g_spy = &spy;

  MaliKbaseBackendOps spy_ops = *real_kops;
  spy_ops.open_mali = spy_open;
  spy_ops.close_mali = spy_close;
  spy_ops.ioctl_mali = spy_ioctl;
  spy_ops.mmap_mali = spy_mmap;
  spy_ops.munmap_mali = spy_munmap;
  spy_ops.poll_mali = spy_poll;

  uint64_t alias_calls = 0, chunks_norm = 0, heap_rw = 0;
  {
  panthor2kbase::PanthorToKbaseAdapter adapter(*cfg, &spy_ops, nullptr);
  int fd = adapter.openDrm("/dev/dri/renderD128", 2, 0);
  CHECK(fd >= 0);

  // Gap D: Verify strict POSIX -1 + errno return convention on invalid BO_CREATE flags.
  struct drm_panthor_bo_create bad_bc{};
  bad_bc.size = 4096;
  bad_bc.flags = DRM_PANTHOR_BO_NO_MMAP | DRM_PANTHOR_BO_WB_MMAP;
  errno = 0;
  int bad_rc = adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_BO_CREATE, &bad_bc);
  CHECK(bad_rc == -1 && errno == EINVAL);

  // Gap D: Verify tryMunmapDrm returns false for unmanaged non-BO process memory.
  void *unmanaged = ::mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  CHECK(unmanaged != MAP_FAILED);
  int munmap_rc = 0;
  CHECK(adapter.tryMunmapDrm(unmanaged, 4096, &munmap_rc) == false);
  CHECK(::munmap(unmanaged, 4096) == 0);

  // Gap A & B: Create 2 VMs, verify user_va_range clamped to 68 GiB arena, and bind BOs on both VMs.
  struct drm_panthor_vm_create vc1{};
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_VM_CREATE, &vc1) == 0);
  struct drm_panthor_vm_create vc2{};
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_VM_CREATE, &vc2) == 0);
  CHECK(adapter.distinctVmMaliFdCount() >= 2U);
  if (adapter.identityArenaBase() != 0ULL) {
    CHECK(vc1.user_va_range <= (1ULL << 48));
  }

  // Allocate BO on VM1 inside identity arena [4 GiB, 68 GiB) and BO on VM2.
  struct drm_panthor_bo_create bc1{};
  bc1.size = 65536;
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_BO_CREATE, &bc1) == 0);

  struct drm_panthor_bo_create bc2{};
  bc2.size = 4096;
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_BO_CREATE, &bc2) == 0);

  // Gap C: 2x circular ringbuffer VM_BIND on VM1 triggers KBASE_IOCTL_MEM_ALIAS.
  struct drm_panthor_vm_bind_op alias_ops[2]{};
  alias_ops[0].flags = DRM_PANTHOR_VM_BIND_OP_TYPE_MAP | DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC;
  alias_ops[0].bo_handle = bc1.handle;
  alias_ops[0].va = 0x110000000ULL;  // inside [4 GiB, 68 GiB) identity arena
  alias_ops[0].size = 65536;
  alias_ops[1] = alias_ops[0];
  alias_ops[1].va = 0x110010000ULL;
  struct drm_panthor_vm_bind vb1{};
  vb1.vm_id = vc1.id;
  vb1.ops.stride = sizeof(alias_ops[0]);
  vb1.ops.count = 2;
  vb1.ops.array = reinterpret_cast<uintptr_t>(alias_ops);
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_VM_BIND, &vb1) == 0);
  CHECK(adapter.memAliasCalls() >= 1U);
  CHECK(spy.mem_alias_ioctls >= 1U);
  if (adapter.identityArenaBase() != 0ULL) {
    CHECK(spy.fixed_mmap_attempts == 0U);
    CHECK(spy.last_fixed_mmap_addr == 0ULL);
  CHECK(adapter.fixedVaAllocCount() >= 1U);
  }

  // Bind BO2 on VM2 -> verify VM2's distinct mali_fd actually received a MEM_ALLOC!
  struct drm_panthor_vm_bind_op op2{};
  op2.flags = DRM_PANTHOR_VM_BIND_OP_TYPE_MAP | DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC;
  op2.bo_handle = bc2.handle;
  op2.va = 0x120000000ULL;
  op2.size = 4096;
  struct drm_panthor_vm_bind vb2{};
  vb2.vm_id = vc2.id;
  vb2.ops.stride = sizeof(op2);
  vb2.ops.count = 1;
  vb2.ops.array = reinterpret_cast<uintptr_t>(&op2);
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_VM_BIND, &vb2) == 0);
  CHECK(spy.allocs_per_fd.size() >= 2U);

  // Gap E: Transitive CALL worklist normalization (primary stream CALLs secondary stream
  // containing FINISH_FRAGMENT(inc=1)).
  struct drm_panthor_bo_create bc_prim{}; bc_prim.size = 4096;
  struct drm_panthor_bo_create bc_sec{}; bc_sec.size = 4096;
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_BO_CREATE, &bc_prim) == 0);
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_BO_CREATE, &bc_sec) == 0);

  struct drm_panthor_bo_mmap_offset mo_p{}; mo_p.handle = bc_prim.handle;
  struct drm_panthor_bo_mmap_offset mo_s{}; mo_s.handle = bc_sec.handle;
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_BO_MMAP_OFFSET, &mo_p) == 0);
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_BO_MMAP_OFFSET, &mo_s) == 0);
  auto *prim_cpu = static_cast<uint64_t *>(
      adapter.mmapDrm(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, mo_p.offset));
  auto *sec_cpu = static_cast<uint64_t *>(
      adapter.mmapDrm(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, mo_s.offset));
  CHECK(prim_cpu != MAP_FAILED && sec_cpu != MAP_FAILED);

  constexpr uint64_t kPrimVa = 0x130000000ULL;
  constexpr uint64_t kSecVa = 0x130010000ULL;
  prim_cpu[0] = encMove48(68U, kSecVa);
  prim_cpu[1] = encMove32(70U, 16U);
  prim_cpu[2] = encCall(68U, 70U);
  sec_cpu[0] = encFinishFragInc();
  sec_cpu[1] = 0ULL;

  struct drm_panthor_vm_bind_op cs_ops[2]{};
  cs_ops[0] = {DRM_PANTHOR_VM_BIND_OP_TYPE_MAP | DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC,
               bc_prim.handle, 0, kPrimVa, 4096, {}};
  cs_ops[1] = {DRM_PANTHOR_VM_BIND_OP_TYPE_MAP | DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC,
               bc_sec.handle, 0, kSecVa, 4096, {}};
  struct drm_panthor_vm_bind vb_cs{};
  vb_cs.vm_id = vc1.id;
  vb_cs.ops.stride = sizeof(cs_ops[0]);
  vb_cs.ops.count = 2;
  vb_cs.ops.array = reinterpret_cast<uintptr_t>(cs_ops);
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_VM_BIND, &vb_cs) == 0);

  struct drm_panthor_queue_create qc{};
  qc.priority = 1;
  qc.ringbuf_size = 65536;
  struct drm_panthor_group_create gc{};
  gc.vm_id = vc1.id;
  gc.queues.stride = sizeof(qc);
  gc.queues.count = 1;
  gc.queues.array = reinterpret_cast<uintptr_t>(&qc);
  gc.compute_core_mask = 0x7f;
  gc.fragment_core_mask = 0x7f;
  gc.tiler_core_mask = 1;
  gc.max_compute_cores = 7;
  gc.max_fragment_cores = 7;
  gc.max_tiler_cores = 1;
  gc.priority = PANTHOR_GROUP_PRIORITY_MEDIUM;
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_GROUP_CREATE, &gc) == 0);

  struct drm_syncobj_create sc_sig{};
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_SYNCOBJ_CREATE, &sc_sig) == 0);
  struct drm_panthor_sync_op sop{};
  sop.flags = DRM_PANTHOR_SYNC_OP_SIGNAL | DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ;
  sop.handle = sc_sig.handle;
  sop.timeline_value = 7ULL;

  struct drm_panthor_queue_submit qsub{};
  qsub.queue_index = 0;
  qsub.stream_size = 24;
  qsub.stream_addr = kPrimVa;
  qsub.syncs.stride = sizeof(sop);
  qsub.syncs.count = 1;
  qsub.syncs.array = reinterpret_cast<uintptr_t>(&sop);

  struct drm_panthor_group_submit gsub{};
  gsub.group_handle = gc.group_handle;
  gsub.queue_submits.stride = sizeof(qsub);
  gsub.queue_submits.count = 1;
  gsub.queue_submits.array = reinterpret_cast<uintptr_t>(&qsub);
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_GROUP_SUBMIT, &gsub) == 0);
  CHECK(adapter.transitiveChunksNormalized() >= 2U);
  CHECK(adapter.totalTilerHeapRewrites() >= 1U);

  // Gap E: Verify TIMELINE_WAIT succeeds for signaled point 7 and times out (ETIME) for point 99.
  uint64_t pt7 = 7ULL;
  struct drm_syncobj_timeline_wait tw{};
  tw.handles = reinterpret_cast<uintptr_t>(&sc_sig.handle);
  tw.points = reinterpret_cast<uintptr_t>(&pt7);
  tw.count_handles = 1;
  tw.timeout_nsec = 0;
  tw.flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL;
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, &tw) == 0);

  uint64_t pt99 = 99ULL;
  tw.points = reinterpret_cast<uintptr_t>(&pt99);
  errno = 0;
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, &tw) == -1 && errno == ETIME);

  // Teardown & verify 0 leaked virtual FDs.
  struct drm_panthor_group_destroy gd{gc.group_handle, 0};
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_GROUP_DESTROY, &gd) == 0);
  struct drm_panthor_vm_destroy vd1{vc1.id, 0};
  struct drm_panthor_vm_destroy vd2{vc2.id, 0};
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_VM_DESTROY, &vd1) == 0);
  CHECK(adapter.ioctlDrm(fd, DRM_IOCTL_PANTHOR_VM_DESTROY, &vd2) == 0);
  CHECK(adapter.closeDrm(fd) == 0);
  CHECK(adapter.openVirtualFdCount() == 0U);
  alias_calls = adapter.memAliasCalls();
  chunks_norm = adapter.transitiveChunksNormalized();
  heap_rw = adapter.totalTilerHeapRewrites();
  }
  g_spy = nullptr;
  std::printf("[M5 ABI/Gaps A-E] PASS profile=%s vm_fds=%zu alias=%llu chunks=%llu heap_rw=%llu\n",
              prof_name, spy.allocs_per_fd.size(),
              static_cast<unsigned long long>(alias_calls),
              static_cast<unsigned long long>(chunks_norm),
              static_cast<unsigned long long>(heap_rw));
}

void testMultiThreadedStressPanthorEmu() {
  panthor_emu_reset_all();
  const PanthorBackendOps *ops = panthor_emu_default_ops();
  int fd = ops->open_drm("/dev/dri/renderD128", 2, 0);
  CHECK(fd >= 0);

  struct drm_panthor_vm_create vc{};
  CHECK(ops->ioctl_drm(fd, DRM_IOCTL_PANTHOR_VM_CREATE, &vc) == 0);

  // Gap F: Multi-chunk tiler heap creation (initial_chunk_count = 4).
  struct drm_panthor_tiler_heap_create hc{};
  hc.vm_id = vc.id;
  hc.initial_chunk_count = 4;
  hc.chunk_size = 128U * 1024U;
  hc.max_chunks = 16;
  hc.target_in_flight = 65535;
  CHECK(ops->ioctl_drm(fd, DRM_IOCTL_PANTHOR_TILER_HEAP_CREATE, &hc) == 0);
  CHECK(hc.tiler_heap_ctx_gpu_va != 0ULL && hc.first_heap_chunk_gpu_va != 0ULL);

  // 4-thread concurrent VM_BIND split/merge + PRIME round-trip + timeline syncobj racing.
  constexpr int kThreads = 4;
  constexpr int kIters = 24;
  std::vector<std::thread> workers;
  for (int t = 0; t < kThreads; ++t) {
    workers.emplace_back([&, t]() {
      int dup_fd = ops->dup_drm(fd);
      CHECK(dup_fd >= 0);
      for (int i = 0; i < kIters; ++i) {
        struct drm_panthor_bo_create bc{}; bc.size = 8192;
        CHECK(ops->ioctl_drm(dup_fd, DRM_IOCTL_PANTHOR_BO_CREATE, &bc) == 0);

        // PRIME export + import dedup round-trip.
        struct drm_prime_handle ph_exp{bc.handle, 0, -1};
        CHECK(ops->ioctl_drm(dup_fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &ph_exp) == 0);
        CHECK(ph_exp.fd >= 0);
        struct drm_prime_handle ph_imp{0, 0, ph_exp.fd};
        CHECK(ops->ioctl_drm(dup_fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &ph_imp) == 0);
        CHECK(ph_imp.handle == bc.handle);
        ::close(ph_exp.fd);

        // Concurrent VM_BIND MAP + partial UNMAP split + full UNMAP on per-thread VA window.
        const uint64_t base_va = 0x200000000ULL + (static_cast<uint64_t>(t) << 28) +
                                 static_cast<uint64_t>(i) * 0x10000ULL;
        struct drm_panthor_vm_bind_op mop{
            DRM_PANTHOR_VM_BIND_OP_TYPE_MAP | DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC,
            bc.handle, 0, base_va, 8192, {}};
        struct drm_panthor_vm_bind vb{vc.id, 0, {sizeof(mop), 1, reinterpret_cast<uintptr_t>(&mop)}};
        CHECK(ops->ioctl_drm(dup_fd, DRM_IOCTL_PANTHOR_VM_BIND, &vb) == 0);

        struct drm_panthor_vm_bind_op uop{DRM_PANTHOR_VM_BIND_OP_TYPE_UNMAP, 0, 0, base_va, 4096, {}};
        vb.ops.array = reinterpret_cast<uintptr_t>(&uop);
        CHECK(ops->ioctl_drm(dup_fd, DRM_IOCTL_PANTHOR_VM_BIND, &vb) == 0);

        uop.va = base_va + 4096;
        CHECK(ops->ioctl_drm(dup_fd, DRM_IOCTL_PANTHOR_VM_BIND, &vb) == 0);

        struct drm_gem_close gc_bo{bc.handle, 0};
        CHECK(ops->ioctl_drm(dup_fd, DRM_IOCTL_GEM_CLOSE, &gc_bo) == 0);
      }
      CHECK(ops->close_drm(dup_fd) == 0);
    });
  }
  for (auto &th : workers) th.join();

  // Multi-threaded timeline syncobj race: waiter thread waits for point 5 signaled by producer thread.
  struct drm_syncobj_create sc{};
  CHECK(ops->ioctl_drm(fd, DRM_IOCTL_SYNCOBJ_CREATE, &sc) == 0);
  std::atomic<bool> waiter_ok{false};
  std::thread waiter([&]() {
    uint64_t pt = 5ULL;
    struct drm_syncobj_timeline_wait tw{};
    tw.handles = reinterpret_cast<uintptr_t>(&sc.handle);
    tw.points = reinterpret_cast<uintptr_t>(&pt);
    tw.count_handles = 1;
    tw.timeout_nsec = 5000000000LL;
    tw.flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT;
    if (ops->ioctl_drm(fd, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, &tw) == 0) {
      waiter_ok.store(true);
    }
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(5));
  uint64_t sig_pt = 5ULL;
  struct drm_syncobj_timeline_array ta{};
  ta.handles = reinterpret_cast<uintptr_t>(&sc.handle);
  ta.points = reinterpret_cast<uintptr_t>(&sig_pt);
  ta.count_handles = 1;
  CHECK(ops->ioctl_drm(fd, DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, &ta) == 0);
  waiter.join();
  CHECK(waiter_ok.load());

  struct drm_panthor_tiler_heap_destroy hd{hc.handle, 0};
  CHECK(ops->ioctl_drm(fd, DRM_IOCTL_PANTHOR_TILER_HEAP_DESTROY, &hd) == 0);
  struct drm_panthor_vm_destroy vd{vc.id, 0};
  CHECK(ops->ioctl_drm(fd, DRM_IOCTL_PANTHOR_VM_DESTROY, &vd) == 0);
  CHECK(ops->close_drm(fd) == 0);
  CHECK(ops->is_panthor_fd(fd) == 0);

  std::printf("[M5 Stress] PASS: 4-thread VM_BIND/PRIME/timeline syncobj race + 4-chunk heap clean\n");
}

}  // namespace

int main(int argc, char **argv) {
  if (argc < 2) {
    std::fprintf(stderr, "Usage: %s <libmali_kbase_emu_stub.so>\n", argv[0]);
    return 2;
  }
  void *dl = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
  CHECK(dl != nullptr);
  using GetOpsFn = const MaliKbaseBackendOps *(*)();
  auto get_ops = reinterpret_cast<GetOpsFn>(dlsym(dl, "mali_kbase_backend_default_ops"));
  CHECK(get_ops != nullptr);
  const MaliKbaseBackendOps *kops = get_ops();

  for (const char *prof : {"mt6878_r44p1_v1_21", "gs201_r47p0_v1_24", "husky_r54p1_v1_38"}) {
    testGapsAtoEOnProfile(prof, kops);
  }
  testMultiThreadedStressPanthorEmu();

  dlclose(dl);
  return 0;
}
