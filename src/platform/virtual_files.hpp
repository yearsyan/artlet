#pragma once

#include <cstdint>
#include <cstdio>
#include <dirent.h>
#include <fcntl.h>
#include <map>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <vector>

namespace artlet::vfs {

inline constexpr char kernel_release[] = "6.6.30-android17-artlet";
inline constexpr char hostname[] = "localhost";

// Android pseudo-files and metadata exposed to each guest process.
struct Device {
    std::string process = "dev.artlet.app";
    unsigned uid = 10000;
    std::string abi;
    std::string properties;
};
struct Entry {
    std::string name;
    mode_t mode;
};
struct Node {
    mode_t mode = S_IFREG | 0444;
    std::string data;
    std::string link;
    std::vector<Entry> children;
};
enum class Source {
    Native,
    Syscall,
    Shell,
    AdbShell,
    Java,
    JavaFile
};

void configure(Device device, bool trace);
void set_process_name(std::string name);
std::string process_name();
uint32_t process_uid();
// Resolve Android aliases and guest working-directory paths for policy labels.
std::string guest_name(const std::string& path);
void shutdown();
bool managed(std::string_view path);
// Returns zero or a positive errno. Metadata queries do not generate maps.
int lookup(
    std::string_view path, Node& node, bool contents, Source source, std::string_view operation);
std::string missing_key(Source source, std::string_view operation, std::string_view path);
std::map<std::string, uint64_t> misses();

int open_at(int dirfd, const char* path, int flags, mode_t mode, Source source = Source::Native);
FILE* open_file(const char* path, const char* mode);
DIR* open_dir(const char* path);
int stat_at(
    int dirfd, const char* path, struct stat* st, int flags, Source source = Source::Native);
int stat_fd(int fd, struct stat* st);
bool virtual_stat(int fd, struct stat* st);
int access_at(int dirfd, const char* path, int mode, int flags, Source source = Source::Native);
ssize_t
readlink_at(int dirfd, const char* path, char* buf, size_t size, Source source = Source::Native);

inline int access(const char* path, int mode) {
    return access_at(AT_FDCWD, path, mode, 0);
}
inline ssize_t readlink(const char* path, char* buf, size_t size) {
    return readlink_at(AT_FDCWD, path, buf, size);
}
inline ssize_t readlinkat(int dirfd, const char* path, char* buf, size_t size) {
    return readlink_at(dirfd, path, buf, size);
}
inline int faccessat(int dirfd, const char* path, int mode, int flags) {
    return access_at(dirfd, path, mode, flags);
}

namespace detail {
int proc_node(std::string_view path, const Device& device, Node& node, bool contents,
              Source source = Source::Native);
std::string descriptor_name(int fd);
std::string directory_name(int fd);
}  // namespace detail
}  // namespace artlet::vfs
