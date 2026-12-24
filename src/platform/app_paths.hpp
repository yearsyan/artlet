#pragma once
#include "platform/virtual_files.hpp"
#include <functional>

#ifdef __linux__
#include <sys/statfs.h>
#include <sys/statvfs.h>
#endif
namespace artlet::vfs::paths {
#ifdef __linux__
int fs_stat(const char* path, struct statfs* out);
int vfs_stat(const char* path, struct statvfs* out);
int temporary(char* pattern);
int watch(int fd, const char* path, uint32_t mask);
#endif

// Configured once, before loading the application. Only the launcher supplies mounts.
bool install(std::string package, std::string apk, std::string data, std::string pack,
             std::string catalog, std::string plugins = {}, unsigned uid = 10000);
// Only the synchronous, host-owned plugin discovery call may read this input.
bool discover_webview_plugins(const std::function<void(const std::string&)>& discover);
// Reverse only files published by the system provider. Never returns a host path.
std::string_view webview_guest_path(std::string_view path);
// Reverse host paths backed by mounted APKs (WebView provider or primary base.apk).
std::string_view guest_asset_path(std::string_view path);
bool installed();
// Immutable host-only container paths (never exposed as guest mounts).
std::string container_root();
std::string host_secure_dir();
// The driver consumes this data directly. Keep it outside guest-writable mounts.
int open_pipeline_cache_dir(bool create);
// Verify that a regular descriptor refers to a readable mount, by identity.
std::string readable_file_path(int fd, bool writable = false);
bool directory(std::string_view path, Node* node = nullptr);
bool data_ancestor(std::string_view path);
enum class Intent {
    Read,
    Write,
    Mutate
};
std::string resolve(int base, const char* name, Intent intent = Intent::Read,
                    bool preserve_input = false, int at_flags = 0);
std::string canonical_name(const char* name);
int stat_host(int base, const char* name, struct stat* st, int flags);
ssize_t readlink_host(int base, const char* name, char* buf, size_t size);
int open_host(int base, const char* name, int flags, mode_t mode);
int mkfifoat(int base, const char* path, mode_t mode);
int mkdirat(int base, const char* path, mode_t mode);
int mkdir(const char* path, mode_t mode);
int unlinkat(int base, const char* path, int flags);
int unlink(const char* path);
int rmdir(const char* path);
int remove(const char* path);
int renameat(int a, const char* from, int b, const char* to);
int rename(const char* from, const char* to);
int fchmodat(int base, const char* path, mode_t mode, int flags);
int chmod(const char* path, mode_t mode);
int truncate(const char* path, off_t size);
int link(const char*, const char*);
int linkat(int, const char*, int, const char*, int);
int symlink(const char*, const char*);
int symlinkat(const char*, int, const char*);
int chdir(const char*);
int fchdir(int);
char* getcwd(char* buffer, size_t size);
char* realpath(const char* path, char* out);
}  // namespace artlet::vfs::paths
