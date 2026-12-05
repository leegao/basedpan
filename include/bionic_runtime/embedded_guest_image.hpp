#pragma once

// Runtime accessors and decompression/memfd helpers for embedded guest AArch64
// ELF64 shared libraries (`libGLES_mali*.so` and `libc++_shared.so`).
//
// Embedded payloads are generated at build time by `scripts/embed_guest_so.py`
// and linked via `.S` / `.incbin` into `.rodata`. The symbols are declared weak
// so unit tests or targets built without embedded blobs still link cleanly and
// fall back to on-disk resolution.

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include <sys/syscall.h>
#include <unistd.h>
#include <zlib.h>

extern "C" {
extern const uint8_t  mali_embedded_driver_so_data[]             __attribute__((weak));
extern const uint64_t mali_embedded_driver_so_compressed_size    __attribute__((weak));
extern const uint64_t mali_embedded_driver_so_uncompressed_size  __attribute__((weak));
extern const uint32_t mali_embedded_driver_so_flags              __attribute__((weak));

extern const uint8_t  mali_embedded_libcpp_so_data[]             __attribute__((weak));
extern const uint64_t mali_embedded_libcpp_so_compressed_size    __attribute__((weak));
extern const uint64_t mali_embedded_libcpp_so_uncompressed_size  __attribute__((weak));
extern const uint32_t mali_embedded_libcpp_so_flags              __attribute__((weak));
}

namespace mali_bionic::oracle {

constexpr uint32_t kEmbeddedFlagTextStripped = 1U << 0;

// Upper bound on a single decompressed guest ELF image (256 MiB) to guard
// against corrupt metadata causing runaway allocation.
constexpr size_t kMaxEmbeddedElfBytes = 256ULL * 1024ULL * 1024ULL;

struct EmbeddedImageView {
    const uint8_t* compressed_data = nullptr;
    size_t         compressed_size = 0;
    size_t         uncompressed_size = 0;
    bool           text_stripped = false;

    bool valid() const {
        return compressed_data != nullptr && compressed_size > 0 &&
               uncompressed_size >= 64 && uncompressed_size <= kMaxEmbeddedElfBytes;
    }
};

inline EmbeddedImageView get_embedded_driver_image() {
    EmbeddedImageView v;
    if (!mali_embedded_driver_so_data ||
        !&mali_embedded_driver_so_compressed_size ||
        !&mali_embedded_driver_so_uncompressed_size) {
        return v;
    }
    v.compressed_data = mali_embedded_driver_so_data;
    v.compressed_size = static_cast<size_t>(mali_embedded_driver_so_compressed_size);
    v.uncompressed_size = static_cast<size_t>(mali_embedded_driver_so_uncompressed_size);
    if (&mali_embedded_driver_so_flags) {
        v.text_stripped = (mali_embedded_driver_so_flags & kEmbeddedFlagTextStripped) != 0;
    }
    return v;
}

inline EmbeddedImageView get_embedded_libcpp_image() {
    EmbeddedImageView v;
    if (!mali_embedded_libcpp_so_data ||
        !&mali_embedded_libcpp_so_compressed_size ||
        !&mali_embedded_libcpp_so_uncompressed_size) {
        return v;
    }
    v.compressed_data = mali_embedded_libcpp_so_data;
    v.compressed_size = static_cast<size_t>(mali_embedded_libcpp_so_compressed_size);
    v.uncompressed_size = static_cast<size_t>(mali_embedded_libcpp_so_uncompressed_size);
    if (&mali_embedded_libcpp_so_flags) {
        v.text_stripped = (mali_embedded_libcpp_so_flags & kEmbeddedFlagTextStripped) != 0;
    }
    return v;
}

inline bool has_embedded_driver_image() {
    return get_embedded_driver_image().valid();
}

inline bool has_embedded_libcpp_image() {
    return get_embedded_libcpp_image().valid();
}

// Inflates a zlib-compressed embedded guest ELF image into `out_elf` and
// verifies both exact uncompressed length and ELF64 magic bytes.
inline bool decompress_embedded_image(const EmbeddedImageView& view,
                                      std::vector<uint8_t>& out_elf,
                                      std::string* err_out = nullptr) {
    if (!view.valid()) {
        if (err_out) *err_out = "embedded image descriptor is empty or out of bounds";
        return false;
    }
    out_elf.resize(view.uncompressed_size);
    uLongf dest_len = static_cast<uLongf>(view.uncompressed_size);
    const int zrc = uncompress(out_elf.data(), &dest_len,
                               view.compressed_data,
                               static_cast<uLong>(view.compressed_size));
    if (zrc != Z_OK) {
        out_elf.clear();
        if (err_out) {
            *err_out = "zlib uncompress failed (rc=" + std::to_string(zrc) + ")";
        }
        return false;
    }
    if (static_cast<size_t>(dest_len) != view.uncompressed_size) {
        out_elf.clear();
        if (err_out) {
            *err_out = "decompressed size mismatch (expected " +
                       std::to_string(view.uncompressed_size) + ", got " +
                       std::to_string(dest_len) + ")";
        }
        return false;
    }
    if (out_elf.size() < 64 || out_elf[0] != 0x7f || out_elf[1] != 'E' ||
        out_elf[2] != 'L' || out_elf[3] != 'F' || out_elf[4] != 2) {
        out_elf.clear();
        if (err_out) *err_out = "decompressed payload is not a valid ELF64 image";
        return false;
    }
    return true;
}

// Writes `elf` into an anonymous Linux memfd and returns the open file
// descriptor (caller owns and must close) along with `/proc/self/fd/<fd>` so
// consumers like `libmali_jit.so` can open it via standard file paths without
// touching the filesystem. Returns -1 on failure.
inline int materialize_elf_to_memfd(const std::vector<uint8_t>& elf,
                                    const char* name,
                                    std::string& out_proc_path,
                                    std::string* err_out = nullptr) {
    out_proc_path.clear();
#ifdef SYS_memfd_create
    constexpr unsigned int kMfdCloexec = 0x0001U;
    const int fd = static_cast<int>(syscall(SYS_memfd_create, name ? name : "mali_guest.so", kMfdCloexec));
    if (fd < 0) {
        if (err_out) *err_out = std::string("memfd_create failed: ") + std::strerror(errno);
        return -1;
    }
    size_t written = 0;
    while (written < elf.size()) {
        const ssize_t n = write(fd, elf.data() + written, elf.size() - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (err_out) *err_out = std::string("write to memfd failed: ") + std::strerror(errno);
            close(fd);
            return -1;
        }
        written += static_cast<size_t>(n);
    }
    if (lseek(fd, 0, SEEK_SET) < 0) {
        if (err_out) *err_out = std::string("lseek on memfd failed: ") + std::strerror(errno);
        close(fd);
        return -1;
    }
    out_proc_path = "/proc/self/fd/" + std::to_string(fd);
    return fd;
#else
    (void)elf;
    (void)name;
    if (err_out) *err_out = "SYS_memfd_create is not supported on this platform";
    return -1;
#endif
}

} // namespace mali_bionic::oracle
