#pragma once

#include "platform/virtual_files.hpp"

#include <cstdint>

namespace artlet::guest::files {
// Use AArch64 operation numbers internally, including on x86_64.
enum Operation : uint64_t {
    Set = 5,
    LSet,
    FSet,
    Get,
    LGet,
    FGet,
    List,
    LList,
    FList,
    Remove,
    LRemove,
    FRemove,
    MakeNodeAt = 33,
    SymlinkAt = 36,
    Groups = 158,
    Statx = 291,
};
struct Mount;
FILE* open_mounts(const char* path, const char* mode, int& error);
Mount* read_mount(FILE* stream, Mount* entry, char* buffer, int capacity, int& error);
Mount* next_mount(FILE* stream, int& error);
char* mount_option(const Mount* entry, const char* name);
int close_mounts(FILE* stream);
int linux_error(int host_error);
long dispatch(uint64_t nr, const uint64_t* args, bool arm64, vfs::Source source);

template <bool Arm64, auto SetError>
struct Api {
    template <class... Args>
    static long call(Operation op, Args... args) {
        const uint64_t regs[] = {uint64_t(args)...};
        long rc = dispatch(op, regs, Arm64, vfs::Source::Native);
        if (rc >= 0) return rc;
        SetError(int(-rc));
        return -1;
    }

    static int make_node(int dir, const char* path, unsigned mode) {
        return int(call(MakeNodeAt, dir, path, mode));
    }
    static int fifo_at(int dir, const char* path, unsigned mode) {
        return make_node(dir, path, 0010000 | (mode & 0777));
    }
    static FILE* set_mounts(const char* path, const char* mode) {
        int error = 0;
        FILE* stream = open_mounts(path, mode, error);
        if (error) SetError(error);
        return stream;
    }
    static Mount* get_mount(FILE* stream) {
        int error = 0;
        auto* entry = next_mount(stream, error);
        if (error) SetError(error);
        return entry;
    }
    static Mount* get_mount_r(FILE* stream, Mount* out, char* buffer, int n) {
        int error = 0;
        auto* entry = read_mount(stream, out, buffer, n, error);
        if (error) SetError(error);
        return entry;
    }

    template <class Add>
    static void install(Add add) {
        auto reg = [&](const char* name, auto fn) {
            add(name, reinterpret_cast<void*>(fn));
        };
        reg("mknod", +[](const char* path, unsigned mode, uint64_t) {
            return make_node(-100, path, mode);
        });
        reg("mknodat", +[](int fd, const char* path, unsigned mode, uint64_t) {
            return make_node(fd, path, mode);
        });
        reg("mkfifo", +[](const char* path, unsigned mode) { return fifo_at(-100, path, mode); });
        reg("mkfifoat", &fifo_at);
        reg("setmntent", &set_mounts);
        reg("getmntent", &get_mount);
        reg("getmntent_r", &get_mount_r);
        reg("hasmntopt", &mount_option);
        reg("endmntent", &close_mounts);
        reg(
            "setxattr", +[](const char* path, const char* name, const void* data, size_t n,
                            int flags) { return int(call(Set, path, name, data, n, flags)); });
        reg(
            "lsetxattr", +[](const char* path, const char* name, const void* data, size_t n,
                             int flags) { return int(call(LSet, path, name, data, n, flags)); });
        reg(
            "fsetxattr", +[](int fd, const char* name, const void* data, size_t n, int flags) {
                return int(call(FSet, fd, name, data, n, flags));
            });
        reg(
            "getxattr", +[](const char* path, const char* name, void* data, size_t n) {
                return call(Get, path, name, data, n);
            });
        reg(
            "lgetxattr", +[](const char* path, const char* name, void* data, size_t n) {
                return call(LGet, path, name, data, n);
            });
        reg(
            "fgetxattr", +[](int fd, const char* name, void* data, size_t n) {
                return call(FGet, fd, name, data, n);
            });
        reg(
            "listxattr",
            +[](const char* path, char* list, size_t n) { return call(List, path, list, n); });
        reg(
            "llistxattr",
            +[](const char* path, char* list, size_t n) { return call(LList, path, list, n); });
        reg("flistxattr", +[](int fd, char* list, size_t n) { return call(FList, fd, list, n); });
        reg(
            "removexattr",
            +[](const char* path, const char* name) { return int(call(Remove, path, name)); });
        reg(
            "lremovexattr",
            +[](const char* path, const char* name) { return int(call(LRemove, path, name)); });
        reg("fremovexattr", +[](int fd, const char* name) { return int(call(FRemove, fd, name)); });
        reg(
            "statx", +[](int fd, const char* path, int flags, unsigned mask, void* out) {
                return int(call(Statx, fd, path, flags, mask, out));
            });
    }
};
}  // namespace artlet::guest::files
