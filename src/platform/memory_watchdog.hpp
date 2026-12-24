#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>

namespace artlet::platform {

// Computes the default process memory hard limit in bytes:
// clamp(host_ram / 2, 1 GiB, 4 GiB), or 75% of host_ram on hosts under 1 GiB.
uint64_t default_memory_limit_bytes();

// Process-level memory watchdog (user-space OOM killer).
// Polls process physical memory footprint (macOS phys_footprint, Linux VmRSS + VmSwap).
// At 80% of the configured limit, dispatches an Android trim/low-memory callback on a
// separate worker thread so the watchdog never blocks on ART/JNI locks.
// Repeats only after footprint grows by another 5% of the limit or recovers
// below 75% and crosses the threshold again.
// At 100% sustained (or >=125% immediately), writes diagnostics to stderr and terminates
// the process with exit code 137.
class MemoryWatchdog {
public:
    using TrimCallback = std::function<void(int32_t level)>;

    MemoryWatchdog() = default;
    ~MemoryWatchdog();

    MemoryWatchdog(const MemoryWatchdog&) = delete;
    MemoryWatchdog& operator=(const MemoryWatchdog&) = delete;

    // limit_bytes == 0 disables the watchdog.
    void start(uint64_t limit_bytes,
               TrimCallback on_trim = {},
               std::chrono::milliseconds poll_interval = std::chrono::milliseconds(500));

    // Prevents further trim callbacks before ART teardown begins without blocking
    // shutdown if an in-flight JNI trim call is stalled; stop() joins the worker.
    void disarm_trim();

    void stop();

    uint64_t limit_bytes() const { return limit_bytes_.load(std::memory_order_acquire); }
    bool active() const { return running_.load(std::memory_order_acquire); }

private:
    void watchdog_loop();
    void trim_loop();
    bool request_trim(int32_t level);

    std::atomic<uint64_t> limit_bytes_{0};
    std::atomic<bool> running_{false};
    std::chrono::milliseconds poll_interval_{500};

    std::mutex mu_;
    std::condition_variable cv_;
    bool stop_requested_ = false;
    std::thread watch_thread_;

    std::mutex trim_mu_;
    std::condition_variable trim_cv_;
    TrimCallback trim_cb_;
    bool trim_stop_ = false;
    bool trim_pending_ = false;
    int32_t trim_level_ = 0;
    std::thread trim_thread_;
};

}  // namespace artlet::platform
