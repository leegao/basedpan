#pragma once

#include <cstddef>
#include <cstdint>

/**
 * Async-signal-safe, malloc-free in-process DWARF v2-v5 `.debug_line` resolver
 * shared by both `ddk_compiler` and `ddk_vulkan_icd` crash diagnostics.
 *
 * Resolves a runtime host PC back to either a lifted DWARF source location
 * (`file:line`) or a synthetic guest RVA emitted by `bionic2llvm`
 * (`file="libGLES_mali.so"`, `line=<guest_rva>`).
 */
namespace mali_bionic::debug_line {

struct LineResult {
    bool found = false;
    char file[256] = {};
    uint32_t line = 0;
    uint32_t column = 0;
    bool is_guest_rva = false;
    uint64_t guest_rva = 0;
};

/**
 * Searches raw `.debug_line` bytes for the line-table row covering `target_addr`.
 * Async-signal-safe and allocation-free.
 */
bool resolve_in_debug_line(const uint8_t *sec, size_t sec_len,
                           const uint8_t *debug_str, size_t debug_str_len,
                           const uint8_t *debug_line_str, size_t debug_line_str_len,
                           uint64_t target_addr, LineResult &out);

/**
 * Resolves a runtime host instruction pointer (`host_pc`) via `dladdr` and an
 * on-disk read-only `mmap` of its ELF `.debug_line` section.
 */
LineResult resolve_host_pc(void *host_pc);

} // namespace mali_bionic::debug_line
