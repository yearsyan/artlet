#include "platform/pal.hpp"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

namespace artlet::pal {

std::filesystem::path executable_dir() {
    std::error_code ec;
    auto path = std::filesystem::read_symlink("/proc/self/exe", ec);
    return ec ? std::filesystem::path{} : path.parent_path();
}

SharedMemory SharedMemory::create(const std::string& name, size_t size_bytes, std::string* error) {
    SharedMemory shm;
    if (size_bytes == 0) {
        if (error) *error = "shared memory size must be > 0";
        return shm;
    }

    int fd = ::memfd_create(name.c_str(), MFD_CLOEXEC);
    if (fd < 0) {
        if (error) *error = std::string("memfd_create failed: ") + std::strerror(errno);
        return shm;
    }

    if (::ftruncate(fd, static_cast<off_t>(size_bytes)) != 0) {
        if (error) *error = std::string("ftruncate failed: ") + std::strerror(errno);
        ::close(fd);
        return shm;
    }

    void* ptr = ::mmap(nullptr, size_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (ptr == MAP_FAILED) {
        if (error) *error = std::string("mmap failed: ") + std::strerror(errno);
        ::close(fd);
        return shm;
    }

    shm.fd_ = fd;
    shm.data_ = static_cast<uint8_t*>(ptr);
    shm.size_ = size_bytes;
    return shm;
}

SharedMemory SharedMemory::create_immutable_copy(const std::string& name,
                                                 const uint8_t* src,
                                                 size_t size_bytes,
                                                 std::string* error) {
    SharedMemory shm;
    if (!src || size_bytes == 0) {
        if (error) *error = "immutable snapshot requires non-null source and size > 0";
        return shm;
    }

    int fd = ::memfd_create(name.c_str(), MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0) {
        if (error) *error = std::string("memfd_create(sealing) failed: ") + std::strerror(errno);
        return shm;
    }

    if (::ftruncate(fd, static_cast<off_t>(size_bytes)) != 0) {
        if (error) *error = std::string("ftruncate failed: ") + std::strerror(errno);
        ::close(fd);
        return shm;
    }

    void* rw_ptr = ::mmap(nullptr, size_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (rw_ptr == MAP_FAILED) {
        if (error) *error = std::string("mmap(rw) failed: ") + std::strerror(errno);
        ::close(fd);
        return shm;
    }
    std::memcpy(rw_ptr, src, size_bytes);
    // Must unmap writable MAP_SHARED mapping before F_SEAL_WRITE succeeds.
    ::munmap(rw_ptr, size_bytes);

    int seals = F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL;
    if (::fcntl(fd, F_ADD_SEALS, seals) != 0) {
        if (error) *error = std::string("fcntl(F_ADD_SEALS) failed: ") + std::strerror(errno);
        ::close(fd);
        return shm;
    }

    // Reopen the sealed memfd O_RDONLY via /proc/self/fd/<fd> to drop FMODE_WRITE;
    // otherwise Linux shmem_mmap rejects MAP_SHARED + PROT_READ with EPERM on an O_RDWR fd
    // sealed with F_SEAL_WRITE because of VM_MAYWRITE.
    std::string proc_fd = "/proc/self/fd/" + std::to_string(fd);
    int ro_fd = ::open(proc_fd.c_str(), O_RDONLY | O_CLOEXEC);
    ::close(fd);
    if (ro_fd < 0) {
        if (error) *error = std::string("open(") + proc_fd + ", O_RDONLY) failed: " + std::strerror(errno);
        return shm;
    }

    void* ro_ptr = ::mmap(nullptr, size_bytes, PROT_READ, MAP_SHARED, ro_fd, 0);
    if (ro_ptr == MAP_FAILED) {
        if (error) *error = std::string("mmap(ro) failed: ") + std::strerror(errno);
        ::close(ro_fd);
        return shm;
    }

    shm.fd_ = ro_fd;
    shm.data_ = static_cast<uint8_t*>(ro_ptr);
    shm.size_ = size_bytes;
    return shm;
}

}  // namespace artlet::pal
