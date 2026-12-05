#pragma once

#include "driver_image_locator.hpp"
#include "embedded_guest_image.hpp"
#include "guest_memory_map.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

static constexpr uint64_t kMaliGuestDefaultImageBase = mali_bionic::mem::kGuestDriverBase;
static constexpr uint64_t kMaliGuestHleTlsDescMagic  = mali_bionic::mem::kHleTlsdescMagic;

extern "C" uint64_t mali_resolve_glob_dat_symbol(const char *sym_name, int64_t addend) __attribute__((weak));

/**
 * ELF64 guest shared-library mapper and dynamic relocation applier
 * (PT_LOAD, DT_RELR, Android APS2 packed relocations, standard .rela.dyn).
 */
struct MaliIcdImageMapper {
    /// Maps a pre-flattened ELF image buffer at `target_base` (with optional minimum size
    /// for static BSS tail seeding). Shared by both `ddk_compiler` and `ddk_vulkan_icd`.
    static void *mapLinearImage(uint64_t target_base,
                                const std::vector<uint8_t> &elf_bytes,
                                size_t min_map_size = 0);

    uint8_t* base = nullptr;
    size_t   image_size = 0x04000000;
    std::vector<uint8_t> elf;
    std::string driver_version = "r54p3-00eac0";
    std::string so_path_loaded;
    std::string build_id_hex;
    bool loaded_from_embedded = false;
    bool embedded_text_stripped = false;
    int  embedded_memfd = -1;

    ~MaliIcdImageMapper();

    static int64_t readSLEB128(const uint8_t* buf, size_t len, size_t& pos);

    bool loadAndRelocate(const char* so_path,
                         uint64_t fixed_base = kMaliGuestDefaultImageBase,
                         size_t map_size = 0x04000000);

    /// Decompresses an embedded guest ELF64 payload, optionally verifies its
    /// GNU Build-ID and materializes it to an in-memory memfd for JIT mode,
    /// then maps and relocates it identically to an on-disk shared library.
    bool loadAndRelocateFromEmbedded(const mali_bionic::oracle::EmbeddedImageView& view,
                                     const char* source_label,
                                     const char* expected_build_id_short,
                                     bool allow_mismatch,
                                     bool materialize_for_jit,
                                     uint64_t fixed_base = kMaliGuestDefaultImageBase,
                                     size_t map_size = 0x04000000,
                                     std::string* err_out = nullptr);

    bool loadAndRelocateFromElfBuffer(std::vector<uint8_t>&& elf_buf,
                                      const char* source_label,
                                      uint64_t fixed_base = kMaliGuestDefaultImageBase,
                                      size_t map_size = 0x04000000);

    std::vector<std::pair<const uint8_t*, uint32_t>> findEmbeddedMBS2Blobs() const;
};
