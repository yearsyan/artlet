#include "platform/pal.hpp"

#include <cerrno>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <sys/mman.h>
#include <unistd.h>

namespace artlet::pal {

size_t page_size() {
    static const size_t cached = []() -> size_t {
        long v = ::sysconf(_SC_PAGESIZE);
        return v > 0 ? static_cast<size_t>(v) : 4096u;
    }();
    return cached;
}

bool ensure_directory(const std::filesystem::path& path, std::string* error) {
    std::error_code ec;
    if (std::filesystem::exists(path, ec)) {
        if (std::filesystem::is_directory(path, ec)) {
            return true;
        }
        if (error) {
            *error = "path exists but is not a directory: " + path.string();
        }
        return false;
    }
    if (!std::filesystem::create_directories(path, ec) && ec) {
        if (error) {
            *error = "failed to create directory " + path.string() + ": " + ec.message();
        }
        return false;
    }
    return true;
}

SharedMemory::~SharedMemory() {
    reset();
}

SharedMemory::SharedMemory(SharedMemory&& other) noexcept
    : fd_(other.fd_), data_(other.data_), size_(other.size_) {
    other.fd_ = -1;
    other.data_ = nullptr;
    other.size_ = 0;
}

SharedMemory& SharedMemory::operator=(SharedMemory&& other) noexcept {
    if (this != &other) {
        reset();
        fd_ = other.fd_;
        data_ = other.data_;
        size_ = other.size_;
        other.fd_ = -1;
        other.data_ = nullptr;
        other.size_ = 0;
    }
    return *this;
}

SharedMemory SharedMemory::from_fd(int fd, size_t size_bytes, bool read_only, std::string* error) {
    SharedMemory shm;
    if (fd < 0 || size_bytes == 0) {
        if (error) *error = "invalid fd or size_bytes for SharedMemory::from_fd";
        return shm;
    }

    int prot = read_only ? PROT_READ : (PROT_READ | PROT_WRITE);
    void* ptr = ::mmap(nullptr, size_bytes, prot, MAP_SHARED, fd, 0);
    if (ptr == MAP_FAILED) {
        if (error) *error = std::string("mmap(from_fd) failed: ") + std::strerror(errno);
        return shm;
    }

    shm.fd_ = fd;
    shm.data_ = static_cast<uint8_t*>(ptr);
    shm.size_ = size_bytes;
    return shm;
}

void SharedMemory::reset() {
    if (data_ != nullptr && size_ > 0) {
        ::munmap(data_, size_);
    }
    if (fd_ >= 0) {
        ::close(fd_);
    }
    fd_ = -1;
    data_ = nullptr;
    size_ = 0;
}

DynamicLibrary::~DynamicLibrary() {
    close();
}

DynamicLibrary::DynamicLibrary(DynamicLibrary&& other) noexcept : handle_(other.handle_) {
    other.handle_ = nullptr;
}

DynamicLibrary& DynamicLibrary::operator=(DynamicLibrary&& other) noexcept {
    if (this != &other) {
        close();
        handle_ = other.handle_;
        other.handle_ = nullptr;
    }
    return *this;
}

bool DynamicLibrary::open(const std::filesystem::path& path,
                          bool global_symbols,
                          std::string* error,
                          bool pin_in_memory) {
    close();
    int flags = RTLD_NOW | (global_symbols ? RTLD_GLOBAL : RTLD_LOCAL);
#if defined(RTLD_NODELETE)
    if (pin_in_memory) {
        flags |= RTLD_NODELETE;
    }
#else
    (void)pin_in_memory;
#endif
    handle_ = ::dlopen(path.c_str(), flags);
    if (!handle_) {
        if (error) {
            const char* err = ::dlerror();
            *error = err ? err : "unknown dlopen failure";
        }
        return false;
    }
    return true;
}

void* DynamicLibrary::symbol(const char* name, std::string* error) const {
    if (!handle_) {
        if (error) *error = "library is not loaded";
        return nullptr;
    }
    ::dlerror();
    void* sym = ::dlsym(handle_, name);
    const char* err = ::dlerror();
    if (err != nullptr) {
        if (error) *error = err;
        return nullptr;
    }
    return sym;
}

void DynamicLibrary::close() {
    if (handle_) {
        ::dlclose(handle_);
        handle_ = nullptr;
    }
}

int64_t host_monotonic_ns() {
    struct timespec ts {};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000LL + static_cast<int64_t>(ts.tv_nsec);
}

int64_t host_wall_time_ms() {
    struct timespec ts {};
    ::clock_gettime(CLOCK_REALTIME, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000LL + static_cast<int64_t>(ts.tv_nsec) / 1'000'000LL;
}

RuntimeClock::RuntimeClock(artlet_clock_mode_t mode)
    : mode_(mode),
      boot_monotonic_ns_(host_monotonic_ns()),
      controlled_ns_(0),
      controlled_wall_ms_(1'700'000'000'000LL) {}

void RuntimeClock::reset(artlet_clock_mode_t mode) {
    mode_ = mode;
    boot_monotonic_ns_ = host_monotonic_ns();
    controlled_ns_.store(0, std::memory_order_release);
    controlled_wall_ms_.store(1'700'000'000'000LL, std::memory_order_release);
}

int64_t RuntimeClock::monotonic_ns() const {
    if (mode_ == ARTLET_CLOCK_CONTROLLED) {
        return controlled_ns_.load(std::memory_order_acquire);
    }
    return host_monotonic_ns();
}

int64_t RuntimeClock::uptime_ms() const {
    if (mode_ == ARTLET_CLOCK_CONTROLLED) {
        return controlled_ns_.load(std::memory_order_acquire) / 1'000'000LL;
    }
    return (host_monotonic_ns() - boot_monotonic_ns_) / 1'000'000LL;
}

int64_t RuntimeClock::wall_time_ms() const {
    if (mode_ == ARTLET_CLOCK_CONTROLLED) {
        return controlled_wall_ms_.load(std::memory_order_acquire);
    }
    return host_wall_time_ms();
}

void RuntimeClock::advance_ns(int64_t delta_ns) {
    if (mode_ != ARTLET_CLOCK_CONTROLLED || delta_ns <= 0) {
        return;
    }
    controlled_ns_.fetch_add(delta_ns, std::memory_order_acq_rel);
    controlled_wall_ms_.fetch_add(delta_ns / 1'000'000LL, std::memory_order_acq_rel);
}

}  // namespace artlet::pal
