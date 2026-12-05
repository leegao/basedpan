#pragma once

#include <algorithm>
#include <cctype>
#include <climits>
#include "elf64_image.hpp"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

namespace mali_bionic::oracle {

/// Candidate guest driver rejected during auto-discovery because its ELF
/// NT_GNU_BUILD_ID did not match the linked DDK profile.
struct RejectedDriverCandidate {
    std::string path;
    std::string actual_build_id;
};

/// Result of resolving which guest libGLES_mali*.so image to map at IMAGE_BASE.
struct DriverResolveResult {
    bool ok = false;
    bool explicit_env_used = false;
    bool explicit_env_missing = false;
    std::string selected_path;
    std::string selected_build_id;
    std::vector<RejectedDriverCandidate> mismatched_candidates;
    std::string error_message;
};

namespace detail {

inline uint16_t read_u16_le(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

inline uint32_t read_u32_le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

inline uint64_t read_u64_le(const uint8_t* p) {
    return static_cast<uint64_t>(read_u32_le(p)) |
           (static_cast<uint64_t>(read_u32_le(p + 4)) << 32);
}

inline size_t align4(size_t n) {
    return (n + 3U) & ~size_t(3U);
}

inline std::string bytes_to_lower_hex(const uint8_t* data, size_t len) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out.push_back(kHex[(data[i] >> 4) & 0xFU]);
        out.push_back(kHex[data[i] & 0xFU]);
    }
    return out;
}

/// Scans a raw ELF note buffer (from a PT_NOTE segment or SHT_NOTE section) for
/// NT_GNU_BUILD_ID (type 3, name "GNU") and writes its lowercase hex encoding.
inline bool scan_elf_note_buffer_for_build_id(const uint8_t* buf, size_t len, std::string& out_hex) {
    size_t pos = 0;
    while (pos + 12 <= len) {
        const uint32_t namesz = read_u32_le(buf + pos);
        const uint32_t descsz = read_u32_le(buf + pos + 4);
        const uint32_t type   = read_u32_le(buf + pos + 8);
        pos += 12;

        const size_t aligned_name = align4(namesz);
        const size_t aligned_desc = align4(descsz);
        if (aligned_name > len - pos || aligned_desc > len - pos - aligned_name) {
            break;
        }

        const uint8_t* name_ptr = buf + pos;
        const uint8_t* desc_ptr = buf + pos + aligned_name;

        const bool is_gnu_name =
            (namesz == 4 && std::memcmp(name_ptr, "GNU\0", 4) == 0) ||
            (namesz == 3 && std::memcmp(name_ptr, "GNU", 3) == 0);
        if (type == 3U && is_gnu_name && descsz > 0 && descsz <= 64U) {
            out_hex = bytes_to_lower_hex(desc_ptr, descsz);
            return true;
        }
        pos += aligned_name + aligned_desc;
    }
    return false;
}

inline void push_unique(std::vector<std::string>& dst, std::string value) {
    if (value.empty()) return;
    if (std::find(dst.begin(), dst.end(), value) == dst.end()) {
        dst.push_back(std::move(value));
    }
}

inline std::string dirname_of(const std::string& path) {
    const size_t slash = path.find_last_of('/');
    if (slash == std::string::npos) return {};
    if (slash == 0) return "/";
    return path.substr(0, slash);
}

inline bool read_file_range(std::ifstream& in, uint64_t offset, size_t len, std::vector<uint8_t>& out) {
    out.resize(len);
    in.clear();
    in.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    if (!in) return false;
    in.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(len));
    return in.gcount() == static_cast<std::streamsize>(len);
}

} // namespace detail

/// Returns the filename component after the last '/' (or the input itself if none).
inline std::string extract_basename(std::string_view path) {
    const size_t slash = path.find_last_of('/');
    if (slash == std::string_view::npos) return std::string(path);
    return std::string(path.substr(slash + 1));
}

/// Parses ELF64 little-endian NT_GNU_BUILD_ID from an in-memory ELF buffer via mali_elf_image.
inline bool parse_elf_gnu_build_id(const uint8_t* data, size_t size, std::string& out_hex) {
    if (!data || size == 0) { out_hex.clear(); return false; }
    return mali_bionic::elf::readGnuBuildIdFromMemory(std::span<const uint8_t>(data, size), out_hex);
}

/// Reads ELF64 NT_GNU_BUILD_ID directly from a file on disk via mali_elf_image.
inline bool read_elf_gnu_build_id_from_file(const char* path, std::string& out_hex) {
    if (!path || !path[0]) { out_hex.clear(); return false; }
    return mali_bionic::elf::readGnuBuildIdFromFile(path, out_hex);
}

inline bool build_id_matches(std::string_view actual_hex, std::string_view expected_prefix) {
    if (expected_prefix.empty()) return true;
    if (actual_hex.size() < expected_prefix.size()) return false;
    for (size_t i = 0; i < expected_prefix.size(); ++i) {
        const unsigned char a = static_cast<unsigned char>(actual_hex[i]);
        const unsigned char e = static_cast<unsigned char>(expected_prefix[i]);
        if (std::tolower(a) != std::tolower(e)) return false;
    }
    return true;
}

/// Resolves canonical directories containing the current executable (/proc/self/exe)
/// and the shared object owning symbol_addr (via dladdr).
inline std::vector<std::string> resolve_self_dirs(const void* symbol_addr) {
    std::vector<std::string> dirs;

    char exe_buf[PATH_MAX];
    const ssize_t exe_len = ::readlink("/proc/self/exe", exe_buf, sizeof(exe_buf) - 1);
    if (exe_len > 0) {
        exe_buf[exe_len] = '\0';
        detail::push_unique(dirs, detail::dirname_of(std::string(exe_buf)));
    }

    if (symbol_addr) {
        Dl_info dli{};
        if (dladdr(symbol_addr, &dli) && dli.dli_fname && dli.dli_fname[0]) {
            char resolved[PATH_MAX];
            if (realpath(dli.dli_fname, resolved)) {
                detail::push_unique(dirs, detail::dirname_of(std::string(resolved)));
            } else {
                detail::push_unique(dirs, detail::dirname_of(std::string(dli.dli_fname)));
            }
        }
    }
    return dirs;
}

/// Builds the ordered search list for guest libc++_shared.so, preferring an explicit
/// env override, then co-located bundle files next to the binary, then repo/CWD paths.
inline std::vector<std::string> build_libcpp_candidates(const char* env_libcpp,
                                                        const std::vector<std::string>& self_dirs) {
    std::vector<std::string> out;
    if (env_libcpp && env_libcpp[0]) {
        detail::push_unique(out, env_libcpp);
    }
    for (const auto& d : self_dirs) {
        detail::push_unique(out, d + "/libc++_shared.so");
        detail::push_unique(out, d + "/ddk/libc++_shared.so");
        detail::push_unique(out, d + "/../ddk/libc++_shared.so");
        detail::push_unique(out, d + "/../../ddk/libc++_shared.so");
        detail::push_unique(out, d + "/../../../ddk/libc++_shared.so");
    }
    detail::push_unique(out, "ddk/libc++_shared.so");
    detail::push_unique(out, "libc++_shared.so");
    return out;
}

/// Builds the ordered auto-discovery list for guest libGLES_mali*.so when no explicit
/// environment override is set. Prioritizes the profile-specific filename co-located
/// with the executable before falling back to CWD and generic libGLES_mali.so paths.
inline std::vector<std::string> build_driver_candidates(const char* default_so_path,
                                                        const std::vector<std::string>& self_dirs) {
    const std::string prof_rel = (default_so_path && default_so_path[0])
                                     ? std::string(default_so_path)
                                     : std::string("ddk/libGLES_mali.so");
    const std::string prof_base = extract_basename(prof_rel);

    std::vector<std::string> out;
    for (const auto& d : self_dirs) {
        detail::push_unique(out, d + "/" + prof_base);
        detail::push_unique(out, d + "/" + prof_rel);
        detail::push_unique(out, d + "/../" + prof_rel);
        detail::push_unique(out, d + "/../../" + prof_rel);
        detail::push_unique(out, d + "/../../../" + prof_rel);
    }

    detail::push_unique(out, prof_rel);
    detail::push_unique(out, prof_base);

    for (const auto& d : self_dirs) {
        detail::push_unique(out, d + "/libGLES_mali.so");
        detail::push_unique(out, d + "/ddk/libGLES_mali.so");
        detail::push_unique(out, d + "/../ddk/libGLES_mali.so");
        detail::push_unique(out, d + "/../../ddk/libGLES_mali.so");
        detail::push_unique(out, d + "/../../../ddk/libGLES_mali.so");
    }

    detail::push_unique(out, "./libGLES_mali.so");
    detail::push_unique(out, "./ddk/libGLES_mali.so");
    detail::push_unique(out, "ddk/libGLES_mali.so");
    detail::push_unique(out, "libGLES_mali.so");
    detail::push_unique(out, "libGLES_mali.r44p1.so");
    detail::push_unique(out, "libGLES_mali.r44.so");
    detail::push_unique(out, "../libGLES_mali.so");
    detail::push_unique(out, "src/aot/libGLES_mali.so");
    detail::push_unique(out, "src/aot/driver/r54p3-00eac0-6eda07/lib64/egl/libGLES_mali.so");
    return out;
}

/// Resolves and Build-ID-validates the guest driver .so for the active DDK profile.
/// Rejects candidates whose ELF NT_GNU_BUILD_ID does not match expected_build_id_short
/// unless allow_mismatch is true.
inline DriverResolveResult resolve_driver_image(const char* ddk_tag,
                                                const char* expected_build_id_short,
                                                const char* default_so_path,
                                                const char* env_ddk_lib,
                                                const char* env_driver_so,
                                                const std::vector<std::string>& self_dirs,
                                                bool allow_mismatch) {
    DriverResolveResult res;
    const std::string tag = (ddk_tag && ddk_tag[0]) ? ddk_tag : "<unknown>";
    const std::string expected = (expected_build_id_short && expected_build_id_short[0])
                                     ? expected_build_id_short
                                     : "";
    const std::string prof_rel = (default_so_path && default_so_path[0])
                                     ? default_so_path
                                     : "ddk/libGLES_mali.so";
    const std::string prof_base = extract_basename(prof_rel);

    const char* explicit_path = nullptr;
    const char* explicit_env_name = nullptr;
    if (env_ddk_lib && env_ddk_lib[0]) {
        explicit_path = env_ddk_lib;
        explicit_env_name = "MALI_DDK_LIB";
    } else if (env_driver_so && env_driver_so[0]) {
        explicit_path = env_driver_so;
        explicit_env_name = "MALI_AOT_DRIVER_SO";
    }

    if (explicit_path) {
        res.explicit_env_used = true;
        if (::access(explicit_path, R_OK) != 0) {
            res.explicit_env_missing = true;
            std::ostringstream oss;
            oss << "[MALI_ICD] ERROR: " << explicit_env_name << "='" << explicit_path
                << "' is not readable for ddk_tag='" << tag << "'.\n";
            res.error_message = oss.str();
            return res;
        }
        std::string actual_id;
        read_elf_gnu_build_id_from_file(explicit_path, actual_id);
        if (!allow_mismatch && !expected.empty() && !build_id_matches(actual_id, expected)) {
            res.mismatched_candidates.push_back({explicit_path, actual_id});
            std::ostringstream oss;
            oss << "[MALI_ICD] ERROR: Guest driver ELF Build-ID mismatch for ddk_tag='" << tag << "'.\n"
                << "  Path:     " << explicit_path << " (from " << explicit_env_name << ")\n"
                << "  Expected: NT_GNU_BUILD_ID prefix '" << expected << "' (" << prof_base << ")\n"
                << "  Actual:   '" << (actual_id.empty() ? "<missing/unreadable>" : actual_id) << "'\n"
                << "  Hint:     Point MALI_AOT_DRIVER_SO to " << prof_base
                << ", place it next to the compiler binary, or set MALI_AOT_ALLOW_BUILD_ID_MISMATCH=1 (unsafe).\n";
            res.error_message = oss.str();
            return res;
        }
        res.ok = true;
        res.selected_path = explicit_path;
        res.selected_build_id = actual_id;
        return res;
    }

    const auto candidates = build_driver_candidates(default_so_path, self_dirs);
    for (const auto& cand : candidates) {
        if (::access(cand.c_str(), R_OK) != 0) continue;
        std::string actual_id;
        read_elf_gnu_build_id_from_file(cand.c_str(), actual_id);
        if (!allow_mismatch && !expected.empty() && !build_id_matches(actual_id, expected)) {
            res.mismatched_candidates.push_back({cand, actual_id});
            continue;
        }
        res.ok = true;
        res.selected_path = cand;
        res.selected_build_id = actual_id;
        return res;
    }

    std::ostringstream oss;
    oss << "[MALI_ICD] ERROR: Could not locate a matching guest driver for ddk_tag='" << tag << "'.\n"
        << "  Expected: " << prof_base;
    if (!expected.empty()) {
        oss << " (NT_GNU_BUILD_ID prefix '" << expected << "')";
    }
    oss << "\n";
    if (!res.mismatched_candidates.empty()) {
        oss << "  Skipped mismatched candidate(s):\n";
        for (const auto& m : res.mismatched_candidates) {
            oss << "    - " << m.path << " (Build-ID: '"
                << (m.actual_build_id.empty() ? "<missing/unreadable>" : m.actual_build_id) << "')\n";
        }
    }
    oss << "  Hint:     Place " << prof_base
        << " next to the compiler binary or set MALI_AOT_DRIVER_SO=/path/to/" << prof_base << ".\n";
    res.error_message = oss.str();
    return res;
}

} // namespace mali_bionic::oracle
