#include "platform/virtual_files.hpp"
#include "platform/guest_session.hpp"
#include "platform/resource_limits.hpp"
#include "guest/proc_maps.hpp"
#include "platform/app_paths.hpp"
#include "platform/file_policy.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <limits.h>
#include <mutex>
#include <unistd.h>

namespace artlet::vfs {
namespace {
namespace fs = std::filesystem;

std::mutex config_mu;
Device device;
std::atomic<bool> tracing{false};
std::map<std::string, uint64_t> counters;
std::string normalize(std::string_view raw) {
    auto path = fs::path(raw).lexically_normal().string();
    while (path.size() > 1 && path.back() == '/')
        path.pop_back();
    return path;
}

bool rooted(std::string_view path, std::string_view root) {
    return path.starts_with(root) && (path.size() == root.size() || path[root.size()] == '/');
}

bool has_file_size(std::string_view path) {
    return path == "/system/build.prop" || path.starts_with("/system/bin/");
}

int fail(int e) {
    errno = e;
    return -1;
}

// Keep real descriptors so dup, poll, stdio, the VM and guest read(2) all work.
// Never identify a descriptor by its number alone after close/reuse.
struct Handle {
    dev_t dev;
    ino_t ino;
    std::string path;
    mode_t mode;
};
std::mutex fd_mu;
std::map<int, Handle> handles;
std::map<std::pair<dev_t, ino_t>, std::string> directories;
fs::path backing;

bool same(const Handle& h, const struct stat& st) {
    return h.dev == st.st_dev && h.ino == st.st_ino;
}

std::string tracked(int fd, const struct stat& st, mode_t* mode = nullptr) {
    std::lock_guard lock(fd_mu);
    if (S_ISDIR(st.st_mode)) {
        auto it = directories.find({st.st_dev, st.st_ino});
        if (mode) *mode = S_IFDIR | 0555;
        return it == directories.end() ? "" : it->second;
    }
    auto snapshot = [mode](const Handle& handle) {
        if (mode) *mode = handle.mode;
        return handle.path;
    };
    if (auto it = handles.find(fd); it != handles.end()) {
        if (same(it->second, st)) return snapshot(it->second);
        handles.erase(it);
    }
    // Also recognize duplicated anonymous snapshots.
    if (!st.st_nlink) {
        for (const auto& [_, h] : handles)
            if (same(h, st)) return snapshot(h);
    }
    return {};
}

std::string path_at(int dirfd, const char* name) {
    if (!name || !*name) return {};
    if (*name == '/') {
        if (!managed(name)) return {};
        return name;
    }
    if (dirfd == AT_FDCWD) return {};
    struct stat st{};
    if (fstat(dirfd, &st) || !S_ISDIR(st.st_mode)) return {};
    auto base = tracked(dirfd, st);
    if (base.empty()) return {};
    auto path = normalize(base + "/" + name);
    // A relative reference must never fall through to the backing directory.
    return managed(path) ? path : paths::installed() ? "" : "/proc/<outside>";
}

int snapshot(const std::string& path, const Node& node, int flags) {
    char name[] = "/tmp/artlet-proc.XXXXXX";
    int out = mkstemp(name);
    if (out < 0) return -1;
    int fd = open(name, O_RDONLY | O_NOFOLLOW | (flags & O_CLOEXEC));
    int error = fd < 0 ? errno : 0;
    if (unlink(name) && !error) error = errno;
    struct stat a{}, b{};
    if (!error &&
        (fstat(out, &a) || fstat(fd, &b) || a.st_dev != b.st_dev || a.st_ino != b.st_ino)) {
        error = EIO;
    }
    for (size_t pos = 0; !error && pos < node.data.size();) {
        ssize_t n = write(out, node.data.data() + pos, node.data.size() - pos);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0)
            error = n ? errno : EIO;
        else
            pos += n;
    }
    close(out);
    if (error) {
        if (fd >= 0) close(fd);
        return fail(error);
    }
    std::lock_guard lock(fd_mu);
    handles[fd] = {b.st_dev, b.st_ino, path, node.mode};
    return fd;
}

// Directory snapshots contain names only. The private directory is never
// returned by readlink; relative openat/stat calls resolve against its virtual name.
int open_directory(const std::string& path, const Node& node, int flags) {
    std::lock_guard lock(fd_mu);
    if (backing.empty()) {
        char name[] = "/tmp/artlet-tree.XXXXXX";
        if (!mkdtemp(name)) return -1;
        backing = name;
    }
    auto folder = backing / std::to_string(std::hash<std::string>{}(path));
    if (mkdir(folder.c_str(), 0700) && errno != EEXIST) return -1;
    int fd = open(folder.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | (flags & O_CLOEXEC));
    if (fd < 0) return -1;
    struct stat st{};
    if (fstat(fd, &st)) {
        int error = errno;
        close(fd);
        return fail(error);
    }
    std::error_code ec;
    for (const auto& old : fs::directory_iterator(folder, ec)) {
        auto key = old.path().filename().string();
        if (std::none_of(node.children.begin(), node.children.end(),
                         [&](const Entry& c) { return c.name == key; }))
            fs::remove(old.path(), ec);
    }
    for (const auto& item : node.children) {
        const char* name = item.name.c_str();
        int rc;
        if (S_ISDIR(item.mode))
            rc = mkdirat(fd, name, 0500);
        else if (S_ISLNK(item.mode))
            rc = symlinkat("virtual", fd, name);
        else {
            rc = openat(fd, name, O_EXCL | O_CREAT | O_WRONLY | O_CLOEXEC, 0400);
            if (rc >= 0) close(rc);
        }
        if (rc < 0 && errno != EEXIST) {
            int error = errno;
            close(fd);
            return fail(error);
        }
    }
    directories[{st.st_dev, st.st_ino}] = path;
    return fd;
}

void metadata(struct stat* out, const std::string& path, mode_t mode, size_t size) {
    *out = {};
    out->st_dev = rooted(path, "/sys") ? 3 : rooted(path, "/proc") ? 2 : 1;
    out->st_ino = std::hash<std::string>{}(path) | 1;
    out->st_mode = mode;
    out->st_nlink = S_ISDIR(mode) ? 2 : 1;
    out->st_blksize = getpagesize();
    out->st_size = size;
    if (S_ISCHR(mode) && session::managed(path)) {
        out->st_rdev = session::device_number(path);
        if (path.starts_with("/dev/pts/")) {
            out->st_uid = process_uid();
            out->st_gid = 5;  // tty
        }
    }
    if (out->st_dev == 2 && path.starts_with("/proc/") &&
        (path.starts_with("/proc/self") || path.starts_with("/proc/thread-self") ||
         path.starts_with("/proc/" + std::to_string(getpid())))) {
        std::lock_guard lock(config_mu);
        out->st_uid = out->st_gid = device.uid;
    }
}
}  // namespace

std::string detail::directory_name(int fd) {
    struct stat st{};
    return fstat(fd, &st) || !S_ISDIR(st.st_mode) ? "" : tracked(fd, st);
}

std::string detail::descriptor_name(int fd) {
    if (auto name = session::terminal_name(fd); !name.empty()) return name;
    struct stat st{};
    if (fstat(fd, &st)) return {};
    auto name = tracked(fd, st);
    if (!name.empty()) return name;
    char filename[PATH_MAX]{};
#if defined(__APPLE__)
    if (fcntl(fd, F_GETPATH, filename)) return {};
#else
    auto proc = "/proc/self/fd/" + std::to_string(fd);
    if (::readlink(proc.c_str(), filename, sizeof(filename) - 1) < 0) return {};
#endif
    return guest::procfs::guest_path(filename);
}

void configure(Device view, bool trace) {
    std::lock_guard lock(config_mu);
    device = std::move(view);
    counters.clear();
    tracing.store(trace);
}

std::string guest_name(const std::string& path) {
    if (path.empty()) return {};
    auto clean = fs::path(path).lexically_normal().string();
    if (!policy::label(clean).empty()) return clean;
    return guest::procfs::guest_path(paths::resolve(AT_FDCWD, clean.c_str()));
}

uint32_t process_uid() {
    std::lock_guard lock(config_mu);
    return device.uid;
}

std::string process_name() {
    std::lock_guard lock(config_mu);
    return device.process;
}

void set_process_name(std::string name) {
    std::lock_guard lock(config_mu);
    if (!name.empty()) device.process = std::move(name);
}

void shutdown() {
    session::reset();
    resource_limits::reset();
    std::lock_guard lock(fd_mu);
    if (!backing.empty()) {
        std::error_code ec;
        fs::remove_all(backing, ec);
        backing.clear();
    }
    directories.clear();
    handles.clear();
}

bool managed(std::string_view path) {
    if (!path.starts_with('/')) return false;
    auto synthetic = [](std::string_view name) {
        return rooted(name, "/proc") || rooted(name, "/sys") || rooted(name, "/system/bin") ||
               rooted(name, "/system_ext") || rooted(name, "/vendor") || rooted(name, "/product") ||
               rooted(name, "/odm") || name == "/system/build.prop" || session::managed(name) ||
               paths::directory(name);
    };
    return synthetic(path) || ((path.find("/.") != path.npos || path.find("//") != path.npos) &&
                               synthetic(normalize(path)));
}

// Only fixed vocabulary may enter a report. Never copy a path component,
// PID, descriptor number, app-private filename, query string or file contents.
std::string missing_key(Source source, std::string_view operation, std::string_view raw) {
    constexpr std::string_view known[] = {"proc",
                                          "sys",
                                          "bin",
                                          "self",
                                          "thread-self",
                                          "task",
                                          "fd",
                                          "fdinfo",
                                          "attr",
                                          "current",
                                          "status",
                                          "stat",
                                          "statm",
                                          "cmdline",
                                          "maps",
                                          "smaps",
                                          "smaps_rollup",
                                          "comm",
                                          "exe",
                                          "cwd",
                                          "root",
                                          "limits",
                                          "auxv",
                                          "mounts",
                                          "mountinfo",
                                          "mountstats",
                                          "net",
                                          "tcp",
                                          "tcp6",
                                          "udp",
                                          "udp6",
                                          "unix",
                                          "route",
                                          "arp",
                                          "dev",
                                          "if_inet6",
                                          "cgroup",
                                          "cpuinfo",
                                          "meminfo",
                                          "uptime",
                                          "version",
                                          "loadavg",
                                          "diskstats",
                                          "kernel",
                                          "random",
                                          "boot_id",
                                          "ostype",
                                          "osrelease",
                                          "hostname",
                                          "vm",
                                          "environ",
                                          "io",
                                          "oom_score",
                                          "oom_score_adj",
                                          "devices",
                                          "system",
                                          "cpu",
                                          "online",
                                          "possible",
                                          "present",
                                          "cpufreq",
                                          "cpuinfo_max_freq",
                                          "cpuinfo_min_freq",
                                          "cpuinfo_cur_freq",
                                          "scaling_max_freq",
                                          "scaling_min_freq",
                                          "scaling_cur_freq",
                                          "prev",
                                          "debug",
                                          "tracing",
                                          "usb",
                                          "class",
                                          "fs",
                                          "selinux",
                                          "enforce",
                                          "policy",
                                          "policyvers",
                                          "power_supply",
                                          "battery",
                                          "capacity",
                                          "thermal",
                                          "block",
                                          "bus",
                                          "vendor",
                                          "product",
                                          "odm",
                                          "build.prop",
                                          "apex",
                                          "abi",
                                          "sched",
                                          "wchan",
                                          "mem",
                                          "ns"};
    std::string out = "VFS.";
    switch (source) {
        case Source::Java: out += "java"; break;
        case Source::JavaFile: out += "java.io"; break;
        case Source::AdbShell:
        case Source::Shell: out += "shell"; break;
        case Source::Native: out += "native"; break;
        case Source::Syscall: out += "syscall"; break;
    }
    out += '#';
    out += operation;
    out += '(';
    unsigned depth = 0;
    while (!raw.empty()) {
        if (raw.front() == '/') {
            raw.remove_prefix(1);
            continue;
        }
        size_t p = raw.find('/');
        auto part = raw.substr(0, p);
        out += '/';
        if (++depth > 7) {
            out += "...";
            break;
        }
        if (std::find(std::begin(known), std::end(known), part) != std::end(known))
            out += part;
        else if (part.starts_with("cpu") && part.size() > 3 &&
                 part.find_first_not_of("0123456789", 3) == part.npos)
            out += "cpu{id}";
        else if (part.find_first_not_of("0123456789") == part.npos)
            out += "{id}";
        else {
            out += "{other}";
            break;
        }
        if (p == raw.npos) break;
        raw.remove_prefix(p + 1);
    }
    return out + ")";
}

std::map<std::string, uint64_t> misses() {
    std::lock_guard lock(config_mu);
    return counters;
}

int lookup(
    std::string_view raw, Node& node, bool contents, Source source, std::string_view operation) {
    Device view;
    {
        std::lock_guard lock(config_mu);
        view = device;
    }
    auto path = normalize(raw);
    if (session::managed(path)) {
        if (raw.ends_with('/') && path != "/dev/pts") return ENOTDIR;
        return session::node(path, node);
    }
    bool mounted = paths::directory(path, &node);
    if (mounted && path == "/dev") {
        node.children.push_back({"ptmx", S_IFCHR | 0666});
        node.children.push_back({"tty", S_IFCHR | 0666});
        node.children.push_back({"pts", S_IFDIR | 0755});
    }
    if (mounted && path != "/vendor/bin") return 0;
    auto label = policy::label(path);
    // The external shell can inspect generated system information. App-spawned
    // sh and toybox retain the calling app's domain, including for directory reads.
    bool shell = source == Source::AdbShell &&
                 (path == "/system/bin" || path == "/vendor/bin" || rooted(path, "/sys") ||
                  path == "/proc/uptime" || path == "/proc/version" || rooted(path, "/proc/sys/kernel"));
    if (!shell && !policy::allows(policy::domain, label, "file", "getattr")) return EACCES;
    int error = mounted ? 0 : detail::proc_node(path, view, node, contents, source);
    if (!error && contents && !shell &&
        !policy::allows(policy::domain, label, S_ISDIR(node.mode) ? "dir" : "file", "read"))
        return EACCES;
    if (!error && raw.ends_with('/') && !S_ISDIR(node.mode)) error = ENOTDIR;
    // ForwardingOs records Java exceptions at the call site, including a trace.
    if (error == ENOENT && source != Source::Java && tracing.load(std::memory_order_relaxed)) {
        auto key = missing_key(source, operation, path);
        std::lock_guard lock(config_mu);
        if (counters.size() >= 256 && !counters.contains(key)) key = "-";
        ++counters[key];
    }
    return error;
}

static int open_unchecked(int dirfd, const char* name, int flags, mode_t mode, Source source) {
    auto path = path_at(dirfd, name);
    if (path.empty()) return paths::open_host(dirfd, name, flags, mode);
    Node node;
    int error = lookup(path, node, true, source, "open");
    path = normalize(path);
    if (error) return fail(error);
    if (S_ISCHR(node.mode) && session::managed(path)) return session::open_device(path, flags);
    if ((flags & O_ACCMODE) != O_RDONLY || (flags & O_TRUNC)) return fail(EACCES);
    if ((flags & O_CREAT) && (flags & O_EXCL)) return fail(EEXIST);
    if ((flags & O_NOFOLLOW) && !node.link.empty()) return fail(ELOOP);
    if (S_ISDIR(node.mode)) return open_directory(path, node, flags);
    if (flags & O_DIRECTORY) return fail(ENOTDIR);
    // Descriptor links expose logical names, never a way to reopen a host FD.
    if (!node.link.empty() && path != "/proc/mounts") return fail(EACCES);
    return snapshot(path, node, flags);
}

int open_at(int dirfd, const char* name, int flags, mode_t mode, Source source) {
    if (source == Source::Shell || source == Source::AdbShell)
        return open_unchecked(dirfd, name, flags, mode, source);
    if (!resource_limits::can_open()) return -1;
    return resource_limits::accept_fd(open_unchecked(dirfd, name, flags, mode, source));
}

FILE* open_file(const char* path, const char* mode) {
    if (!mode || !*mode || !std::strchr("rwa", *mode)) {
        errno = EINVAL;
        return nullptr;
    }
    int flags = *mode == 'r' ? O_RDONLY : O_WRONLY | O_CREAT | (*mode == 'w' ? O_TRUNC : O_APPEND);
    if (std::strchr(mode, '+')) flags = (flags & ~O_ACCMODE) | O_RDWR;
    if (std::strchr(mode, 'x')) flags |= O_EXCL;
    if (std::strchr(mode, 'e')) flags |= O_CLOEXEC;
    int fd = open_at(AT_FDCWD, path, flags, 0666);
    if (fd < 0) return nullptr;
    FILE* fp = fdopen(fd, mode);
    if (!fp) close(fd);
    return fp;
}

DIR* open_dir(const char* path) {
    int fd = open_at(AT_FDCWD, path, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
    if (fd < 0) return nullptr;
    auto* dir = fdopendir(fd);
    if (!dir) close(fd);
    return dir;
}

int stat_at(int dirfd, const char* name, struct stat* st, int flags, Source source) {
    auto path = path_at(dirfd, name);
    if (path.empty()) {
        // Bundled SQLite calls lstat on each component before opening a
        // database. Expose traversal metadata only, never a listable mount
        // or the host parent's actual attributes.
        if (name && paths::data_ancestor(name)) {
            if (!st) return fail(EFAULT);
            metadata(st, name, S_IFDIR | 0111, 0);
            return 0;
        }
        return paths::stat_host(dirfd, name, st, flags);
    }
    if (!st) return fail(EFAULT);
    Node node;
    auto canonical = normalize(path);
    int error = lookup(path, node, has_file_size(canonical), source,
                       flags & AT_SYMLINK_NOFOLLOW ? "lstat" : "stat");
    if (error) return fail(error);
    bool symlink = !node.link.empty() && (flags & AT_SYMLINK_NOFOLLOW);
    metadata(st, canonical, symlink ? S_IFLNK | 0777 : node.mode,
             symlink ? node.link.size() : has_file_size(canonical) ? node.data.size() : 0);
    return 0;
}

bool virtual_stat(int fd, struct stat* st) {
    if (S_ISCHR(st->st_mode)) {
        auto name = session::terminal_name(fd);
        if (!name.empty()) {
            metadata(st, name, S_IFCHR | (name == "/dev/ptmx" ? 0666 : 0620), 0);
            return true;
        }
    }
    mode_t mode{};
    auto path = tracked(fd, *st, &mode);
    if (path.empty()) return false;
    metadata(st, path, mode, has_file_size(path) ? st->st_size : 0);
    return true;
}

int stat_fd(int fd, struct stat* st) {
    fd = session::descriptor(fd);
    if (fstat(fd, st)) return -1;
    virtual_stat(fd, st);
    return 0;
}

int access_at(int dirfd, const char* name, int mode, int flags, Source source) {
    auto path = path_at(dirfd, name);
    if (path.empty()) {
        auto host =
            paths::resolve(dirfd, name, mode & W_OK ? paths::Intent::Write : paths::Intent::Read,
                           false, flags);
        return host.empty() ? -1 : ::faccessat(dirfd, host.c_str(), mode, flags);
    }
    if (mode & ~(R_OK | W_OK | X_OK)) return fail(EINVAL);
    Node node;
    int error = lookup(path, node, false, source, "access");
    if (error) return fail(error);
    path = normalize(path);
    if (session::managed(path)) {
        if (S_ISDIR(node.mode)) return mode & W_OK ? fail(EACCES) : 0;
        return mode & X_OK ? fail(EACCES) : 0;
    }
    if (paths::directory(path) && path != "/vendor/bin") return mode & W_OK ? fail(EACCES) : 0;
    if ((mode & X_OK) && (node.mode & 0111)) mode &= ~X_OK;
    auto cls = S_ISDIR(node.mode) ? "dir" : "file";
    auto permitted = [&](std::string_view permission) {
        return policy::allows(policy::domain, policy::label(path), cls, permission);
    };
    if (((mode & W_OK) && !permitted("write")) || ((mode & R_OK) && !permitted("read")) ||
        ((mode & X_OK) && !permitted("search")))
        return fail(EACCES);
    return 0;
}

ssize_t readlink_at(int dirfd, const char* name, char* buf, size_t size, Source source) {
    auto path = path_at(dirfd, name);
    if (path.empty()) {
        return paths::readlink_host(dirfd, name, buf, size);
    }
    if (!buf) return fail(EFAULT);
    Node node;
    int error = lookup(path, node, false, source, "readlink");
    if (error) return fail(error);
    if (node.link.empty() || !size) return fail(EINVAL);
    auto n = std::min(node.link.size(), size);
    std::memcpy(buf, node.link.data(), n);
    return static_cast<ssize_t>(n);
}

}  // namespace artlet::vfs
