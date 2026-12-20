#include "platform/pal.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

namespace artlet::pal {

std::filesystem::path executable_path() {
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    if (!size) return {};
    std::vector<char> path(size);
    if (_NSGetExecutablePath(path.data(), &size) != 0) return {};
    std::error_code ec;
    auto exe = std::filesystem::canonical(path.data(), ec);
    return ec ? std::filesystem::path{} : exe;
}

std::filesystem::path executable_dir() {
    return executable_path().parent_path();
}

namespace {

// Darwin has no memfd seals. Open a separate read-only descriptor before
// unlinking the name and close the last writer before publishing a snapshot.
SharedMemory allocate(size_t size, const uint8_t* snapshot, std::string* error) {
    if (size == 0 || size > INT64_MAX) {
        if (error) *error = "invalid shared memory size";
        return {};
    }
    char name[32];
    std::snprintf(name, sizeof(name), "/artlet-%08x%08x", arc4random(), arc4random());
    int writer = ::shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (writer < 0) {
        if (error) *error = std::string("shm_open: ") + std::strerror(errno);
        return {};
    }
    int reader = snapshot ? ::shm_open(name, O_RDONLY, 0) : -1;
    const int open_error = errno;
    auto fail = [&](const char* op, int code) {
        if (error) *error = std::string(op) + ": " + std::strerror(code);
        if (reader >= 0) ::close(reader);
        ::close(writer);
        return SharedMemory{};
    };
    if (::shm_unlink(name) != 0) return fail("shm_unlink", errno);
    if (snapshot && reader < 0) return fail("shm_open(O_RDONLY)", open_error);
    if (::ftruncate(writer, static_cast<off_t>(size)) != 0) return fail("ftruncate", errno);
    auto memory = SharedMemory::from_fd(writer, size, false, error);
    if (!memory.valid()) {
        ::close(writer);
        if (reader >= 0) ::close(reader);
        return {};
    }
    if (!snapshot) return memory;
    std::memcpy(memory.data(), snapshot, size);
    memory.reset();
    auto immutable = SharedMemory::from_fd(reader, size, true, error);
    if (!immutable.valid()) ::close(reader);
    return immutable;
}

}  // namespace

SharedMemory SharedMemory::create(const std::string&, size_t size, std::string* error) {
    return allocate(size, nullptr, error);
}

SharedMemory SharedMemory::create_immutable_copy(const std::string&, const uint8_t* src,
                                                size_t size, std::string* error) {
    if (!src) {
        if (error) *error = "immutable snapshot requires non-null source";
        return {};
    }
    return allocate(size, src, error);
}

}  // namespace artlet::pal
