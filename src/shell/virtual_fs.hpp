#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "shell/shell_context.hpp"

namespace artlet::shell {

enum class VfsStatus {
    Ok = 0,
    NotFound,
    PermissionDenied,
    ReadOnly,
    NotADirectory,
    IsADirectory,
    InvalidPath,
    IoError,
};

struct VfsEntry {
    std::string name;
    uint32_t mode = 0;   // POSIX st_mode (S_IFDIR / S_IFREG | perms)
    uint64_t size = 0;
    int64_t mtime = 0;
};

enum class VfsTargetKind {
    HostPath,
    VirtualDir,
    SyntheticFile,
};

struct VfsResolved {
    VfsStatus status = VfsStatus::NotFound;
    VfsTargetKind kind = VfsTargetKind::HostPath;
    std::string virtual_path;         // Normalized absolute Android path
    std::filesystem::path host_path;  // Valid when kind == HostPath
    std::filesystem::path host_root;  // Jail root for escape verification
    bool writable = false;
    std::string synthetic_content;    // Valid when kind == SyntheticFile
};

// Sandbox virtual filesystem shared by VirtualShellEngine and adb sync:.
// Completely lazy: host backing directories are created only on first access.
class VirtualFs {
public:
    explicit VirtualFs(const ShellEnvConfig& config);

    static std::string normalize_path(const std::string& raw, const std::string& cwd = "/");

    VfsResolved resolve(const std::string& raw_path,
                        const std::string& cwd,
                        const CallerIdentity& caller,
                        bool for_write, bool metadata_only = false) const;

    VfsStatus stat_path(const std::string& raw_path,
                        const std::string& cwd,
                        const CallerIdentity& caller,
                        VfsEntry* out_entry) const;

    VfsStatus list_dir(const std::string& raw_path,
                       const std::string& cwd,
                       const CallerIdentity& caller,
                       std::vector<VfsEntry>* out_entries) const;

    VfsStatus read_file(const std::string& raw_path,
                        const std::string& cwd,
                        const CallerIdentity& caller,
                        std::string* out_bytes) const;

    VfsStatus write_file(const std::string& raw_path,
                         const std::string& cwd,
                         const CallerIdentity& caller,
                         const void* data,
                         size_t size,
                         bool append,
                         uint32_t mode = 0644u,
                         bool create_parents = false) const;

    VfsStatus mkdir_path(const std::string& raw_path,
                         const std::string& cwd,
                         const CallerIdentity& caller,
                         bool parents) const;

    VfsStatus remove_path(const std::string& raw_path,
                          const std::string& cwd,
                          const CallerIdentity& caller,
                          bool recursive) const;

    static const char* status_message(VfsStatus st);

private:
    bool is_hidden_host_entry(const std::filesystem::path& p) const;
    bool ensure_inside_jail(const std::filesystem::path& candidate,
                            const std::filesystem::path& jail_root) const;
    std::string effective_package_name(const CallerIdentity& caller) const;

    ShellEnvConfig config_;
};

}  // namespace artlet::shell
