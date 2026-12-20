#include "platform/app_paths.hpp"
#include "shell/virtual_fs.hpp"
#include "platform/virtual_files.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <fstream>
#include <sstream>

#include "runtime/backend.hpp"
#include "shell/virtual_shell.hpp"

namespace artlet::shell {
namespace {

namespace fs = std::filesystem;

std::vector<std::string> split_segments(const std::string& path) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i < path.size()) {
        while (i < path.size() && path[i] == '/') ++i;
        if (i >= path.size()) break;
        size_t j = path.find('/', i);
        if (j == std::string::npos) j = path.size();
        out.emplace_back(path.substr(i, j - i));
        i = j;
    }
    return out;
}

std::string join_subpath(const std::vector<std::string>& segs, size_t start_idx) {
    std::string out;
    for (size_t i = start_idx; i < segs.size(); ++i) {
        if (!out.empty()) out.push_back('/');
        out += segs[i];
    }
    return out;
}

VfsEntry make_dir_entry(std::string name, uint32_t perms = 0755u) {
    VfsEntry e;
    e.name = std::move(name);
    e.mode = static_cast<uint32_t>(S_IFDIR) | (perms & 07777u);
    e.size = 4096;
    e.mtime = 0;
    return e;
}

VfsEntry make_file_entry(std::string name, uint64_t size, uint32_t perms = 0644u, int64_t mtime = 0) {
    VfsEntry e;
    e.name = std::move(name);
    e.mode = static_cast<uint32_t>(S_IFREG) | (perms & 07777u);
    e.size = size;
    e.mtime = mtime;
    return e;
}

bool stat_host_file(const fs::path& p, VfsEntry* out, const std::string& display_name) {
    struct stat st {};
    if (::lstat(p.c_str(), &st) != 0) return false;
    if (out) {
        out->name = display_name;
        out->mode = static_cast<uint32_t>(st.st_mode);
        out->size = st.st_size >= 0 ? static_cast<uint64_t>(st.st_size) : 0u;
        out->mtime = static_cast<int64_t>(st.st_mtime);
    }
    return true;
}

}  // namespace

VirtualFs::VirtualFs(const ShellEnvConfig& config) : config_(config) {}

std::string VirtualFs::normalize_path(const std::string& raw, const std::string& cwd) {
    std::string combined = raw;
    if (combined.empty()) {
        combined = cwd.empty() ? "/" : cwd;
    } else if (combined[0] != '/') {
        std::string base = cwd.empty() ? "/" : cwd;
        if (base.back() != '/') base.push_back('/');
        combined = base + combined;
    }
    std::vector<std::string> stack;
    for (const auto& seg : split_segments(combined)) {
        if (seg.empty() || seg == ".") continue;
        if (seg == "..") {
            if (!stack.empty()) stack.pop_back();
            continue;
        }
        stack.push_back(seg);
    }
    if (stack.empty()) return "/";
    std::string out;
    for (const auto& seg : stack) {
        out.push_back('/');
        out += seg;
    }
    return out;
}

std::string VirtualFs::effective_package_name(const CallerIdentity& caller) const {
    if (!caller.package_name.empty()) return caller.package_name;
    if (!config_.package_name.empty()) return config_.package_name;
    if (config_.backend) {
        auto st = config_.backend->status_json();
        if (st.is_object() && st.has("packageName")) {
            auto pkg = st.get("packageName").as_string();
            if (!pkg.empty()) return pkg;
        }
    }
    return {};
}

bool VirtualFs::is_hidden_host_entry(const fs::path& p) const {
    const std::string name = p.filename().string();
    return name == "artlet.sock";
}

bool VirtualFs::ensure_inside_jail(const fs::path& candidate, const fs::path& jail_root) const {
    if (jail_root.empty()) return false;
    std::error_code ec;
    fs::path norm_root = fs::weakly_canonical(jail_root, ec);
    if (ec) norm_root = jail_root.lexically_normal();
    fs::path norm_cand = fs::weakly_canonical(candidate, ec);
    if (ec) norm_cand = candidate.lexically_normal();

    auto rit = norm_root.begin();
    auto cit = norm_cand.begin();
    for (; rit != norm_root.end(); ++rit, ++cit) {
        if (cit == norm_cand.end() || *rit != *cit) {
            return false;
        }
    }
    return true;
}

VfsResolved VirtualFs::resolve(const std::string& raw_path,
                               const std::string& cwd,
                               const CallerIdentity& caller,
                               bool for_write, bool metadata_only) const {
    VfsResolved res;
    if (raw_path.find('\0') != std::string::npos) {
        res.status = VfsStatus::InvalidPath;
        return res;
    }
    const std::string norm = normalize_path(raw_path, cwd);
    res.virtual_path = norm;
    const auto segs = split_segments(norm);

    if (segs.empty()) {
        res.kind = VfsTargetKind::VirtualDir;
        res.writable = false;
        res.status = for_write ? VfsStatus::ReadOnly : VfsStatus::Ok;
        return res;
    }

    auto resolve_host_mount = [&](const fs::path& root,
                                  size_t start_idx,
                                  uint32_t required_cap,
                                  bool writable) -> VfsResolved {
        VfsResolved out;
        out.virtual_path = norm;
        out.kind = VfsTargetKind::HostPath;
        out.host_root = root;
        out.writable = writable;
        if (required_cap != kCapNone && !caller.has_cap(required_cap)) {
            out.status = VfsStatus::PermissionDenied;
            return out;
        }
        if (for_write && !writable) {
            out.status = VfsStatus::ReadOnly;
            return out;
        }
        if (root.empty()) {
            out.status = VfsStatus::NotFound;
            return out;
        }
        const std::string sub = join_subpath(segs, start_idx);
        fs::path target = sub.empty() ? root : (root / sub);
        if (vfs::paths::installed()) {
            auto intent = for_write ? vfs::paths::Intent::Mutate : vfs::paths::Intent::Read;
            auto host = vfs::paths::resolve(AT_FDCWD, fs::absolute(target).c_str(), intent);
            if (host.empty()) {
                out.status = VfsStatus::PermissionDenied;
                return out;
            }
            target = host;
        }
        if (is_hidden_host_entry(target)) {
            out.status = VfsStatus::PermissionDenied;
            return out;
        }
        if (!ensure_inside_jail(target, root)) {
            out.status = VfsStatus::PermissionDenied;
            return out;
        }
        out.host_path = std::move(target);
        out.status = VfsStatus::Ok;
        return out;
    };

    if (segs[0] == "mnt" && segs.size() >= 2 && segs[1] == "sdcard") {
        return resolve_host_mount(config_.data_dir / "storage" / "emulated" / "0", 2, kCapAppFs,
                                  true);
    }
    // /sdcard/... or /storage/emulated/0/...
    if (segs[0] == "sdcard") {
        return resolve_host_mount(config_.data_dir / "storage" / "emulated" / "0", 1, kCapAppFs,
                                  true);
    }
    if (segs[0] == "storage") {
        if (segs.size() >= 3 && segs[1] == "self" && segs[2] == "primary")
            return resolve_host_mount(config_.data_dir / "storage" / "emulated" / "0", 3, kCapAppFs,
                                      true);
        if (segs.size() == 1 ||
            (segs.size() == 2 && (segs[1] == "emulated" || segs[1] == "self"))) {
            res.kind = VfsTargetKind::VirtualDir;
            res.status = for_write ? VfsStatus::ReadOnly : VfsStatus::Ok;
            return res;
        }
        if (segs.size() >= 3 && segs[1] == "emulated" && segs[2] == "0") {
            return resolve_host_mount(config_.data_dir / "storage" / "emulated" / "0", 3, kCapAppFs,
                                      true);
        }
        res.status = VfsStatus::NotFound;
        return res;
    }

    // /data/...
    if (segs[0] == "data") {
        if (segs.size() == 1) {
            res.kind = VfsTargetKind::VirtualDir;
            res.status = for_write ? VfsStatus::ReadOnly : VfsStatus::Ok;
            return res;
        }
        if (segs[1] == "local") {
            if (segs.size() == 2) {
                if (!caller.has_cap(kCapTmpFs)) {
                    res.status = VfsStatus::PermissionDenied;
                    return res;
                }
                res.kind = VfsTargetKind::VirtualDir;
                res.status = for_write ? VfsStatus::ReadOnly : VfsStatus::Ok;
                return res;
            }
            if (segs[2] == "tmp") {
                return resolve_host_mount(config_.data_dir / "tmp", 3, kCapTmpFs, true);
            }
            res.status = VfsStatus::NotFound;
            return res;
        }
        const std::string pkg = effective_package_name(caller);
        if (segs[1] == "data") {
            if (segs.size() == 2) {
                if (caller.role == CallerRole::App) {
                    res.status = VfsStatus::PermissionDenied;
                    return res;
                }
                res.kind = VfsTargetKind::VirtualDir;
                res.status = for_write ? VfsStatus::ReadOnly : VfsStatus::Ok;
                return res;
            }
            if (!pkg.empty() && segs[2] == pkg) {
                return resolve_host_mount(config_.data_dir / "app", 3, kCapAppFs, true);
            }
            res.status = (caller.role == CallerRole::App) ? VfsStatus::PermissionDenied : VfsStatus::NotFound;
            return res;
        }
        if (segs[1] == "user") {
            if (segs.size() <= 3 && (segs.size() == 2 || segs[2] == "0")) {
                if (caller.role == CallerRole::App) {
                    res.status = VfsStatus::PermissionDenied;
                    return res;
                }
                res.kind = VfsTargetKind::VirtualDir;
                res.status = for_write ? VfsStatus::ReadOnly : VfsStatus::Ok;
                return res;
            }
            if (segs.size() >= 4 && segs[2] == "0" && !pkg.empty() && segs[3] == pkg) {
                return resolve_host_mount(config_.data_dir / "app", 4, kCapAppFs, true);
            }
            res.status = (caller.role == CallerRole::App) ? VfsStatus::PermissionDenied : VfsStatus::NotFound;
            return res;
        }
        res.status = VfsStatus::NotFound;
        return res;
    }

    if (vfs::managed(norm)) {
        if (for_write) {
            res.status = VfsStatus::ReadOnly;
            return res;
        }
        vfs::Node node;
        auto source = caller.role == CallerRole::App ? vfs::Source::Shell : vfs::Source::AdbShell;
        int error = vfs::lookup(norm, node, !metadata_only, source, "lookup");
        if (error) {
            res.status = error == EACCES    ? VfsStatus::PermissionDenied
                         : error == ENOTDIR ? VfsStatus::NotADirectory
                                            : VfsStatus::NotFound;
            return res;
        }
        res.kind = S_ISDIR(node.mode) ? VfsTargetKind::VirtualDir : VfsTargetKind::SyntheticFile;
        res.synthetic_content = std::move(node.data);
        res.status = VfsStatus::Ok;
        return res;
    }

    // /system/... (read-only virtual + runtime pack framework)
    if (segs[0] == "system") {
        if (for_write) {
            res.status = VfsStatus::ReadOnly;
            return res;
        }
        if (segs.size() == 1) {
            res.kind = VfsTargetKind::VirtualDir;
            res.status = VfsStatus::Ok;
            return res;
        }
        if (segs.size() >= 2 && (segs[1] == "fonts" || segs[1] == "etc" || segs[1] == "lib64") &&
            !config_.runtime_pack_dir.empty())
            return resolve_host_mount(config_.runtime_pack_dir / segs[1], 2, kCapBasicInfo, false);
        if (norm == "/system/framework/framework-res.apk" && !config_.runtime_pack_dir.empty())
            return resolve_host_mount(config_.runtime_pack_dir / "framework", 2, kCapBasicInfo,
                                      false);
        if (segs.size() >= 2 && segs[1] == "framework" && !config_.runtime_pack_dir.empty()) {
            return resolve_host_mount(config_.runtime_pack_dir / "bootclasspath", 2, kCapBasicInfo, false);
        }
        res.status = VfsStatus::NotFound;
        return res;
    }

    // /dev/null and /dev/tty convenience
    if (norm == "/dev/null") {
        res.kind = VfsTargetKind::SyntheticFile;
        res.writable = true;
        res.status = VfsStatus::Ok;
        return res;
    }

    res.status = VfsStatus::NotFound;
    return res;
}

VfsStatus VirtualFs::stat_path(const std::string& raw_path,
                               const std::string& cwd,
                               const CallerIdentity& caller,
                               VfsEntry* out_entry) const {
    const auto r = resolve(raw_path, cwd, caller, false, true);
    if (r.status != VfsStatus::Ok) return r.status;
    const std::string name = fs::path(r.virtual_path).filename().string();
    const std::string display = name.empty() ? "/" : name;

    if (r.kind == VfsTargetKind::VirtualDir) {
        if (out_entry) *out_entry = make_dir_entry(display);
        return VfsStatus::Ok;
    }
    if (r.kind == VfsTargetKind::SyntheticFile) {
        uint32_t perms = (r.virtual_path.rfind("/system/bin/", 0) == 0) ? 0755u : 0444u;
        if (out_entry) *out_entry = make_file_entry(display, r.synthetic_content.size(), perms);
        return VfsStatus::Ok;
    }
    // Host-backed mount root (lazy dir): if the mount root itself hasn't been created yet,
    // report it as an existing empty directory without touching disk on stat!
    if (r.host_path == r.host_root && !fs::exists(r.host_path)) {
        if (out_entry) *out_entry = make_dir_entry(display, 0771u);
        return VfsStatus::Ok;
    }
    if (!stat_host_file(r.host_path, out_entry, display)) {
        return VfsStatus::NotFound;
    }
    return VfsStatus::Ok;
}

VfsStatus VirtualFs::list_dir(const std::string& raw_path,
                              const std::string& cwd,
                              const CallerIdentity& caller,
                              std::vector<VfsEntry>* out_entries) const {
    if (!out_entries) return VfsStatus::InvalidPath;
    out_entries->clear();
    const auto r = resolve(raw_path, cwd, caller, false);
    if (r.status != VfsStatus::Ok) return r.status;

    if (r.kind == VfsTargetKind::SyntheticFile) return VfsStatus::NotADirectory;
    if (r.kind == VfsTargetKind::VirtualDir) {
        const std::string& vp = r.virtual_path;
        if (vp == "/") {
            out_entries->push_back(make_dir_entry("data"));
            out_entries->push_back(make_dir_entry("proc"));
            out_entries->push_back(make_dir_entry("sys"));
            out_entries->push_back(make_dir_entry("sdcard"));
            out_entries->push_back(make_dir_entry("storage"));
            out_entries->push_back(make_dir_entry("system"));
        } else if (vp == "/storage") {
            out_entries->push_back(make_dir_entry("emulated"));
        } else if (vp == "/storage/emulated") {
            out_entries->push_back(make_dir_entry("0"));
        } else if (vp == "/data") {
            if (caller.has_cap(kCapTmpFs)) out_entries->push_back(make_dir_entry("local"));
            out_entries->push_back(make_dir_entry("data"));
            out_entries->push_back(make_dir_entry("user"));
        } else if (vp == "/data/local") {
            out_entries->push_back(make_dir_entry("tmp", 0771u));
        } else if (vp == "/data/user") {
            out_entries->push_back(make_dir_entry("0"));
        } else if (vp == "/data/data" || vp == "/data/user/0") {
            const std::string pkg = effective_package_name(caller);
            if (!pkg.empty()) out_entries->push_back(make_dir_entry(pkg, 0700u));
        } else if (vp == "/system") {
            out_entries->push_back(make_file_entry("build.prop", 0, 0444u));
            out_entries->push_back(make_dir_entry("bin"));
            if (!config_.runtime_pack_dir.empty()) out_entries->push_back(make_dir_entry("framework"));
        } else if (vfs::managed(vp)) {
            vfs::Node node;
            auto source = caller.role == CallerRole::App ? vfs::Source::Shell : vfs::Source::AdbShell;
            int err = vfs::lookup(vp, node, true, source, "list");
            if (err) return err == EACCES ? VfsStatus::PermissionDenied : VfsStatus::NotFound;
            for (const auto& child : node.children)
                out_entries->push_back({child.name, static_cast<uint32_t>(child.mode), 0, 0});
        }
        std::sort(out_entries->begin(), out_entries->end(),
                  [](const VfsEntry& a, const VfsEntry& b) { return a.name < b.name; });
        return VfsStatus::Ok;
    }

    // Host-backed directory
    std::error_code ec;
    if (!fs::exists(r.host_path, ec)) {
        if (r.host_path == r.host_root) {
            return VfsStatus::Ok;  // Lazy uncreated mount root -> empty directory
        }
        return VfsStatus::NotFound;
    }
    if (!fs::is_directory(r.host_path, ec)) {
        return VfsStatus::NotADirectory;
    }
    for (const auto& de : fs::directory_iterator(r.host_path, ec)) {
        if (is_hidden_host_entry(de.path())) continue;
        if (vfs::paths::installed() && vfs::paths::resolve(AT_FDCWD, de.path().c_str()).empty())
            continue;
        VfsEntry e;
        if (stat_host_file(de.path(), &e, de.path().filename().string())) {
            out_entries->push_back(std::move(e));
        }
    }
    std::sort(out_entries->begin(), out_entries->end(),
              [](const VfsEntry& a, const VfsEntry& b) { return a.name < b.name; });
    return VfsStatus::Ok;
}

VfsStatus VirtualFs::read_file(const std::string& raw_path,
                               const std::string& cwd,
                               const CallerIdentity& caller,
                               std::string* out_bytes) const {
    if (!out_bytes) return VfsStatus::InvalidPath;
    out_bytes->clear();
    const auto r = resolve(raw_path, cwd, caller, false);
    if (r.status != VfsStatus::Ok) return r.status;
    if (r.kind == VfsTargetKind::VirtualDir) return VfsStatus::IsADirectory;
    if (r.kind == VfsTargetKind::SyntheticFile) {
        *out_bytes = r.synthetic_content;
        return VfsStatus::Ok;
    }

    std::error_code ec;
    if (!fs::exists(r.host_path, ec)) return VfsStatus::NotFound;
    if (fs::is_directory(r.host_path, ec)) return VfsStatus::IsADirectory;

    std::ifstream ifs(r.host_path, std::ios::binary);
    if (!ifs) return VfsStatus::IoError;
    std::ostringstream oss;
    oss << ifs.rdbuf();
    *out_bytes = oss.str();
    return VfsStatus::Ok;
}

VfsStatus VirtualFs::write_file(const std::string& raw_path,
                                const std::string& cwd,
                                const CallerIdentity& caller,
                                const void* data,
                                size_t size,
                                bool append,
                                uint32_t mode,
                                bool create_parents) const {
    const auto r = resolve(raw_path, cwd, caller, true);
    if (r.status != VfsStatus::Ok) return r.status;
    if (r.virtual_path == "/dev/null") return VfsStatus::Ok;
    if (r.kind != VfsTargetKind::HostPath) return VfsStatus::ReadOnly;

    std::error_code ec;
    if (fs::is_directory(r.host_path, ec)) return VfsStatus::IsADirectory;
    fs::path parent = r.host_path.parent_path();
    if (!parent.empty()) {
        if (parent == r.host_root || create_parents) {
            fs::create_directories(parent, ec);
            if (ec) return VfsStatus::IoError;
        } else if (!fs::is_directory(parent, ec)) {
            return VfsStatus::NotFound;
        }
    }
    if (!ensure_inside_jail(r.host_path, r.host_root)) {
        return VfsStatus::PermissionDenied;
    }

    std::ios::openmode om = std::ios::binary | std::ios::out | (append ? std::ios::app : std::ios::trunc);
    std::ofstream ofs(r.host_path, om);
    if (!ofs) return VfsStatus::IoError;
    if (data && size > 0) {
        ofs.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
    }
    if (!ofs.good()) return VfsStatus::IoError;
    ofs.close();
    if (mode != 0) {
        ::chmod(r.host_path.c_str(), static_cast<mode_t>(mode & 0777u));
    }
    return VfsStatus::Ok;
}

VfsStatus VirtualFs::mkdir_path(const std::string& raw_path,
                                const std::string& cwd,
                                const CallerIdentity& caller,
                                bool parents) const {
    const auto r = resolve(raw_path, cwd, caller, true);
    if (r.status != VfsStatus::Ok) return r.status;
    if (r.kind != VfsTargetKind::HostPath) return VfsStatus::ReadOnly;

    std::error_code ec;
    fs::create_directories(r.host_root, ec);
    if (parents) {
        fs::create_directories(r.host_path, ec);
    } else {
        fs::create_directory(r.host_path, ec);
    }
    return ec ? VfsStatus::IoError : VfsStatus::Ok;
}

VfsStatus VirtualFs::remove_path(const std::string& raw_path,
                                 const std::string& cwd,
                                 const CallerIdentity& caller,
                                 bool recursive) const {
    const auto r = resolve(raw_path, cwd, caller, true);
    if (r.status != VfsStatus::Ok) return r.status;
    if (r.kind != VfsTargetKind::HostPath) return VfsStatus::ReadOnly;
    if (r.host_path == r.host_root) return VfsStatus::PermissionDenied;

    std::error_code ec;
    if (!fs::exists(r.host_path, ec)) return VfsStatus::NotFound;
    if (fs::is_directory(r.host_path, ec) && !recursive) {
        return VfsStatus::IsADirectory;
    }
    if (recursive) {
        fs::remove_all(r.host_path, ec);
    } else {
        fs::remove(r.host_path, ec);
    }
    return ec ? VfsStatus::IoError : VfsStatus::Ok;
}

const char* VirtualFs::status_message(VfsStatus st) {
    switch (st) {
        case VfsStatus::Ok: return "Success";
        case VfsStatus::NotFound: return "No such file or directory";
        case VfsStatus::PermissionDenied: return "Permission denied";
        case VfsStatus::ReadOnly: return "Read-only file system";
        case VfsStatus::NotADirectory: return "Not a directory";
        case VfsStatus::IsADirectory: return "Is a directory";
        case VfsStatus::InvalidPath: return "Invalid path";
        case VfsStatus::IoError: return "I/O error";
    }
    return "Unknown error";
}

}  // namespace artlet::shell
