// Single source of truth for AArch64 Linux / Android Bionic `struct stat` (128 bytes).
// Layout follows Linux `include/uapi/asm-generic/stat.h` for LP64 (AArch64):
//   +0x00 (  0): uint64_t st_dev
//   +0x08 (  8): uint64_t st_ino
//   +0x10 ( 16): uint32_t st_mode
//   +0x14 ( 20): uint32_t st_nlink
//   +0x18 ( 24): uint32_t st_uid
//   +0x1c ( 28): uint32_t st_gid
//   +0x20 ( 32): uint64_t st_rdev
//   +0x28 ( 40): uint64_t __pad1 (always 0)
//   +0x30 ( 48): int64_t  st_size
//   +0x38 ( 56): int32_t  st_blksize
//   +0x3c ( 60): int32_t  __pad2 (always 0)
//   +0x40 ( 64): int64_t  st_blocks
//   +0x48 ( 72): int64_t  st_atime (tv_sec)
//   +0x50 ( 80): int64_t  st_atime_nsec (tv_nsec)
//   +0x58 ( 88): int64_t  st_mtime (tv_sec)
//   +0x60 ( 96): int64_t  st_mtime_nsec (tv_nsec)
//   +0x68 (104): int64_t  st_ctime (tv_sec)
//   +0x70 (112): int64_t  st_ctime_nsec (tv_nsec)
//   +0x78 (120): uint32_t __unused4, __unused5 (8 bytes, always 0)
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <sys/stat.h>

namespace mali_bionic {

inline constexpr size_t kAarch64BionicStatSize = 128;

// Translates a host POSIX `struct stat` into the exact 128-byte AArch64 Bionic
// `struct stat` layout without overflowing trailing guest memory.
inline void writeAarch64BionicStat(void* dst_128b, const struct stat& host_st) {
    if (!dst_128b) return;
    auto* p = static_cast<uint8_t*>(dst_128b);
    std::memset(p, 0, kAarch64BionicStatSize);
    auto put64 = [&](size_t off, uint64_t v) { std::memcpy(p + off, &v, 8); };
    auto put32 = [&](size_t off, uint32_t v) { std::memcpy(p + off, &v, 4); };

    put64(0x00, static_cast<uint64_t>(host_st.st_dev));
    put64(0x08, static_cast<uint64_t>(host_st.st_ino));
    put32(0x10, static_cast<uint32_t>(host_st.st_mode));
    put32(0x14, static_cast<uint32_t>(host_st.st_nlink));
    put32(0x18, static_cast<uint32_t>(host_st.st_uid));
    put32(0x1c, static_cast<uint32_t>(host_st.st_gid));
    put64(0x20, static_cast<uint64_t>(host_st.st_rdev));
    put64(0x30, static_cast<uint64_t>(static_cast<int64_t>(host_st.st_size)));
    put32(0x38, static_cast<uint32_t>(static_cast<int32_t>(host_st.st_blksize)));
    put64(0x40, static_cast<uint64_t>(static_cast<int64_t>(host_st.st_blocks)));
    put64(0x48, static_cast<uint64_t>(static_cast<int64_t>(host_st.st_atim.tv_sec)));
    put64(0x50, static_cast<uint64_t>(static_cast<int64_t>(host_st.st_atim.tv_nsec)));
    put64(0x58, static_cast<uint64_t>(static_cast<int64_t>(host_st.st_mtim.tv_sec)));
    put64(0x60, static_cast<uint64_t>(static_cast<int64_t>(host_st.st_mtim.tv_nsec)));
    put64(0x68, static_cast<uint64_t>(static_cast<int64_t>(host_st.st_ctim.tv_sec)));
    put64(0x70, static_cast<uint64_t>(static_cast<int64_t>(host_st.st_ctim.tv_nsec)));
}

} // namespace mali_bionic
