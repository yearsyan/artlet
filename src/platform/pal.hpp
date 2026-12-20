#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>

#include "artlet/runtime_api.h"

namespace artlet::pal {

// Always query host OS page size dynamically (never hardcode 4096).
size_t page_size();

// Returns an empty path when the executable location is unavailable.
std::filesystem::path executable_dir();
#if defined(__APPLE__)
std::filesystem::path executable_path();
#endif

// Ensure directory (and parents) exists.
bool ensure_directory(const std::filesystem::path& path, std::string* error = nullptr);

// Cross-platform shared memory region (Linux: memfd_create + mmap).
class SharedMemory {
public:
    SharedMemory() = default;
    ~SharedMemory();

    SharedMemory(const SharedMemory&) = delete;
    SharedMemory& operator=(const SharedMemory&) = delete;
    SharedMemory(SharedMemory&& other) noexcept;
    SharedMemory& operator=(SharedMemory&& other) noexcept;

    static SharedMemory create(const std::string& name, size_t size_bytes, std::string* error = nullptr);
    static SharedMemory create_immutable_copy(const std::string& name,
                                              const uint8_t* src,
                                              size_t size_bytes,
                                              std::string* error = nullptr);
    static SharedMemory from_fd(int fd, size_t size_bytes, bool read_only, std::string* error = nullptr);

    void reset();

    bool valid() const { return data_ != nullptr && fd_ >= 0; }
    int fd() const { return fd_; }
    uint8_t* data() { return data_; }
    const uint8_t* data() const { return data_; }
    size_t size() const { return size_; }

private:
    int fd_ = -1;
    uint8_t* data_ = nullptr;
    size_t size_ = 0;
};

// Dynamic library loader (Linux: dlopen/dlsym/dlclose).
class DynamicLibrary {
public:
    DynamicLibrary() = default;
    ~DynamicLibrary();

    DynamicLibrary(const DynamicLibrary&) = delete;
    DynamicLibrary& operator=(const DynamicLibrary&) = delete;
    DynamicLibrary(DynamicLibrary&& other) noexcept;
    DynamicLibrary& operator=(DynamicLibrary&& other) noexcept;

    bool open(const std::filesystem::path& path,
              bool global_symbols,
              std::string* error = nullptr,
              bool pin_in_memory = false);
    void* symbol(const char* name, std::string* error = nullptr) const;
    void close();

    bool is_open() const { return handle_ != nullptr; }

private:
    void* handle_ = nullptr;
};

// Framework/testing clock supporting Realtime and Controlled modes.
// Does NOT override process-wide clock_gettime() needed by ART GC/watchdogs.
class RuntimeClock {
public:
    explicit RuntimeClock(artlet_clock_mode_t mode = ARTLET_CLOCK_REALTIME);

    artlet_clock_mode_t mode() const { return mode_; }
    int64_t monotonic_ns() const;
    int64_t uptime_ms() const;
    int64_t wall_time_ms() const;

    // Re-initializes clock mode and epoch cleanly (for backend restarts).
    void reset(artlet_clock_mode_t mode);

    // Only advances time when mode == ARTLET_CLOCK_CONTROLLED.
    void advance_ns(int64_t delta_ns);

private:
    artlet_clock_mode_t mode_;
    int64_t boot_monotonic_ns_;
    std::atomic<int64_t> controlled_ns_;
    std::atomic<int64_t> controlled_wall_ms_;
};

int64_t host_monotonic_ns();
int64_t host_wall_time_ms();

}  // namespace artlet::pal
