#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include "runtime_config.hpp"
#include <utility>
#include <vector>

#include "aot_cpu_state.h"

namespace mali_bionic {

/**
 * Classifies how a Bionic PLT stub lowers/executes on x86-64 without repeating
 * boilerplate per symbol.
 */
enum class StubKind : uint8_t {
    NoOp = 0,       ///< Leaves guest register state unchanged.
    ConstZero = 1,  ///< Sets `cpu->x[0] = 0`.
    ConstVal = 2,   ///< Sets `cpu->x[0] = const_val`.
    ReturnArg = 3,  ///< Sets `cpu->x[0] = cpu->x[arg_index]` (e.g. self/arg0).
    Custom = 4,     ///< Invokes registered `custom_fn(cpu)` handler.
};

using CustomStubFn = void (*)(AOTCPUState *cpu);

/** Declarative specification for one Bionic runtime stub entry. */
struct StubSpec {
    std::string symbol;
    StubKind kind = StubKind::ConstZero;
    int64_t const_val = 0;
    uint8_t arg_index = 0;
    CustomStubFn custom_fn = nullptr;
    std::string note;
};

namespace stub_dsl {

inline StubSpec noop(std::string sym, std::string note = "") {
    return StubSpec{std::move(sym), StubKind::NoOp, 0, 0, nullptr, std::move(note)};
}

inline StubSpec const_zero(std::string sym, std::string note = "") {
    return StubSpec{std::move(sym), StubKind::ConstZero, 0, 0, nullptr, std::move(note)};
}

inline StubSpec const_val(std::string sym, int64_t value, std::string note = "") {
    return StubSpec{std::move(sym), StubKind::ConstVal, value, 0, nullptr, std::move(note)};
}

template <int64_t Value>
inline StubSpec const_c(std::string sym, std::string note = "") {
    return StubSpec{std::move(sym), StubKind::ConstVal, Value, 0, nullptr, std::move(note)};
}

template <uint8_t ArgIdx>
inline StubSpec return_arg(std::string sym, std::string note = "") {
    static_assert(ArgIdx < 8, "AAPCS64 integer argument index must be in [0, 7]");
    return StubSpec{std::move(sym), StubKind::ReturnArg, 0, ArgIdx, nullptr, std::move(note)};
}

inline StubSpec custom(std::string sym, CustomStubFn fn, std::string note = "") {
    return StubSpec{std::move(sym), StubKind::Custom, 0, 0, fn, std::move(note)};
}

} // namespace stub_dsl

/**
 * Thread-safe registry that dispatches Bionic PLT symbols according to
 * declarative `StubSpec` rules and tracks per-symbol invocation counts.
 */
class BionicStubRegistry {
public:
    BionicStubRegistry() = default;

    void registerStub(StubSpec spec) {
        std::lock_guard<std::mutex> lk(mu_);
        std::string key = spec.symbol;
        auto it = entries_.find(key);
        if (it != entries_.end()) {
            it->second->spec = std::move(spec);
        } else {
            auto entry = std::make_unique<Entry>();
            entry->spec = std::move(spec);
            entries_.emplace(std::move(key), std::move(entry));
        }
    }

    void registerTable(std::initializer_list<StubSpec> specs) {
        for (const auto &s : specs) {
            registerStub(s);
        }
    }

    static void stubNoOp(AOTCPUState *) {}
    static void stubConstZero(AOTCPUState *cpu) { if (cpu) cpu->x[0] = 0; }
    static void stubConstOne(AOTCPUState *cpu) { if (cpu) cpu->x[0] = 1; }
    static void stubConstNegOne(AOTCPUState *cpu) { if (cpu) cpu->x[0] = static_cast<uint64_t>(-1LL); }
    static void stubConst34(AOTCPUState *cpu) { if (cpu) cpu->x[0] = 34ULL; }
    static void stubConst1000(AOTCPUState *cpu) { if (cpu) cpu->x[0] = 1000ULL; }
    static void stubConst4096(AOTCPUState *cpu) { if (cpu) cpu->x[0] = 4096ULL; }
    static void stubRetArg0(AOTCPUState *) {}
    static void stubRetArg1(AOTCPUState *cpu) { if (cpu) cpu->x[0] = cpu->x[1]; }
    static void stubRetArg2(AOTCPUState *cpu) { if (cpu) cpu->x[0] = cpu->x[2]; }

    static CustomStubFn resolveDispatchFn(const StubSpec &spec) {
        switch (spec.kind) {
            case StubKind::Custom:
                return spec.custom_fn;
            case StubKind::NoOp:
                return &stubNoOp;
            case StubKind::ConstZero:
                return &stubConstZero;
            case StubKind::ConstVal:
                if (spec.const_val == 0) return &stubConstZero;
                if (spec.const_val == 1) return &stubConstOne;
                if (spec.const_val == -1) return &stubConstNegOne;
                if (spec.const_val == 34) return &stubConst34;
                if (spec.const_val == 1000) return &stubConst1000;
                if (spec.const_val == 4096) return &stubConst4096;
                std::fprintf(stderr, "[BionicStubRegistry:WARN] unsupported ConstVal=%ld for exportAllStubs\n",
                             static_cast<long>(spec.const_val));
                return nullptr;
            case StubKind::ReturnArg:
                if (spec.arg_index == 0) return &stubRetArg0;
                if (spec.arg_index == 1) return &stubRetArg1;
                if (spec.arg_index == 2) return &stubRetArg2;
                std::fprintf(stderr, "[BionicStubRegistry:WARN] unsupported ReturnArg=%u for exportAllStubs\n",
                             spec.arg_index);
                return nullptr;
        }
        return nullptr;
    }

    CustomStubFn lookupCustomFn(const std::string &sym) const {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = entries_.find(sym);
        if (it == entries_.end()) {
            return nullptr;
        }
        return resolveDispatchFn(it->second->spec);
    }

    void exportAllStubs(std::unordered_map<std::string, CustomStubFn> &out) const {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto &kv : entries_) {
            if (CustomStubFn fn = resolveDispatchFn(kv.second->spec)) {
                out[kv.first] = fn;
            }
        }
    }

    bool dispatch(const std::string &sym, AOTCPUState *cpu) const {
        const Entry *entry = nullptr;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = entries_.find(sym);
            if (it == entries_.end()) return false;
            entry = it->second.get();
        }
        const uint64_t hit_n = entry->hits.fetch_add(1, std::memory_order_relaxed) + 1;
        if (traceEnabled() && (hit_n <= 4 || (hit_n & (hit_n - 1)) == 0)) {
            std::fprintf(stderr, "[bionic_stub_dsl] hit sym='%s' count=%llu\n",
                         sym.c_str(), static_cast<unsigned long long>(hit_n));
        }
        if (!cpu) return true;
        switch (entry->spec.kind) {
            case StubKind::NoOp:
                break;
            case StubKind::ConstZero:
                cpu->x[0] = 0;
                break;
            case StubKind::ConstVal:
                cpu->x[0] = static_cast<uint64_t>(entry->spec.const_val);
                break;
            case StubKind::ReturnArg:
                cpu->x[0] = cpu->x[entry->spec.arg_index & 7U];
                break;
            case StubKind::Custom:
                if (entry->spec.custom_fn) {
                    entry->spec.custom_fn(cpu);
                } else {
                    cpu->x[0] = 0;
                }
                break;
        }
        return true;
    }

    const StubSpec *find(const std::string &sym) const {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = entries_.find(sym);
        return (it != entries_.end()) ? &it->second->spec : nullptr;
    }

    uint64_t hitCount(const std::string &sym) const {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = entries_.find(sym);
        return (it != entries_.end()) ? it->second->hits.load(std::memory_order_relaxed) : 0;
    }

    size_t countByKind(StubKind kind) const {
        std::lock_guard<std::mutex> lk(mu_);
        size_t n = 0;
        for (const auto &kv : entries_) {
            if (kv.second->spec.kind == kind) ++n;
        }
        return n;
    }

    size_t size() const {
        std::lock_guard<std::mutex> lk(mu_);
        return entries_.size();
    }

    /** Returns all symbols with at least one hit, sorted descending by hit count. */
    std::vector<std::pair<std::string, uint64_t>> snapshotHits() const {
        std::vector<std::pair<std::string, uint64_t>> out;
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (const auto &kv : entries_) {
                uint64_t h = kv.second->hits.load(std::memory_order_relaxed);
                if (h > 0) out.emplace_back(kv.first, h);
            }
        }
        std::sort(out.begin(), out.end(), [](const auto &a, const auto &b) {
            return (a.second != b.second) ? (a.second > b.second) : (a.first < b.first);
        });
        return out;
    }

    static bool traceEnabled() {
        return RuntimeConfig::cached().stub_trace;
    }

    /** Returns the process-wide default Bionic stub registry populated by `src/bionic_runtime/`. */
    static BionicStubRegistry &defaultRegistry();

private:
    struct Entry {
        StubSpec spec;
        mutable std::atomic<uint64_t> hits{0};
    };

    mutable std::mutex mu_;
    std::unordered_map<std::string, std::unique_ptr<Entry>> entries_;
};

} // namespace mali_bionic
