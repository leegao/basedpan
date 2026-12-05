#pragma once

#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace mali_bionic::oracle {

/// Returns true if addr is a canonical 48-bit x86-64 virtual address
/// (bits 63..47 are all 0 or all 1).
inline bool is_canonical_x64_addr(uint64_t addr) {
    const uint64_t top17 = addr >> 47;
    return top17 == 0ULL || top17 == 0x1FFFFULL;
}

/// Returns a short signal name for common crash signals.
inline const char* crash_signal_name(int sig) {
    switch (sig) {
        case SIGSEGV: return "SIGSEGV";
        case SIGBUS:  return "SIGBUS";
        case SIGILL:  return "SIGILL";
        case SIGFPE:  return "SIGFPE";
        case SIGABRT: return "SIGABRT";
        default:      return "UNKNOWN";
    }
}

/// Returns a short human-readable label for common siginfo_t::si_code values.
inline const char* crash_si_code_name(int sig, int si_code) {
    if (si_code == SI_KERNEL) return "SI_KERNEL";
    if (sig == SIGSEGV) {
        if (si_code == SEGV_MAPERR) return "SEGV_MAPERR";
        if (si_code == SEGV_ACCERR) return "SEGV_ACCERR";
    } else if (sig == SIGBUS) {
        if (si_code == BUS_ADRALN) return "BUS_ADRALN";
        if (si_code == BUS_ADRERR) return "BUS_ADRERR";
        if (si_code == BUS_OBJERR) return "BUS_OBJERR";
    }
    return "OTHER";
}

/// Snapshot of the 16 x86-64 general-purpose registers in canonical naming order.
struct X64CrashRegs {
    uint64_t values[16]{};
};

/// Formats an async-signal-safe fault diagnosis into buf (always NUL-terminated).
/// Distinguishes kernel-generated #SS(0)/#GP(0) faults (si_code == SI_KERNEL,
/// si_addr == 0) with non-canonical 64-bit register values from true null/low-address
/// pointer dereferences.
inline void format_fault_diagnosis(int sig,
                                   int si_code,
                                   uint64_t fault_addr,
                                   const X64CrashRegs* regs,
                                   bool image_mapped,
                                   uint64_t image_base,
                                   bool libcpp_mapped,
                                   uint64_t libcpp_base,
                                   char* buf,
                                   size_t buf_sz) {
    if (!buf || buf_sz == 0) return;
    buf[0] = '\0';

    if (fault_addr >= image_base && fault_addr < image_base + 0x04000000ULL && !image_mapped) {
        std::snprintf(buf, buf_sz,
                      "[DIAG] Fault address 0x%llx is in libGLES_mali.so VA range (0x%llx), which is NOT mapped.\n",
                      static_cast<unsigned long long>(fault_addr),
                      static_cast<unsigned long long>(image_base));
        return;
    }
    if (fault_addr >= libcpp_base && fault_addr < libcpp_base + 0x00400000ULL && !libcpp_mapped) {
        std::snprintf(buf, buf_sz,
                      "[DIAG] Fault address 0x%llx is in libc++_shared.so VA range (0x%llx), which is NOT mapped.\n",
                      static_cast<unsigned long long>(fault_addr),
                      static_cast<unsigned long long>(libcpp_base));
        return;
    }

    if ((sig == SIGBUS || sig == SIGSEGV) && si_code == SI_KERNEL && fault_addr == 0ULL) {
        static constexpr const char* kRegNames[16] = {
            "RAX", "RBX", "RCX", "RDX", "RSI", "RDI", "RBP", "RSP",
            "R8",  "R9",  "R10", "R11", "R12", "R13", "R14", "R15"
        };
        char noncanon[256];
        noncanon[0] = '\0';
        size_t pos = 0;
        int found = 0;
        if (regs) {
            for (int i = 0; i < 16; ++i) {
                if (!is_canonical_x64_addr(regs->values[i])) {
                    int n = std::snprintf(noncanon + pos, sizeof(noncanon) - pos,
                                          "%s%s=0x%016llx",
                                          found ? ", " : "",
                                          kRegNames[i],
                                          static_cast<unsigned long long>(regs->values[i]));
                    if (n > 0 && static_cast<size_t>(n) < sizeof(noncanon) - pos) {
                        pos += static_cast<size_t>(n);
                    }
                    ++found;
                }
            }
        }
        if (found > 0) {
            std::snprintf(buf, buf_sz,
                          "[DIAG] Non-canonical 64-bit address fault (%s, si_code=SI_KERNEL, si_addr=0 is synthetic): "
                          "non-canonical register(s): %s. "
                          "On x86-64, #SS(0) (RBP/RSP base) raises SIGBUS and #GP(0) raises SIGSEGV with si_addr=0; "
                          "often caused by corrupt pointer data or a mismatched guest .so image.\n",
                          crash_signal_name(sig), noncanon);
        } else {
            std::snprintf(buf, buf_sz,
                          "[DIAG] Kernel-generated %s (si_code=SI_KERNEL, si_addr=0 is synthetic): "
                          "likely misaligned 16-byte SSE/AVX access or non-canonical memory operand.\n",
                          crash_signal_name(sig));
        }
        return;
    }

    if (fault_addr < 0x1000ULL) {
        std::snprintf(buf, buf_sz,
                      "[DIAG] Low-address fault (0x%llx): likely null/small-integer pointer dereference.\n",
                      static_cast<unsigned long long>(fault_addr));
    }
}

} // namespace mali_bionic::oracle

extern "C" {

/**
 * Snapshot of guest-image metadata read by the unified signal handler in
 * `mali_bionic_runtime`. Uses fixed-size inline buffers so the signal handler
 * never touches heap memory or locks on crash.
 */
struct MaliBionicCrashContext {
    char ddk_tag[64];
    char so_path[256];
    char build_id[64];
    char expected_build_id[64];
    uint64_t image_base;
    uint64_t libcpp_base;
    int image_mapped;
    int libcpp_mapped;
};

/** Updates the global crash-context snapshot read on SIGSEGV/SIGBUS/SIGILL/SIGFPE. */
__attribute__((visibility("default")))
void mali_bionic_set_crash_context(const MaliBionicCrashContext* ctx);

/**
 * Installs the unified crash diagnostics handler for SIGSEGV, SIGBUS, SIGILL,
 * and SIGFPE unless `MALI_AOT_NO_CRASH_HANDLER=1` is set. Safe to call
 * multiple times (idempotent). Returns 1 if installed, 0 if disabled by env.
 */
__attribute__((visibility("default")))
int mali_bionic_install_crash_handler(void);

} // extern "C"
