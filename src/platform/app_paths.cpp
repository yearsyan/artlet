#include "platform/app_paths.hpp"
#include "platform/obb.hpp"
#include "platform/private_files.hpp"
#include "platform/resource_limits.hpp"
#include "platform/documents.hpp"
#include <strings.h>

#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits.h>
#include <mutex>
#include <unistd.h>

#ifdef __linux__
#include <sys/inotify.h>
#endif
namespace artlet::vfs::paths {
namespace {
namespace fs = std::filesystem;
struct Mount {
    std::string name, root;
    bool writable, tree;
    bool input_alias = false;
};
struct View {
    std::string container, container_alias;
    std::string data, data_alias;
    std::string host_secure, app_id;
    std::string pkg, apk, apk_alias, apk_raw;
    std::string guest_apk, guest_data;
    std::string image, plugins;
    std::vector<Mount> mounts;
    std::map<std::string, std::vector<Entry>, std::less<>> dirs;
};
View view;
std::atomic<bool> active{false};
std::mutex install_lock;
thread_local bool discovering_plugins = false;
std::string clean(const fs::path& raw) {
    std::string path = raw.lexically_normal().string();
    while (path.size() > 1 && path.back() == '/')
        path.pop_back();
    return path;
}
std::string physical(const std::string& raw) {
    if (raw.empty()) return {};
    std::error_code ec;
    auto path = fs::canonical(raw, ec);
    return ec || path == "/" ? "" : path.string();
}
bool under(std::string_view path, std::string_view root) {
    return path.starts_with(root) && (path.size() == root.size() || path[root.size()] == '/');
}
std::string denied(int code = EACCES) {
    errno = code;
    return {};
}
int prohibit() {
    errno = EACCES;
    return -1;
}
std::string descriptor_path(int base) {
    char path[PATH_MAX]{};
#ifdef __APPLE__
    if (fcntl(base, F_GETPATH, path)) return {};
#else
    auto link = "/proc/self/fd/" + std::to_string(base);
    auto n = ::readlink(link.c_str(), path, sizeof(path) - 1);
    if (n < 0 || n == sizeof(path) - 1) return denied();
#endif
    return path;
}

std::string base_path(int base) {
    if (base == AT_FDCWD) return view.data;
    if (auto dir = detail::directory_name(base); !dir.empty()) return dir;
    struct stat st{};
    if (fstat(base, &st)) return {};
    if (!S_ISDIR(st.st_mode)) return denied(ENOTDIR);
    return descriptor_path(base);
}

// Do not follow host links below a mount, including dangling links on create.
// Checking weakly_canonical alone misses that case. Validate the link count of
// regular files as well, since a preexisting hard link can alias outside data.
bool inspect(const std::string& path, size_t start) {
    for (;;) {
        size_t end = path.find('/', start);
        struct stat st{};
        if (lstat(path.substr(0, end).c_str(), &st)) return errno == ENOENT;
        if (S_ISLNK(st.st_mode) || (S_ISREG(st.st_mode) && st.st_nlink > 1)) {
            errno = EACCES;
            return false;
        }
        if (end == path.npos) return true;
        if (!S_ISDIR(st.st_mode)) {
            errno = ENOTDIR;
            return false;
        }
        start = end + 1;
    }
}

// Store guest links as inert symlinks. The kernel cannot walk through the
// non-directory /dev/null, even if a directory is renamed during lookup.
// Only the VFS expands these, never an arbitrary host symlink.
constexpr std::string_view link_prefix = "/dev/null/.artlet-link-v1/";

std::string link_text(const std::string& path) {
    char buf[PATH_MAX];
    ssize_t n = ::readlink(path.c_str(), buf, sizeof(buf));
    if (n < 0) return {};
    std::string_view text(buf, n);
    if (text.size() == sizeof(buf) || !text.starts_with(link_prefix) ||
        text.size() == link_prefix.size())
        return denied();
    return std::string(text.substr(link_prefix.size()));
}

const Mount* app_mount(std::string_view path) {
    for (const auto& m : view.mounts)
        if (m.writable && m.tree && m.root == view.data && under(path, m.name)) return &m;
    return nullptr;
}

// A different mount (e.g. shared storage) may have a backing directory
// physically below the app root. That does not make it private storage.
bool private_storage(std::string_view file) {
    if (!under(file, view.data)) return false;
    for (const auto& m : view.mounts) {
        if (m.root.size() > view.data.size() && under(file, m.root)) return false;
    }
    return true;
}

std::string link_destination(const std::string& file, const std::string& target) {
    if (target.empty()) return denied(ENOENT);
    if (target.front() != '/') return file.substr(0, file.rfind('/') + 1) + target;
    const auto* mount = app_mount(target);
    if (!mount) return denied();
    return view.data + target.substr(mount->name.size());
}

// Expand links before processing "..". Restart at the trusted app root for
// each expansion, including dangling links and links moved since creation.
std::string walk_app(std::string path, bool follow_last) {
    if (!inspect(view.data, view.data.size())) return {};
    std::string file = view.data;
    size_t pos = view.data.size();
    unsigned links = 0;
    while (pos < path.size()) {
        if (path.size() >= PATH_MAX) return denied(ENAMETOOLONG);
        const size_t start = pos + 1;
        pos = path.find('/', start);
        auto part = std::string_view(path).substr(start, pos - start);
        if (part.empty() || part == ".") continue;
        if (part == "..") {
            if (file == view.data) return denied();
            file.resize(file.rfind('/'));
            continue;
        }
        file += '/';
        file += part;
        struct stat st{};
        if (::lstat(file.c_str(), &st)) {
            if (errno != ENOENT) return {};
            continue; // May be a creation or canonicalization of a missing path.
        }
        if (S_ISLNK(st.st_mode)) {
            if (!private_storage(file)) return denied();
            auto target = link_text(file);
            if (target.empty()) return {};
            if (!follow_last && pos == path.npos) return file;
            if (++links > 40) return denied(ELOOP);
            auto next = link_destination(file, target);
            if (next.empty()) return {};
            if (pos != path.npos) next.append(path, pos);
            path = std::move(next);
            file = view.data;
            pos = file.size();
        } else if (S_ISREG(st.st_mode) && st.st_nlink > 1) {
            return denied();
        } else if (pos != path.npos && !S_ISDIR(st.st_mode)) {
            return denied(ENOTDIR);
        }
    }
    if (links && !private_storage(file)) return denied();
    return file;
}
}  // namespace

bool installed() {
    return active.load();
}

std::string container_root() {
    return installed() ? view.container : std::string{};
}

std::string host_secure_dir() {
    return installed() ? view.host_secure : std::string{};
}

int open_pipeline_cache_dir(bool create) {
    if (!installed()) return -1;
    int fd = ::open(view.container.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    for (auto name : {"host", "pipelines", view.app_id.c_str()}) {
        if (fd < 0) return -1;
        const int child = platform::open_private_subdir(fd, name, create, std::strcmp(name, "host") != 0);
        ::close(fd);
        fd = child;
    }
    return fd;
}

bool install(std::string pkg, std::string apk, std::string data, std::string pack,
             std::string catalog, std::string plugins, unsigned uid) {
    std::lock_guard lock(install_lock);
    if (installed() || pkg.empty() || pkg == "." || pkg == ".." || pkg.find('/') != pkg.npos)
        return false;
    View next;
    next.container = physical(data);
    auto image = next.image = physical(pack);
    auto app = physical(apk);
    if (next.container.empty() || image.empty() || app.empty()) return false;

    // Ensure container subdirectories exist with owner-only permissions before sealing mounts.
    auto ensure_host_dir = [&](const std::string& rel) -> bool {
        std::string full = next.container + "/" + rel;
        struct stat st{};
        if (::lstat(full.c_str(), &st) == 0) {
            return S_ISDIR(st.st_mode) && !S_ISLNK(st.st_mode);
        }
        return ::mkdir(full.c_str(), 0700) == 0 || errno == EEXIST;
    };
    for (const char* rel : {"app", "device_protected", "ext_files", "ext_cache", "obb", "tmp",
                            "storage", "storage/emulated", "storage/emulated/0",
                            "host", "host/secure", "host/aot", "host/code", "host/code/dex",
                            "host/code/lib", "host/system", "host/webview", "host/imports",
                            "host/exits"}) {
        if (!ensure_host_dir(rel)) return false;
    }

    next.data = physical(next.container + "/app");
    if (next.data.empty()) return false;
    next.container_alias = clean(fs::absolute(data));
    next.data_alias = next.container_alias + "/app";
    next.app_id = std::to_string(uid) + "-" + pkg;
    next.host_secure = next.container + "/host/secure/" + next.app_id;
    next.pkg = pkg;
    next.apk = app;
    next.apk_alias = clean(fs::absolute(apk));
    next.apk_raw = apk;
    next.guest_apk = "/data/app/" + pkg + "/base.apk";
    next.guest_data = "/data/user/0/" + pkg;

    // Freeze the launcher's choice before guest code can modify system properties.
    // A plugin must never come from app-writable storage.
    auto root = physical(plugins);
    if (!root.empty() && !under(root, next.container) && !under(next.container, root))
        next.plugins = std::move(root);
    auto mount = [&](std::string name, std::string root, bool writable = false, bool tree = true) {
        next.mounts.push_back({std::move(name), std::move(root), writable, tree});
    };
    auto input = [&](std::string raw, std::string canonical, bool writable, bool tree) {
        auto name = clean(fs::absolute(raw));
        mount(canonical, canonical, writable, tree);
        if (name != canonical) next.mounts.push_back({name, canonical, writable, tree, true});
    };
    auto dir = [&](const std::string& name, std::initializer_list<std::string> entries) {
        auto& children = next.dirs[name];
        for (auto& item : entries)
            children.push_back({item, S_IFDIR | 0555});
    };
    dir("/", {"apex", "data", "dev", "etc", "mnt", "odm", "proc", "product", "sdcard", "storage",
              "sys", "system", "system_ext", "vendor"});
    dir("/data", {"app", "data", "local", "user", "user_de"});
    dir("/data/app", {pkg});
    std::string app_dir = "/data/app/" + pkg;
    dir(app_dir, {"lib"});
    next.dirs[app_dir].push_back({"base.apk", S_IFREG | 0444});
    dir("/data/data", {pkg});
    for (std::string root : {"/data/user", "/data/user_de"}) {
        dir(root, {"0"});
        dir(root + "/0", {pkg});
    }
    dir("/data/local", {"tmp"});
    dir("/storage", {"emulated", "self"});
    dir("/storage/emulated", {"0"});
    dir("/storage/self", {"primary"});
    dir("/mnt", {"sdcard", "obb"});
    dir("/mnt/obb", {});
    obb::configure(pkg);
    for (std::string root : {"/odm", "/product", "/system_ext"}) {
        dir(root, {"etc", "lib64"});
        dir(root + "/etc", {});
        dir(root + "/lib64", {});
    }
    dir("/vendor", {"bin", "etc", "lib64"});
    for (auto name : {"/vendor/bin", "/vendor/etc", "/vendor/lib64", "/dev"})
        dir(name, {});
    dir("/system", {"bin", "etc", "fonts", "framework", "lib64"});
    next.dirs["/system"].push_back({"build.prop", S_IFREG | 0444});
    dir("/apex", {"com.android.i18n", "com.android.tzdata"});
    for (std::string dev : {"null", "zero", "random", "urandom"})
        next.dirs["/dev"].push_back({dev, S_IFCHR | 0666});

    // Explicit launcher configuration is an input file, never a writable directory.
    if (const char* config = std::getenv("ARTLET_DEVICE_CONFIG"); config && *config) {
        auto path = physical(config);
        std::error_code ec;
        if (!path.empty() && fs::is_regular_file(path, ec)) input(config, path, false, false);
    }
    {
        std::error_code ec;
        std::string local_cfg = next.container + "/device-env.json";
        if (fs::is_regular_file(local_cfg, ec)) {
            input(next.container_alias + "/device-env.json", local_cfg, false, false);
        }
    }
    input(apk, app, false, false);
    // Chromium reopens its APK after discovery. Publish only verified files under
    // Android names. The plugin root itself is never an application mount.
    if (!next.plugins.empty()) {
        const auto provider = next.plugins + "/webview-system";
        const auto archive = provider + "/webview.apk";
        const auto regular = [](const std::string& file) {
            struct stat st{};
            return physical(file) == file && !::lstat(file.c_str(), &st) &&
                   S_ISREG(st.st_mode) && st.st_nlink == 1;
        };
        if (regular(archive)) {
            const std::string base = "/system/app/WebView";
            next.dirs["/system"].push_back({"app", S_IFDIR | 0555});
            dir("/system/app", {"WebView"});
            dir(base, {"lib"});
            next.dirs[base].push_back({"WebView.apk", S_IFREG | 0444});
            dir(base + "/lib", {});
            mount(base + "/WebView.apk", archive, false, false);
            for (auto abi : {"x86_64", "arm64-v8a"}) {
                const std::string lib = "libwebviewchromium_plat_support.so";
                auto glue = provider + "/lib/" + abi + "/" + lib;
                if (!regular(glue)) continue;
                auto guest = base + "/lib/" + abi;
                next.dirs[base + "/lib"].push_back({abi, S_IFDIR | 0555});
                next.dirs[guest].push_back({lib, S_IFREG | 0444});
                mount(guest + "/" + lib, glue, false, false);
            }
        }
    }
    mount(app_dir + "/base.apk", app, false, false);
    mount(app_dir + "/lib/arm64", next.container + "/host/code/lib/arm64-v8a", false);
    mount(app_dir + "/lib", next.container + "/host/code/lib", false);
    input(next.container_alias + "/host/code/lib", next.container + "/host/code/lib", false, true);
    input(next.container_alias + "/host/code/dex", next.container + "/host/code/dex", false, true);
    input(next.container_alias + "/host/imports", next.container + "/host/imports", false, true);
    mount("/system/framework/framework-res.apk", image + "/framework/framework-res.apk", false,
          false);
    mount("/system/framework", image + "/bootclasspath");
    // Runtime Packs keep the Android font configuration beside the fonts.
    // Match Skia's /system/etc paths before the general /system/etc mount.
    const auto fonts = image + "/fonts/";
    std::error_code font_error;
    if (fs::is_regular_file(fonts + "fonts.xml", font_error))
        mount("/system/etc/fonts.xml", fonts + "fonts.xml", false, false);
    else if (fs::is_regular_file(fonts + "font_fallback.xml", font_error))
        mount("/system/etc/fonts.xml", fonts + "font_fallback.xml", false, false);
    if (fs::is_regular_file(fonts + "font_fallback.xml", font_error))
        mount("/system/etc/font_fallback.xml", fonts + "font_fallback.xml", false, false);
    for (std::string name : {"etc", "fonts", "lib64"})
        mount("/system/" + name, image + "/" + name);
    mount("/etc", image + "/etc");
    for (std::string name : {"com.android.i18n", "com.android.tzdata"})
        mount("/apex/" + name, image + "/" + name);
    input(pack, image, false, true);

    // Freeze the explicit package catalog to ordinary APKs only. Never grant
    // generic read access to the installer's Downloads directory.
    auto folder = physical(catalog);
    if (!folder.empty() && folder != next.container && folder != next.data && folder != image) {
        std::error_code ec;
        auto raw = clean(fs::absolute(catalog));
        dir(folder, {});
        for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
            auto filename = it->path().filename().string();
            if (filename.size() < 4 || strcasecmp(filename.c_str() + filename.size() - 4, ".apk") ||
                !fs::is_regular_file(it->symlink_status(ec)))
                continue;
            auto file = it->path().string();
            next.dirs[folder].push_back({filename, S_IFREG | 0444});
            mount(file, file, false, false);
            if (raw != folder)
                next.mounts.push_back({raw + "/" + filename, file, false, false, true});
        }
        if (raw != folder) next.dirs[raw] = next.dirs[folder];
    }

    // Whitelist-only mounts inside <container>: NEVER mount <container> itself,
    // <container>/host, <container>/host/secure, <container>/host/aot,
    // <container>/artlet.sock, or <container>/artlet-compat.json.
    mount("/data/data/" + pkg, next.data, true);
    mount("/data/user/0/" + pkg, next.data, true);
    input(next.container_alias + "/app", next.data, true, true);

    mount("/data/user_de/0/" + pkg, next.container + "/device_protected", true);
    input(next.container_alias + "/device_protected", next.container + "/device_protected", true, true);

    mount("/data/local/tmp", next.container + "/tmp", true);
    input(next.container_alias + "/tmp", next.container + "/tmp", true, true);

    std::string media = next.container + "/storage/emulated/0";
    for (std::string name :
         {"/sdcard", "/storage/self/primary", "/storage/emulated/0", "/mnt/sdcard"}) {
        mount(name + "/Android/data/" + pkg + "/files", next.container + "/ext_files", true);
        mount(name + "/Android/data/" + pkg + "/cache", next.container + "/ext_cache", true);
        mount(name + "/Android/obb/" + pkg, next.container + "/obb", true);
        mount(name, media, true);
    }
    input(next.container_alias + "/ext_files", next.container + "/ext_files", true, true);
    input(next.container_alias + "/ext_cache", next.container + "/ext_cache", true, true);
    input(next.container_alias + "/obb", next.container + "/obb", true, true);
    input(next.container_alias + "/storage/emulated/0", media, true, true);

    // Scoped mounts for non-secret in-process host services (SQLite/SharedPrefs/WebView profile).
    input(next.container_alias + "/host/system", next.container + "/host/system", true, true);
    input(next.container_alias + "/host/webview", next.container + "/host/webview", true, true);
    input(next.container_alias + "/host/exits", next.container + "/host/exits", true, true);

    documents::install(next.container);
    view = std::move(next);
    active.store(true);

    // Create standard app internal subdirectories safely through VFS (no symlink follow).
    for (std::string name : {"files", "cache", "code_cache", "databases", "shared_prefs", "no_backup"})
        paths::mkdir(name.c_str(), 0700);
    for (std::string name :
         {"", "/Android", "/Android/data", "/Android/media", "/Android/obb", "/Download", "/DCIM",
          "/Documents", "/Pictures", "/Movies", "/Music", "/Podcasts", "/Notifications",
          "/Ringtones", "/Alarms"})
        paths::mkdir((media + name).c_str(), 0700);
    paths::mkdir((media + "/Android/data/" + pkg).c_str(), 0700);
    paths::mkdir((media + "/Android/media/" + pkg).c_str(), 0700);
    return true;
}

bool discover_webview_plugins(const std::function<void(const std::string&)>& discover) {
    if (!installed() || view.plugins.empty() || discovering_plugins) return false;
    struct Scope {
        Scope() { discovering_plugins = true; }
        ~Scope() { discovering_plugins = false; }
    } scope;
    discover(view.plugins);
    return true;
}

std::string_view webview_guest_path(std::string_view path) {
    if (!installed() || view.plugins.empty() || !under(path, view.plugins)) return {};
    for (const auto& m : view.mounts) {
        if (!m.tree && m.name.starts_with("/system/app/WebView/") && m.root == path)
            return m.name;
    }
    return {};
}

std::string_view guest_asset_path(std::string_view path) {
    if (!installed() || path.empty()) return {};
    if (auto webview = webview_guest_path(path); !webview.empty()) return webview;
    if (!view.apk.empty() && (path == view.apk || path == view.apk_alias || path == view.apk_raw))
        return view.guest_apk;
    return {};
}

bool data_ancestor(std::string_view path) {
    if (!installed() || path.size() < 2 || path.front() != '/') return false;
    auto prefix = [path](std::string_view root) {
        return root.size() > path.size() && root.starts_with(path) && root[path.size()] == '/';
    };
    return prefix(view.data) || prefix(view.data_alias) ||
           prefix(view.container + "/host/system") ||
           prefix(view.container_alias + "/host/system");
}

bool directory(std::string_view path, Node* node) {
    if (!installed()) return false;
    auto found = view.dirs.find(path);
    if (found == view.dirs.end()) return false;
    if (node) {
        node->mode = S_IFDIR | 0555;
        node->children = found->second;
    }
    return true;
}

std::string resolve(int base, const char* name, Intent intent, bool preserve_input, int at_flags) {
    if (!name) return denied(EFAULT);
    if (!*name) return denied(ENOENT);
    if (!installed()) return name;
    std::string path;
    if (*name == '/')
        path = name;
    else {
        auto parent = base_path(base);
        if (parent.empty()) return {};
        path = parent + "/" + name;
    }
    // Only the private mount can contain guest links. Leave its parent
    // components for walk_app to interpret relative to each expanded link.
    if (path.find("/..") == path.npos || !app_mount(path)) path = clean(path);
    if (intent != Intent::Mutate &&
        (path == "/dev/null" || path == "/dev/zero" ||
         path == "/dev/random" || path == "/dev/urandom"))
        return path;
    if (intent == Intent::Read &&
        (under(path, "/dev/null") || under(path, "/dev/zero") ||
         under(path, "/dev/random") || under(path, "/dev/urandom")))
        return denied(ENOTDIR);
    if (discovering_plugins && intent == Intent::Read && under(path, view.plugins)) {
        auto suffix = std::string_view(path).substr(view.plugins.size());
        // Trusted host plugin trees are read-only and outside the container.
        if (suffix.empty() || suffix.starts_with("/webview-"))
            return inspect(path, view.plugins.size()) ? path : std::string{};
    }
    if (under(path, "/mnt/obb")) {
        if (intent != Intent::Read) return denied(EROFS);
        auto selected = obb::resolve(path);
        if (selected.empty()) return denied(ENOENT);
        return selected;
    }
    if (under(path, "/mnt/documents")) {
        auto selected = documents::resolve(path);
        if (selected.empty() || !inspect(selected, 1)) return denied();
        return selected;
    }
    for (auto& m : view.mounts) {
        if (!under(path, m.name)) continue;
        // A file mount (e.g. base.apk) cannot have children. Report the
        // traversal error without probing the host or falling through to
        // a broader mount.
        if (!m.tree && path.size() != m.name.size()) return denied(ENOTDIR);
        if (intent != Intent::Read && !m.writable) return denied();
        auto host = m.root + path.substr(m.name.size());
        const bool app = m.root == view.data && m.writable && m.tree;
        if (app) {
            host = walk_app(std::move(host), !(at_flags & AT_SYMLINK_NOFOLLOW));
            if (host.empty()) return {};
        }
        if (under(host, view.container)) {
            auto rel = host.c_str() + view.container.size();
            if (!strcasecmp(rel, "/host/system/picker-queue.txt") ||
                (intent == Intent::Mutate &&
                 (!strcasecmp(rel, "/app") || !strcasecmp(rel, "/host/system") ||
                  !strcasecmp(rel, "/host/webview") || !strcasecmp(rel, "/host/exits"))))
                return denied();
        }
        // Start at the trusted root, including subdirectories of a redirected mount.
        size_t start = under(host, view.data)    ? view.data.size()
                       : under(host, view.image) ? view.image.size()
                                                 : m.root.size();
        if (!app && !inspect(host, start)) return {};
        // PackageParser compares the spelling of getAssetPath() to the input
        // APK, including launcher aliases such as /tmp on Darwin.
        if (preserve_input && m.input_alias && physical(path) == host) return path;
        return host;
    }
    if (intent == Intent::Read &&
        (under(path, "/system") || under(path, "/system_ext") ||
         under(path, "/apex") || under(path, "/dev"))) {
        // Virtual Android system trees are world-traversable; unmounted
        // entries below them do not exist, whereas writes and non-Android
        // host paths remain denied with EACCES.
        return denied(ENOENT);
    }
    return denied();
}

namespace {
bool is_host_alias_mount(const Mount& m) {
    return m.input_alias ||
           m.name == view.apk || m.name == view.apk_alias ||
           m.name == view.image || m.name == view.data || m.name == view.data_alias ||
           under(m.name, view.container) || under(m.name, view.container_alias);
}

int virtual_mount_rank(std::string_view name) {
    if (name.starts_with("/data/user/0/")) return 4;
    if (name.starts_with("/storage/emulated/0")) return 4;
    if (name.starts_with("/data/app/")) return 4;
    if (name.starts_with("/data/user_de/0/")) return 4;
    if (name.starts_with("/data/local/tmp")) return 4;
    if (name.starts_with("/system/")) return 3;
    if (name.starts_with("/apex/")) return 3;
    if (name.starts_with("/etc")) return 2;
    return 1;
}

std::string guest_path_for_host(std::string_view host, std::string_view requested = {}) {
    if (!installed() || host.empty()) return std::string(host);
    if (!requested.empty() && requested.front() == '/') {
        auto req = clean(requested);
        for (const auto& m : view.mounts) {
            if (is_host_alias_mount(m)) continue;
            if ((m.tree ? under(req, m.name) : req == m.name) &&
                (m.tree ? under(host, m.root) : host == m.root)) {
                return m.name + std::string(host.substr(m.root.size()));
            }
        }
    }
    const Mount* best = nullptr;
    for (const auto& m : view.mounts) {
        if (is_host_alias_mount(m)) continue;
        if (m.tree ? !under(host, m.root) : host != m.root) continue;
        if (!best || m.root.size() > best->root.size() ||
            (m.root.size() == best->root.size() &&
             virtual_mount_rank(m.name) > virtual_mount_rank(best->name))) {
            best = &m;
        }
    }
    if (best) return best->name + std::string(host.substr(best->root.size()));
    return std::string(host);
}
}  // namespace

std::string canonical_name(const char* name) {
    if (!name || !*name) return {};
    if (!installed()) return clean(name);
    std::string raw = *name == '/' ? std::string(name) : (view.guest_data + "/" + name);
    auto path = clean(raw);
    auto host = resolve(AT_FDCWD, raw.c_str());
    if (host.empty()) return path;
    return guest_path_for_host(host, path);
}

int stat_host(int base, const char* name, struct stat* st, int flags) {
    auto file = resolve(base, name, Intent::Read, false, flags);
    if (file.empty() || ::fstatat(base, file.c_str(), st, flags)) return -1;
    if (installed() && S_ISLNK(st->st_mode)) {
        auto text = link_text(file);
        if (text.empty()) return -1;
        st->st_size = text.size();
    }
    return 0;
}

ssize_t readlink_host(int base, const char* name, char* buf, size_t size) {
    auto file = resolve(base, name, Intent::Read, false, AT_SYMLINK_NOFOLLOW);
    if (file.empty()) return -1;
    if (!installed()) return ::readlinkat(base, file.c_str(), buf, size);
    if (!buf || !size) {
        errno = buf ? EINVAL : EFAULT;
        return -1;
    }
    auto target = link_text(file);
    if (target.empty()) return -1;
    size_t n = std::min(size, target.size());
    memcpy(buf, target.data(), n);
    return static_cast<ssize_t>(n);
}

std::string readable_file_path(int fd, bool writable) {
    struct stat file{}, mounted{};
    if (fstat(fd, &file) || !S_ISREG(file.st_mode)) return denied();
    auto path = descriptor_path(fd);
    if (path.empty()) return {};
    if (auto guest = webview_guest_path(path); !guest.empty()) path = guest;
    auto checked = resolve(AT_FDCWD, path.c_str(), writable ? Intent::Write : Intent::Read);
    if (checked.empty() || stat(checked.c_str(), &mounted) ||
        mounted.st_dev != file.st_dev || mounted.st_ino != file.st_ino) return denied();
    return checked;
}

static int open_checked(const std::string& path, int flags, mode_t mode) {
    // Walk canonical components through directory FDs, so replacing a parent
    // by a symlink during open cannot redirect a write. Delay truncation until
    // we have checked the opened inode.
    int dir = ::open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir < 0) return -1;
    size_t start = 1;
    for (;;) {
        size_t end = path.find('/', start);
        bool last = end == path.npos;
        std::string leaf = path.substr(start, end - start);
        if (last && ((flags & O_ACCMODE) != O_RDONLY || (flags & O_TRUNC) != 0) &&
            ::geteuid() == 0 && !((flags & O_CREAT) && (flags & O_EXCL))) {
            // Host root (e.g. inside a container) holds CAP_DAC_OVERRIDE and
            // would otherwise open or truncate mode-0444 guest files, whereas an
            // Android app runs as an unprivileged UID (>= 10000).
            struct stat pre{};
            if (::fstatat(dir, leaf.c_str(), &pre, AT_SYMLINK_NOFOLLOW) == 0 &&
                S_ISREG(pre.st_mode) && (pre.st_mode & 0222) == 0) {
                ::close(dir);
                errno = EACCES;
                return -1;
            }
        }
        int options = last ? (flags & ~O_TRUNC) : (O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        int next = ::openat(dir, leaf.c_str(), options | O_NOFOLLOW, mode);
        int code = errno;
        if (next < 0) {
            ::close(dir);
            errno = code;
            return -1;
        }
        if (last) {
            struct stat st{};
            int error = 0;
            if (fstat(next, &st))
                error = errno;
            else if (S_ISLNK(st.st_mode) ||
                     (S_ISREG(st.st_mode) && st.st_nlink > 1))
                error = EACCES;
            else if (S_ISREG(st.st_mode) && (flags & O_TRUNC)) {
                if ((flags & O_ACCMODE) == O_RDONLY) {
                    // Linux permits open(O_RDONLY | O_CREAT | O_TRUNC) (e.g. sentry-native
                    // file locks), whereas ftruncate() on an O_RDONLY fd fails with EINVAL.
                    // Verify write access and truncate via a pinned O_WRONLY fd on the same inode.
                    int wfd = ::openat(dir, leaf.c_str(), O_WRONLY | O_NOFOLLOW | O_CLOEXEC);
                    if (wfd < 0) {
                        error = errno;
                    } else {
                        struct stat wst{};
                        if (fstat(wfd, &wst))
                            error = errno;
                        else if (wst.st_dev != st.st_dev || wst.st_ino != st.st_ino)
                            error = EACCES;
                        else if (::ftruncate(wfd, 0))
                            error = errno;
                        ::close(wfd);
                    }
                } else if (::ftruncate(next, 0)) {
                    error = errno;
                }
            }
            ::close(dir);
            if (error) {
                ::close(next);
                errno = error;
                return -1;
            }
            return next;
        }
        ::close(dir);
        start = end + 1;
        dir = next;
    }
}

#ifdef __linux__
int fs_stat(const char* path, struct statfs* out) {
    auto file = resolve(AT_FDCWD, path);
    return file.empty() ? -1 : ::statfs(file.c_str(), out);
}
int vfs_stat(const char* path, struct statvfs* out) {
    auto file = resolve(AT_FDCWD, path);
    return file.empty() ? -1 : ::statvfs(file.c_str(), out);
}
int temporary(char* pattern) {
    auto file = resolve(AT_FDCWD, pattern, Intent::Mutate);
    if (file.empty()) return -1;
    if (!file.ends_with("XXXXXX") || strlen(pattern) < 6) {
        errno = EINVAL;
        return -1;
    }
    int fd = mkstemp(file.data());
    if (fd >= 0) memcpy(pattern + strlen(pattern) - 6, file.data() + file.size() - 6, 6);
    return fd;
}
int watch(int fd, const char* path, uint32_t mask) {
    auto file = resolve(AT_FDCWD, path);
    return file.empty() ? -1 : ::inotify_add_watch(fd, file.c_str(), mask | IN_DONT_FOLLOW);
}
#endif
int open_host(int base, const char* name, int flags, mode_t mode) {
    if (!installed()) return ::openat(base, name, flags, mode);
    const bool write = (flags & (O_ACCMODE | O_CREAT | O_TRUNC)) != 0;
    const bool keep = (flags & O_NOFOLLOW) || ((flags & O_CREAT) && (flags & O_EXCL));
    auto path = resolve(base, name, write ? Intent::Write : Intent::Read, false,
                        keep ? AT_SYMLINK_NOFOLLOW : 0);
    if (path.empty()) return -1;
#if defined(__APPLE__)
    // Darwin rejects writes to /dev/urandom, while Android/Linux accept entropy
    // injection on both character devices. Route writable opens to the Darwin
    // entropy device that permits writes.
    if (write && path == "/dev/urandom") path = "/dev/random";
#endif
    return open_checked(path, flags, mode);
}

static std::string entry(int base, const char* name) {
    return resolve(base, name, Intent::Mutate, false, AT_SYMLINK_NOFOLLOW);
}

int mkfifoat(int base, const char* name, mode_t mode) {
    auto file = entry(base, name);
    if (file.empty()) return -1;
    // A document picker grant does not authorize creating special files.
    if (!installed() || !under(file, view.data) || file == view.data) return prohibit();
    if (name[std::strlen(name) - 1] == '/') {
        errno = ENOENT;
        return -1;
    }
    auto slash = file.rfind('/');
    int dir = open_checked(file.substr(0, slash), O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
    if (dir < 0) return -1;
    int rc = ::mkfifoat(dir, file.c_str() + slash + 1, mode & 0777);
    int saved = errno;
    ::close(dir);
    errno = saved;
    return rc;
}

int mkdirat(int base, const char* path, mode_t mode) {
    auto file = entry(base, path);
    if (!file.empty()) {
        return ::mkdirat(base, file.c_str(), mode);
    }
    // POSIX/Linux returns EEXIST before write-permission checks when mkdir targets an
    // already-existing path. Native helpers (e.g. mkdir -p / sentry_path_create_dir_all)
    // walk /data, /data/user, /data/user/0, /data/user/0/<pkg> (or app data ancestors)
    // expecting EEXIST rather than EACCES. Never probe unmounted host paths.
    int err = errno;
    if (installed() && path && *path && err == EACCES) {
        std::string full;
        if (*path == '/') {
            full = clean(path);
        } else {
            auto parent = base_path(base);
            if (!parent.empty()) full = clean(parent + "/" + path);
        }
        if (!full.empty()) {
            if (full == "/" || directory(full) || data_ancestor(full)) {
                errno = EEXIST;
                return -1;
            }
            auto existing = resolve(base, path, Intent::Read, false, AT_SYMLINK_NOFOLLOW);
            if (!existing.empty()) {
                struct stat st{};
                if (::fstatat(base, existing.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0) {
                    errno = EEXIST;
                    return -1;
                }
            }
        }
    }
    errno = err;
    return -1;
}
int mkdir(const char* path, mode_t mode) {
    return paths::mkdirat(AT_FDCWD, path, mode);
}
int unlinkat(int base, const char* path, int flags) {
    auto file = entry(base, path);
    return file.empty() ? -1 : ::unlinkat(base, file.c_str(), flags);
}
int unlink(const char* path) {
    return paths::unlinkat(AT_FDCWD, path, 0);
}
int rmdir(const char* path) {
    return paths::unlinkat(AT_FDCWD, path, AT_REMOVEDIR);
}
int remove(const char* path) {
    auto file = entry(AT_FDCWD, path);
    return file.empty() ? -1 : ::remove(file.c_str());
}
int renameat(int a, const char* from, int b, const char* to) {
    auto old = entry(a, from);
    if (old.empty()) return -1;
    auto dest = entry(b, to);
    return dest.empty() ? -1 : ::renameat(a, old.c_str(), b, dest.c_str());
}
int rename(const char* from, const char* to) {
    return paths::renameat(AT_FDCWD, from, AT_FDCWD, to);
}
int fchmodat(int base, const char* path, mode_t mode, int flags) {
    auto file = resolve(base, path, Intent::Mutate, false, flags);
    return file.empty() ? -1 : ::fchmodat(base, file.c_str(), mode, flags);
}
int chmod(const char* path, mode_t mode) {
    return paths::fchmodat(AT_FDCWD, path, mode, 0);
}
int truncate(const char* path, off_t size) {
    int fd = open_host(AT_FDCWD, path, O_WRONLY | O_CLOEXEC, 0);
    if (fd < 0) return -1;
    int rc = resource_limits::truncate_fd(fd, size);
    int code = errno;
    ::close(fd);
    errno = code;
    return rc;
}
// No hard links or process-wide cwd changes from a guest.
int link(const char*, const char*) {
    return prohibit();
}
int linkat(int, const char*, int, const char*, int) {
    return prohibit();
}
int symlink(const char* target, const char* name) {
    return paths::symlinkat(target, AT_FDCWD, name);
}
int symlinkat(const char* target, int base, const char* name) {
    if (!installed()) return prohibit();
    if (!target || !name) {
        errno = EFAULT;
        return -1;
    }
    if (*name && name[strlen(name) - 1] == '/') {
        errno = ENOENT;
        return -1;
    }
    auto file = entry(base, name);
    if (file.empty()) return -1;
    if (!private_storage(file) || file == view.data) return prohibit();
    auto dest = link_destination(file, target);
    if (dest.empty()) return -1;
    auto checked = resolve(AT_FDCWD, dest.c_str(), Intent::Read, false, AT_SYMLINK_NOFOLLOW);
    if (checked.empty()) return -1;
    if (!private_storage(checked)) return prohibit();
    std::string payload = std::string(link_prefix) + target;
    if (payload.size() >= PATH_MAX) {
        errno = ENAMETOOLONG;
        return -1;
    }
    auto slash = file.rfind('/');
    int dir = open_checked(file.substr(0, slash), O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
    if (dir < 0) return -1;
    int rc = ::symlinkat(payload.c_str(), dir, file.c_str() + slash + 1);
    int saved = errno;
    ::close(dir);
    errno = saved;
    return rc;
}
int chdir(const char*) {
    return prohibit();
}
int fchdir(int) {
    return prohibit();
}
char* getcwd(char* buffer, size_t size) {
    if (!installed()) return ::getcwd(buffer, size);
    const std::string& cwd = view.guest_data;
    if (!buffer) return strdup(cwd.c_str());
    if (size <= cwd.size()) {
        errno = ERANGE;
        return nullptr;
    }
    return strcpy(buffer, cwd.c_str());
}
char* realpath(const char* path, char* out) {
    if (!path) {
        errno = EINVAL;
        return nullptr;
    }
    if (!installed()) return ::realpath(path, out);
    auto file = resolve(AT_FDCWD, path);
    if (file.empty()) return nullptr;
    char resolved[PATH_MAX];
    if (!::realpath(file.c_str(), resolved)) return nullptr;
    std::string guest = guest_path_for_host(
        resolved, *path == '/' ? std::string_view(path) : std::string_view{});
    if (guest.size() >= PATH_MAX) {
        errno = ENAMETOOLONG;
        return nullptr;
    }
    if (!out) return strdup(guest.c_str());
    std::memcpy(out, guest.c_str(), guest.size() + 1);
    return out;
}
}  // namespace artlet::vfs::paths
