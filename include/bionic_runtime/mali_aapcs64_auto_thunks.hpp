#pragma once
// Unified SysV x86-64 <-> AAPCS64 ABI call helpers and per-thread guest
// stack/TLS context shared by `ddk_compiler` and `ddk_vulkan_icd`.
//
// Provides:
//   1. `mali_bionic::GuestThreadContext`: thread-local 1 MiB guest stack +
//      64 KiB TPIDR_EL0 block (with Bionic LP64 stack canary at +0x28), plus
//      `invokeAapcs64Raw12()` for Vulkan 1.3 commands with up to 12 args.
//   2. `mali_bionic::aapcs64::Aapcs64FnTraits<FnSig>` / `Aapcs64Invoker<FnSig>` /
//      `callAapcs64AutoThunk<FnSig>` and `callAapcs64AutoThunk<N, Ret>`:
//      compile-time signature/arity-specialized AAPCS64 marshaling with zero
//      runtime loops or dead stack-spill branches.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <sys/mman.h>
#include <tuple>
#include <type_traits>
#include <utility>

#include "aot_cpu_state.h"

struct AArch64CpuState;

namespace mali_bionic {

constexpr size_t kGuestThreadStackSize = 1024U * 1024U; // 1 MiB per host thread
constexpr size_t kGuestThreadTlsSize = 65536U;
constexpr uint64_t kGuestSentinelLr = 0xdeadbeefcafebabeULL;
constexpr uint64_t kGuestTlsCanaryMagic = 0x544c5343414e4152ULL;

/**
 * Per-thread guest execution context (1 MiB stack + 64 KiB TPIDR_EL0 TLS block).
 * Lazily allocated once per host thread and unmapped cleanly on thread exit.
 */
struct GuestThreadContext {
    uint8_t *stack_base = nullptr;
    uint8_t *tls_base = nullptr;
    bool initialized = false;

    void ensureInitialized() {
        if (initialized) return;
        stack_base = static_cast<uint8_t *>(
            ::mmap(nullptr, kGuestThreadStackSize, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        tls_base = static_cast<uint8_t *>(
            ::mmap(nullptr, kGuestThreadTlsSize, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        if (tls_base && tls_base != MAP_FAILED) {
            std::memset(tls_base, 0, kGuestThreadTlsSize);
            // Bionic LP64 stack protector canary lives at TPIDR_EL0 + 0x28.
            uint64_t canary = kGuestTlsCanaryMagic;
            std::memcpy(tls_base + 0x28, &canary, sizeof(canary));
        }
        initialized = true;
    }

    ~GuestThreadContext() {
        if (stack_base && stack_base != MAP_FAILED) {
            ::munmap(stack_base, kGuestThreadStackSize);
            stack_base = nullptr;
        }
        if (tls_base && tls_base != MAP_FAILED) {
            ::munmap(tls_base, kGuestThreadTlsSize);
            tls_base = nullptr;
        }
    }

    /** Ensures `cpu->sp`, `cpu->tpidr_el0`, and `cpu->x[30]` are populated. */
    void ensureCpuDefaults(AOTCPUState *cpu) {
        if (!cpu) return;
        ensureInitialized();
        if (cpu->sp == 0 && stack_base && stack_base != MAP_FAILED) {
            cpu->sp = reinterpret_cast<uint64_t>(stack_base + kGuestThreadStackSize - 64U);
        }
        if (cpu->tpidr_el0 == 0 && tls_base && tls_base != MAP_FAILED) {
            cpu->tpidr_el0 = reinterpret_cast<uint64_t>(tls_base);
        }
        if (cpu->x[30] == 0) {
            cpu->x[30] = kGuestSentinelLr;
        }
    }

    /**
     * Invokes a lifted AAPCS64 guest function with up to 12 integer/pointer
     * arguments (x0..x7 in registers, a8..a11 spilled to a 16-byte-aligned
     * frame at SP) using this thread's guest stack and TPIDR_EL0 block.
     */
    int64_t invokeAapcs64Raw12(void (*fn)(AOTCPUState *),
                               uint64_t a0 = 0, uint64_t a1 = 0, uint64_t a2 = 0, uint64_t a3 = 0,
                               uint64_t a4 = 0, uint64_t a5 = 0, uint64_t a6 = 0, uint64_t a7 = 0,
                               uint64_t a8 = 0, uint64_t a9 = 0, uint64_t a10 = 0, uint64_t a11 = 0) {
        if (!fn) return 0;
        ensureInitialized();
        AOTCPUState cpu{};
        cpu.x[0] = a0;
        cpu.x[1] = a1;
        cpu.x[2] = a2;
        cpu.x[3] = a3;
        cpu.x[4] = a4;
        cpu.x[5] = a5;
        cpu.x[6] = a6;
        cpu.x[7] = a7;
        cpu.x[30] = kGuestSentinelLr;
        if (stack_base && stack_base != MAP_FAILED) {
            uint8_t *sp_ptr = stack_base + kGuestThreadStackSize - 96U;
            auto *stack_args = reinterpret_cast<uint64_t *>(sp_ptr);
            stack_args[0] = a8;
            stack_args[1] = a9;
            stack_args[2] = a10;
            stack_args[3] = a11;
            cpu.sp = reinterpret_cast<uint64_t>(sp_ptr);
        }
        if (tls_base && tls_base != MAP_FAILED) {
            cpu.tpidr_el0 = reinterpret_cast<uint64_t>(tls_base);
        }
        fn(&cpu);
        return static_cast<int64_t>(cpu.x[0]);
    }

    static GuestThreadContext &current() {
        thread_local GuestThreadContext t_ctx;
        return t_ctx;
    }
};

} // namespace mali_bionic

namespace mali_bionic::aapcs64 {

template <typename T>
constexpr inline uint64_t marshalArgToXReg(T val) noexcept {
    if constexpr (std::is_pointer_v<T>) {
        return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(val));
    } else if constexpr (std::is_enum_v<T>) {
        using UT = std::underlying_type_t<T>;
        return static_cast<uint64_t>(static_cast<std::make_unsigned_t<UT>>(val));
    } else if constexpr (std::is_integral_v<T>) {
        if constexpr (sizeof(T) < 8) {
            return static_cast<uint64_t>(static_cast<std::make_unsigned_t<T>>(val));
        } else {
            return static_cast<uint64_t>(val);
        }
    } else {
        static_assert(sizeof(T) <= sizeof(uint64_t), "Composite AAPCS64 argument exceeds 8 bytes");
        uint64_t raw = 0;
        std::memcpy(&raw, &val, sizeof(T));
        return raw;
    }
}

template <typename Ret>
constexpr inline Ret unmarshalRetFromX0(uint64_t x0) noexcept {
    if constexpr (std::is_void_v<Ret>) {
        return;
    } else if constexpr (std::is_pointer_v<Ret>) {
        return reinterpret_cast<Ret>(static_cast<uintptr_t>(x0));
    } else if constexpr (std::is_enum_v<Ret>) {
        return static_cast<Ret>(static_cast<int32_t>(x0 & 0xFFFFFFFFULL));
    } else if constexpr (std::is_integral_v<Ret>) {
        return static_cast<Ret>(x0);
    }
}

template <typename CpuStateT>
struct Aapcs64StackFrameGuard {
    CpuStateT &cpu;
    uint64_t saved_callee_regs[12]; // x19..x30
    uint64_t saved_sp;

    Aapcs64StackFrameGuard(CpuStateT &c, uint8_t *stack_base, size_t stack_size, uintptr_t tls_base) noexcept
        : cpu(c), saved_sp(c.sp) {
        for (int i = 0; i < 12; ++i) {
            saved_callee_regs[i] = cpu.x[19 + i];
        }
        const uint64_t stack_lo = reinterpret_cast<uint64_t>(stack_base);
        const uint64_t stack_hi = stack_lo + stack_size;
        uint64_t new_sp = (saved_sp >= stack_lo + 16384 && saved_sp <= stack_hi)
                              ? ((saved_sp - 8192ULL) & ~0x3FULL)
                              : ((stack_hi - 4096ULL) & ~0x3FULL);
        cpu.sp = new_sp;
        cpu.x[29] = new_sp;
        cpu.x[30] = 0xDEAD0000ULL;
        cpu.tpidr_el0 = static_cast<uint64_t>(tls_base);
    }

    ~Aapcs64StackFrameGuard() noexcept {
        for (int i = 0; i < 12; ++i) {
            cpu.x[19 + i] = saved_callee_regs[i];
        }
        cpu.sp = saved_sp;
    }
};

template <std::size_t Idx, typename CpuStateT, typename ArgT>
inline void marshalSingleArgAt(CpuStateT &cpu, ArgT arg) noexcept {
    if constexpr (Idx < 8) {
        cpu.x[Idx] = marshalArgToXReg(arg);
    } else {
        *reinterpret_cast<uint64_t *>(
            static_cast<uintptr_t>(cpu.sp + (Idx - 8) * sizeof(uint64_t))) = marshalArgToXReg(arg);
    }
}

template <std::size_t N, typename CpuStateT, typename... Args, std::size_t... Is>
inline void marshalArgPackN(CpuStateT &cpu, std::index_sequence<Is...>, Args... args) noexcept {
    static_assert(sizeof...(Args) == N, "Arity mismatch in marshalArgPackN<N>");
    (marshalSingleArgAt<Is>(cpu, args), ...);
}

template <typename CpuStateT, typename... Args, std::size_t... Is>
inline void marshalArgPack(CpuStateT &cpu, std::index_sequence<Is...> seq, Args... args) noexcept {
    marshalArgPackN<sizeof...(Args)>(cpu, seq, args...);
}

template <typename FnSig>
struct Aapcs64FnTraits;

template <typename Ret, typename... Args>
struct Aapcs64FnTraits<Ret(Args...)> {
    using ReturnType = Ret;
    using ArgsTuple  = std::tuple<Args...>;
    static constexpr std::size_t kArity          = sizeof...(Args);
    static constexpr bool        kSpillsToStack  = (sizeof...(Args) > 8);
    static constexpr bool        kHasReturnValue = !std::is_void_v<Ret>;
};

template <typename Ret, typename... Args>
struct Aapcs64FnTraits<Ret (*)(Args...)> : Aapcs64FnTraits<Ret(Args...)> {};

template <typename FnSig>
struct Aapcs64Invoker;

template <typename Ret, typename... Args>
struct Aapcs64Invoker<Ret(Args...)> : Aapcs64FnTraits<Ret(Args...)> {
    using Traits = Aapcs64FnTraits<Ret(Args...)>;

    template <typename CpuStateT>
    static inline Ret invoke(void (*aot_fn)(CpuStateT *),
                             CpuStateT &cpu,
                             uint8_t *stack_base,
                             size_t stack_size,
                             uintptr_t tls_base,
                             Args... args) noexcept {
        Aapcs64StackFrameGuard<CpuStateT> frame(cpu, stack_base, stack_size, tls_base);
        if constexpr (Traits::kArity > 0) {
            marshalArgPackN<Traits::kArity>(cpu, std::index_sequence_for<Args...>{}, args...);
        }
        aot_fn(&cpu);
        if constexpr (Traits::kHasReturnValue) {
            return unmarshalRetFromX0<Ret>(cpu.x[0]);
        }
    }
};

template <typename Ret, typename... Args>
struct Aapcs64Invoker<Ret (*)(Args...)> : Aapcs64Invoker<Ret(Args...)> {};

template <std::size_t N, typename Ret = uint64_t, typename CpuStateT, typename... Args>
inline Ret callAapcs64AutoThunk(CpuStateT &cpu,
                                uint8_t *stack_base,
                                size_t stack_size,
                                void (*aot_fn)(CpuStateT *),
                                Args... args) noexcept {
    static_assert(sizeof...(Args) == N, "callAapcs64AutoThunk<N>: argument pack length must equal N");
    return Aapcs64Invoker<Ret(Args...)>::invoke(
        aot_fn, cpu, stack_base, stack_size, static_cast<uintptr_t>(cpu.tpidr_el0), args...);
}

template <typename FnSig, typename CpuStateT, typename... CallArgs>
inline typename Aapcs64FnTraits<FnSig>::ReturnType
callAapcs64AutoThunk(CpuStateT &cpu,
                     uint8_t *stack_base,
                     size_t stack_size,
                     void (*aot_fn)(CpuStateT *),
                     CallArgs... args) noexcept {
    static_assert(sizeof...(CallArgs) == Aapcs64FnTraits<FnSig>::kArity,
                  "callAapcs64AutoThunk<FnSig>: call arguments must match function signature arity");
    return Aapcs64Invoker<FnSig>::invoke(
        aot_fn, cpu, stack_base, stack_size, static_cast<uintptr_t>(cpu.tpidr_el0), args...);
}

template <typename Ret, typename CpuStateT, typename... Args>
inline Ret invokeLiftedAapcs64(void (*aot_fn)(CpuStateT *),
                               CpuStateT &cpu,
                               uint8_t *stack_base,
                               size_t stack_size,
                               uintptr_t tls_base,
                               Args... args) noexcept {
    return Aapcs64Invoker<Ret(Args...)>::invoke(aot_fn, cpu, stack_base, stack_size, tls_base, args...);
}

template <typename Ret, typename CpuStateT, typename... Args>
inline Ret invokeLiftedAapcs64(CpuStateT &cpu,
                               uint8_t *stack_base,
                               size_t stack_size,
                               void (*aot_fn)(CpuStateT *),
                               Args... args) noexcept {
    return callAapcs64AutoThunk<sizeof...(Args), Ret>(cpu, stack_base, stack_size, aot_fn, args...);
}

template <typename FnPtrT, typename CpuStateT, typename... CallArgs>
inline auto invokeLiftedByFnType(CpuStateT &cpu,
                                 uint8_t *stack_base,
                                 size_t stack_size,
                                 void (*aot_fn)(CpuStateT *),
                                 CallArgs... args) noexcept {
    return callAapcs64AutoThunk<FnPtrT>(cpu, stack_base, stack_size, aot_fn, args...);
}

} // namespace mali_bionic::aapcs64
