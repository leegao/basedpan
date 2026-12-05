#ifndef MALI_BIONIC_RUNTIME_GUEST_VFS_BRIDGE_HPP
#define MALI_BIONIC_RUNTIME_GUEST_VFS_BRIDGE_HPP

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace mali_bionic::vfs {

struct VirtualFileEntry {
    std::string guest_path;
    std::string host_backing_path;
    std::string in_memory_bytes;
    mode_t mode = 0100444;
};

enum class VfsAction {
    Passthrough,
    VirtualMemfd,
    HostRedirect,
    DenyEnoent,
};

struct ResolveResult {
    VfsAction action = VfsAction::Passthrough;
    std::string host_path;
    std::string virtual_bytes;
    mode_t mode = 0100444;
    int err = 0;
};

/// Thread-safe layered virtual filesystem bridge for Android guest paths
/// (`/vendor/etc/`, `/data/local/tmp/`, `/vendor/firmware/`, `/system/`, etc.).
///
/// Resolution precedence (deterministic, longest-prefix-first):
///   1. Exact virtual file match (`mountVirtualFile`) -> `memfd_create` / synthetic `stat`.
///   2. Host directory prefix mount (`mountHostPrefix` or `MALI_VFS_OVERLAY`), with
///      path-traversal canonicalization rejecting `..` escapes.
///   3. Device / kbase paths (`/dev/mali0`, `/dev/dma_heap/*`) -> `Passthrough`.
///   4. Android-path deny-list (`/vendor/*`, `/system/*`, `/apex/*`) when
///      `RuntimeConfig::cached().vfs_strict` is true -> `DenyEnoent`.
class GuestVfsBridge {
public:
    static GuestVfsBridge &instance();

    /// Register a host directory prefix mount (e.g. "/vendor/etc" -> "/host/etc").
    void mountHostPrefix(std::string guest_prefix, std::string host_dir);

    /// Register a single in-memory virtual file served via read-only memfd.
    void mountVirtualFile(std::string guest_path, std::string content, mode_t mode = 0100444);

    /// Resolve a guest path according to precedence rules.
    ResolveResult resolve(const char *guest_path) const;

    /// Open a guest path through the VFS bridge (creating a rewound memfd for virtual files).
    int openResolved(const char *guest_path,
                     int flags,
                     mode_t mode,
                     int dirfd = AT_FDCWD,
                     bool is_openat = false) const;

    /// Stat a guest path through the VFS bridge (synthesizes stat for virtual files).
    int statResolved(const char *guest_path, struct stat *out_st, bool follow_links = true) const;

    /// Check access permissions on a guest path through the VFS bridge.
    int accessResolved(const char *guest_path, int amode) const;

    /// Reset all programmatically registered mounts (for unit tests).
    void clearForTests();

private:
    struct PrefixMount {
        std::string guest_prefix;
        std::string host_dir;
    };

    GuestVfsBridge() = default;

    static std::string normalizePath(const std::string &path);
    static bool canonicalizeRelativeSuffix(const std::string &suffix, std::string &out_rel);
    static bool isAndroidRestrictedPath(const std::string &norm_path);
    static std::vector<PrefixMount> parseEnvOverlays(const std::string &spec);

    mutable std::mutex mu_;
    std::unordered_map<std::string, VirtualFileEntry> virtual_files_;
    std::vector<PrefixMount> host_mounts_;
};

} // namespace mali_bionic::vfs

#endif // MALI_BIONIC_RUNTIME_GUEST_VFS_BRIDGE_HPP
