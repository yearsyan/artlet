#pragma once
#include <cstdint>
#include <functional>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>

namespace artlet::guest::pipes {
enum : uint64_t {
    Vmsplice = 75,
    Splice = 76,
    Tee = 77
};
void install(const std::function<void(const char*, void*)>& add);
long dispatch(uint64_t nr, const uint64_t* args, bool arm64);

#ifdef __APPLE__
int create(int* fds, int flags);
int alias(int source, int target);
void forget(int fd);
int access_mode(int fd);
void describe(int fd, struct stat& info);
ssize_t readv(int fd, const iovec* vec, int count);
ssize_t writev(int fd, const iovec* vec, int count);
ssize_t read(int fd, void* data, size_t len);
ssize_t write(int fd, const void* data, size_t len);
#endif
}  // namespace artlet::guest::pipes
