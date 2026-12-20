#pragma once

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace artlet::guest::walk {
// Guest callbacks are synchronous. A null bridge denotes native x86_64.
using Invoke = int (*)(uintptr_t pc, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
struct Entry;
struct Glob;
struct Tree;
// Android LP64 fts.h. Darwin's FTSENT uses different length fields and
// neither host libc understands our virtual mounts or translated callbacks.
struct TreeEntry {
    TreeEntry *cycle, *parent, *link;
    long number;
    void* pointer;
    char *access, *path;
    int error, symfd;
    size_t length, namelen;
    uint64_t ino, dev;
    uint32_t links;
    int16_t level;
    uint16_t info, flags, instruction;
    void* metadata;
    char name[256];
};
static_assert(offsetof(TreeEntry, level) == 100 && offsetof(TreeEntry, metadata) == 112 &&
              offsetof(TreeEntry, name) == 120);
std::string join(const std::string& parent, const char* name);
int read_names(const std::string& path, bool dots, std::vector<std::string>& names);
Tree* tree_open(Invoke, char* const* paths, int options, uintptr_t compare, int& error);
TreeEntry* tree_read(Tree* tree, int& error);
TreeEntry* tree_children(Tree* tree, int options, int& error);
int tree_set(Tree* tree, TreeEntry* entry, int instruction);
int tree_close(Tree* tree);
int scan(Invoke, int fd, const char* path, Entry*** list, uintptr_t filter, uintptr_t compare);
int visit(
    Invoke, const char* path, uintptr_t callback, int limit, int flags, bool extended, int& error);
int expand(Invoke, const char* pattern, int flags, uintptr_t error_fn, Glob* result, int& error);
void release(Glob* result);

template <auto SetError, auto Call = nullptr>
struct Api {
    static int
    scan_at(int fd, const char* path, Entry*** list, uintptr_t filter, uintptr_t compare) {
        int result = scan(Call, fd, path, list, filter, compare);
        if (result >= 0) return result;
        SetError(-result);
        return -1;
    }
    static int scan_dir(const char* path, Entry*** list, uintptr_t filter, uintptr_t compare) {
        return scan_at(-100, path, list, filter, compare);
    }
    static int traverse(const char* path, uintptr_t callback, int limit, int flags, bool extended) {
        int error = 0;
        int rc = visit(Call, path, callback, limit, flags, extended, error);
        if (error) SetError(error);
        return rc;
    }
    static int ftw(const char* path, uintptr_t callback, int limit) {
        return traverse(path, callback, limit, 0, false);
    }
    static int nftw(const char* path, uintptr_t callback, int limit, int flags) {
        return traverse(path, callback, limit, flags, true);
    }
    static int glob(const char* pattern, int flags, uintptr_t error_fn, Glob* result) {
        int error = 0;
        int rc = expand(Call, pattern, flags, error_fn, result, error);
        if (error) SetError(error);
        return rc;
    }

    template <class Add>
    static void install(Add add) {
        auto reg = [&](const char* name, auto fn) {
            add(name, reinterpret_cast<void*>(fn));
        };
        reg("scandir", &scan_dir);
        reg("scandir64", &scan_dir);
        reg("scandirat", &scan_at);
        reg("scandirat64", &scan_at);
        reg("ftw", &ftw);
        reg("ftw64", &ftw);
        reg("nftw", &nftw);
        reg("nftw64", &nftw);
        reg("glob", &glob);
        reg("globfree", &release);
        reg("fts_open", +[](char* const* paths, int options, uintptr_t compare) {
            int error = 0;
            auto* tree = tree_open(Call, paths, options, compare, error);
            if (!tree) SetError(error);
            return tree;
        });
        reg("fts_read", +[](Tree* tree) {
            int error = 0;
            auto* entry = tree_read(tree, error);
            if (!entry) SetError(error);
            return entry;
        });
        reg("fts_children", +[](Tree* tree, int options) {
            int error = 0;
            auto* entry = tree_children(tree, options, error);
            SetError(error);
            return entry;
        });
        reg("fts_set", +[](Tree* tree, TreeEntry* entry, int instruction) {
            if (!tree_set(tree, entry, instruction)) return 0;
            SetError(EINVAL);
            return -1;
        });
        reg("fts_close", &tree_close);
    }
};
}  // namespace artlet::guest::walk
