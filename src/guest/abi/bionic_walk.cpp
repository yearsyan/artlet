#include "guest/abi/bionic_walk.hpp"
#include "guest/abi/arm64_stat.hpp"
#include "guest/abi/bionic_files.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fnmatch.h>
#include <memory>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

namespace artlet::guest::walk {
struct Entry {
    uint64_t ino;
    int64_t offset;
    uint16_t length;
    uint8_t type;
    char name[256];
};
static_assert(sizeof(Entry) == 280 && offsetof(Entry, name) == 19);

struct Glob {
    size_t count, matched, offset;
    int flags;
    char** paths;
    uintptr_t error_fn, close_dir, read_dir, open_dir, lstat_fn, stat_fn;
};
static_assert(sizeof(Glob) == 88 && offsetof(Glob, paths) == 32);

namespace {
struct Close {
    void operator()(DIR* dir) const { closedir(dir); }
};
using Directory = std::unique_ptr<DIR, Close>;

Directory open_directory(int fd, const char* path) {
    int handle =
        vfs::open_at(fd == -100 ? AT_FDCWD : fd, path, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
    if (handle < 0) return {};
    Directory dir(fdopendir(handle));
    if (!dir) {
        int saved = errno;
        close(handle);
        errno = saved;
    }
    return dir;
}

}  // namespace

std::string join(const std::string& parent, const char* name) {
    return parent.empty() || parent.ends_with('/') ? parent + name : parent + "/" + name;
}

// Close each directory before invoking any app code or descending into it.
int read_names(const std::string& path, bool dots, std::vector<std::string>& names) {
    auto dir = open_directory(-100, path.c_str());
    if (!dir) return files::linux_error(errno);
    for (;;) {
        errno = 0;
        auto* item = readdir(dir.get());
        if (!item) return errno ? files::linux_error(errno) : 0;
        std::string_view name(item->d_name);
        if (dots || (name != "." && name != "..")) names.emplace_back(name);
    }
}

int scan(
    Invoke call, int fd, const char* path, Entry*** list, uintptr_t filter, uintptr_t compare) {
    int saved_errno = errno;
    if (!path || !list) return -EFAULT;
    auto dir = open_directory(fd, path);
    if (!dir) return -files::linux_error(errno);
    using Owner = std::unique_ptr<Entry, decltype(&std::free)>;
    std::vector<Owner> entries;
    for (;;) {
        errno = 0;
        dirent* item = readdir(dir.get());
        if (!item) {
            if (errno) return -files::linux_error(errno);
            break;
        }
        if (std::strlen(item->d_name) >= sizeof(Entry::name)) return -36;
        Entry entry{};
        entry.ino = item->d_ino;
#ifdef __APPLE__
        entry.offset = item->d_seekoff;
#else
        entry.offset = item->d_off;
#endif
        entry.type = item->d_type;
        std::strcpy(entry.name, item->d_name);
        entry.length = (offsetof(Entry, name) + std::strlen(entry.name) + 8) & ~size_t(7);
        if (filter) {
            using Filter = int (*)(const Entry*);
            int keep = call ? call(filter, uintptr_t(&entry), 0, 0, 0)
                            : reinterpret_cast<Filter>(filter)(&entry);
            if (!keep) continue;
        }
        Owner copy(static_cast<Entry*>(std::malloc(sizeof(Entry))), &std::free);
        if (!copy) return -ENOMEM;
        *copy = entry;
        entries.emplace_back(std::move(copy));
    }
    dir.reset();
    if (entries.size() > INT32_MAX) return -75;
    if (compare) {
        std::sort(entries.begin(), entries.end(), [&](const Owner& lhs, const Owner& rhs) {
            const Entry* a = lhs.get();
            const Entry* b = rhs.get();
            using Compare = int (*)(const Entry**, const Entry**);
            return (call ? call(compare, uintptr_t(&a), uintptr_t(&b), 0, 0)
                         : reinterpret_cast<Compare>(compare)(&a, &b)) < 0;
        });
    }
    auto** result = static_cast<Entry**>(std::calloc(entries.size() + 1, sizeof(Entry*)));
    if (!result) return -ENOMEM;
    for (size_t i = 0; i < entries.size(); ++i)
        result[i] = entries[i].release();
    *list = result;
    errno = saved_errno;
    return int(entries.size());
}

namespace {
struct Location {
    int base, level;
};
using Identity = std::pair<dev_t, ino_t>;

struct Visitor {
    Invoke call;
    uintptr_t callback;
    int flags;
    bool extended;
    int& error;
    std::vector<Identity> ancestors;

    int report(const std::string& path, const struct stat& st, int kind) const {
        auto start = path.rfind('/');
        Location place{start == path.npos ? 0 : int(start + 1), int(ancestors.size())};
        if (call) {
            auto guest = arm64_stat(st);
            return call(callback, uintptr_t(path.c_str()), uintptr_t(&guest), kind,
                        extended ? uintptr_t(&place) : 0);
        }
        using Simple = int (*)(const char*, const struct stat*, int);
        using Extended = int (*)(const char*, const struct stat*, int, Location*);
        if (extended) return reinterpret_cast<Extended>(callback)(path.c_str(), &st, kind, &place);
        return reinterpret_cast<Simple>(callback)(path.c_str(), &st, kind);
    }

    int walk(const std::string& path) {
        constexpr int physical = 1, mount = 2, depth = 4;
        constexpr int file = 0, directory = 1, unreadable = 2, post = 3, unknown = 4, link = 5,
                      dangling = 6;
        if (path.size() >= 4096) {
            error = 36;
            return -1;
        }
        struct stat st {};
        if (vfs::stat_at(AT_FDCWD, path.c_str(), &st, flags & physical ? AT_SYMLINK_NOFOLLOW : 0)) {
            int reason = files::linux_error(errno);
            if (!(flags & physical) && reason == ENOENT &&
                !vfs::stat_at(AT_FDCWD, path.c_str(), &st, AT_SYMLINK_NOFOLLOW) &&
                S_ISLNK(st.st_mode))
                return report(path, st, dangling);
            if (reason == EACCES) return report(path, st, unknown);
            if (!ancestors.empty() && reason == ENOENT) return 0;
            error = reason;
            return -1;
        }
        if ((flags & mount) && !ancestors.empty() && st.st_dev != ancestors.front().first) return 0;
        if (!S_ISDIR(st.st_mode)) return report(path, st, S_ISLNK(st.st_mode) ? link : file);
        Identity id{st.st_dev, st.st_ino};
        if (std::find(ancestors.begin(), ancestors.end(), id) != ancestors.end()) return 0;
        std::vector<std::string> names;
        if (int rc = read_names(path, false, names)) {
            if (rc == EACCES || rc == EPERM) return report(path, st, unreadable);
            error = rc;
            return -1;
        }
        if (!(flags & depth)) {
            int rc = report(path, st, directory);
            if (rc) return rc;
        }
        ancestors.emplace_back(id);
        for (const auto& name : names) {
            int rc = walk(join(path, name.c_str()));
            if (rc) return rc;
        }
        ancestors.pop_back();
        return flags & depth ? report(path, st, post) : 0;
    }
};
}  // namespace

int visit(Invoke call,
          const char* path,
          uintptr_t callback,
          int limit,
          int flags,
          bool extended,
          int& error) {
    if (!path || !callback || limit < 1 || (flags & ~15)) {
        error = EINVAL;
        return -1;
    }
    // FTW_CHDIR would change the entire host process's working directory.
    if (flags & 8) {
        error = 95;
        return -1;
    }
    std::string root(path);
    while (root.size() > 1 && root.back() == '/')
        root.pop_back();
    return Visitor{call, callback, flags, extended, error, {}}.walk(root);
}

namespace {
// Bionic uses the BSD glob_t layout and flags, independent of the host libc.
constexpr int append = 1, dooffs = 2, abort_on_error = 4, mark = 8, nocheck = 16, nosort = 32;
constexpr int alternate = 64, brace = 128, magic = 256, nomagic = 512, tilde = 2048;
constexpr int limit = 4096, noescape = 8192;
constexpr int no_space = -1, aborted = -2, no_match = -3;

struct Search {
    Invoke call;
    uintptr_t callback;
    int flags;
    int& error;
    bool has_magic = false;
    std::vector<std::string> results;

    int failed(const std::string& parent, int reason) {
        const char* dir = parent.empty() ? "." : parent.c_str();
        using ErrorFn = int (*)(const char*, int);
        bool stop = callback && (call ? call(callback, uintptr_t(dir), reason, 0, 0)
                                      : reinterpret_cast<ErrorFn>(callback)(dir, reason));
        if (stop || (flags & abort_on_error)) {
            error = reason;
            return aborted;
        }
        return 0;
    }

    int search(const std::string& pattern) {
        const bool trailing = pattern.ends_with('/');
        std::vector<std::string> parents{pattern.starts_with('/') ? "/" : ""};
        for (size_t at = 0; at < pattern.size();) {
            size_t end = pattern.find('/', at);
            auto part = pattern.substr(at, end - at);
            at = end == pattern.npos ? pattern.size() : end + 1;
            if (part.empty()) continue;
            bool wild = false;
            std::string literal;
            for (size_t i = 0; i < part.size(); ++i) {
                char c = part[i];
                if (c == '\\' && !(flags & noescape) && i + 1 < part.size())
                    c = part[++i];
                else if (c == '*' || c == '?' || (c == '[' && part.find(']', i + 1) != part.npos))
                    wild = true;
                literal += c;
            }
            if (!wild) {
                for (auto& base : parents)
                    base = join(base, literal.c_str());
                continue;
            }
            has_magic = true;
            std::vector<std::string> next;
            for (auto& base : parents) {
                auto dir = open_directory(-100, base.empty() ? "." : base.c_str());
                if (!dir) {
                    if (int rc = failed(base, files::linux_error(errno))) return rc;
                    continue;
                }
                for (;;) {
                    errno = 0;
                    auto* entry = readdir(dir.get());
                    if (!entry) {
                        if (errno) {
                            if (int rc = failed(base, files::linux_error(errno))) return rc;
                        }
                        break;
                    }
                    int opts = FNM_PERIOD | ((flags & noescape) ? FNM_NOESCAPE : 0);
                    if (fnmatch(part.c_str(), entry->d_name, opts)) continue;
                    if ((flags & limit) && next.size() >= 16384) {
                        error = ENOMEM;
                        return no_space;
                    }
                    next.push_back(join(base, entry->d_name));
                }
            }
            parents = std::move(next);
        }
        for (auto& path : parents) {
            struct stat st {};
            if (path.empty() || vfs::stat_at(AT_FDCWD, path.c_str(), &st, AT_SYMLINK_NOFOLLOW))
                continue;
            if (S_ISLNK(st.st_mode) && (trailing || (flags & mark)))
                vfs::stat_at(AT_FDCWD, path.c_str(), &st, 0);
            if (trailing && !S_ISDIR(st.st_mode)) continue;
            if ((trailing || (flags & mark)) && S_ISDIR(st.st_mode) && !path.ends_with('/'))
                path += '/';
            results.emplace_back(std::move(path));
        }
        return 0;
    }
};
}  // namespace

int expand(
    Invoke call, const char* pattern, int flags, uintptr_t error_fn, Glob* result, int& error) {
    if (!result || !pattern) {
        error = EFAULT;
        return aborted;
    }
    if (!(flags & append)) {
        result->count = 0;
        result->paths = nullptr;
        if (!(flags & dooffs)) result->offset = 0;
    }
    result->matched = 0;
    result->flags = flags & ~magic;
    result->error_fn = error_fn;
    // A guest-supplied filesystem cannot be used to open host paths.
    if (flags & alternate) {
        error = 95;
        return aborted;
    }
    std::string value(pattern);
    if ((flags & tilde) && (value == "~" || value.starts_with("~/"))) value.replace(0, 1, "/data");
    Search search{call, error_fn, flags, error, false, {}};
    std::vector<std::string> pending{value};
    size_t expanded = 0;
    while (!pending.empty()) {
        auto item = std::move(pending.back());
        pending.pop_back();
        if (flags & brace) {
            size_t open = item.rfind('{');
            size_t end = open == item.npos ? item.npos : item.find('}', open);
            if (end != item.npos && item.find(',', open) < end) {
                for (auto i = end; i > open;) {
                    auto pos = item.rfind(',', i - 1);
                    if (pos == item.npos || pos < open) pos = open;
                    if (++expanded > 4096) {
                        error = ENOMEM;
                        return no_space;
                    }
                    pending.push_back(item.substr(0, open) + item.substr(pos + 1, i - pos - 1) +
                                      item.substr(end + 1));
                    i = pos;
                }
                continue;
            }
        }
        if (int rc = search.search(item)) return rc;
    }
    auto& matches = search.results;
    if (search.has_magic) result->flags |= magic;
    result->matched = matches.size();
    if (matches.empty()) {
        if (!(flags & nocheck) && (!(flags & nomagic) || search.has_magic)) return no_match;
        matches.emplace_back(pattern);
    }
    if (!(flags & nosort)) std::sort(matches.begin(), matches.end());
    constexpr size_t max = SIZE_MAX / sizeof(char*);
    if (result->offset >= max || result->count >= max - result->offset ||
        matches.size() >= max - result->offset - result->count) {
        error = ENOMEM;
        return no_space;
    }
    size_t start = result->offset + result->count;
    auto** paths = static_cast<char**>(std::calloc(start + matches.size() + 1, sizeof(char*)));
    if (!paths) {
        error = ENOMEM;
        return no_space;
    }
    if (result->paths) std::memcpy(paths, result->paths, start * sizeof(char*));
    for (size_t i = 0; i < matches.size(); ++i) {
        paths[start + i] = strdup(matches[i].c_str());
        if (!paths[start + i]) {
            for (size_t j = 0; j < i; ++j)
                std::free(paths[start + j]);
            std::free(paths);
            error = ENOMEM;
            return no_space;
        }
    }
    std::free(result->paths);
    result->paths = paths;
    result->count += matches.size();
    return 0;
}

void release(Glob* result) {
    if (!result || !result->paths) return;
    for (size_t i = 0; i < result->count; ++i)
        std::free(result->paths[result->offset + i]);
    std::free(result->paths);
    result->paths = nullptr;
    result->count = result->matched = 0;
}

}  // namespace artlet::guest::walk
