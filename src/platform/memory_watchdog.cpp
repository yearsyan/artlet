#include "platform/memory_watchdog.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <unistd.h>

#include "platform/process_metrics.hpp"

namespace artlet::platform {
namespace {

constexpr uint64_t kMiB = 1024ull * 1024ull;
constexpr uint64_t kGiB = 1024ull * kMiB;
constexpr uint64_t kDefaultMinLimitBytes = 1ull * kGiB;
constexpr uint64_t kDefaultMaxLimitBytes = 4ull * kGiB;
constexpr int32_t kTrimMemoryRunningCritical = 15;
constexpr auto kTrimCooldown = std::chrono::seconds(5);

void write_stderr_raw(const char* data, size_t len) {
    if (!data || len == 0) return;
    [[maybe_unused]] auto ignored = ::write(STDERR_FILENO, data, len);
}

uint64_t to_mib(uint64_t bytes) {
    return bytes / kMiB;
}

uint64_t kib_to_bytes(int64_t kib) {
    if (kib <= 0) return 0;
    const uint64_t u = static_cast<uint64_t>(kib);
    if (u > std::numeric_limits<uint64_t>::max() / 1024ull) {
        return std::numeric_limits<uint64_t>::max();
    }
    return u * 1024ull;
}

}  // namespace

uint64_t default_memory_limit_bytes() {
    const uint64_t host_bytes = kib_to_bytes(metrics::memory().kb[0]);
    if (host_bytes == 0) return kDefaultMaxLimitBytes;
    if (host_bytes < kDefaultMinLimitBytes) {
        return std::max<uint64_t>(64ull * kMiB, (host_bytes / 4ull) * 3ull);
    }
    return std::clamp<uint64_t>(host_bytes / 2ull, kDefaultMinLimitBytes, kDefaultMaxLimitBytes);
}

MemoryWatchdog::~MemoryWatchdog() {
    stop();
}

void MemoryWatchdog::start(uint64_t limit_bytes,
                           TrimCallback on_trim,
                           std::chrono::milliseconds poll_interval) {
    stop();
    if (limit_bytes == 0) return;

    poll_interval_ = std::max(std::chrono::milliseconds(50), poll_interval);
    limit_bytes_.store(limit_bytes, std::memory_order_release);
    {
        std::lock_guard lock(trim_mu_);
        trim_cb_ = std::move(on_trim);
        trim_stop_ = false;
        trim_pending_ = false;
        trim_level_ = 0;
    }
    {
        std::lock_guard lock(mu_);
        stop_requested_ = false;
    }
    running_.store(true, std::memory_order_release);
    watch_thread_ = std::thread([this] { watchdog_loop(); });
}

void MemoryWatchdog::disarm_trim() {
    {
        std::lock_guard lock(trim_mu_);
        trim_cb_ = {};
        trim_stop_ = true;
        trim_pending_ = false;
    }
    trim_cv_.notify_all();
}

void MemoryWatchdog::stop() {
    disarm_trim();
    std::thread worker;
    {
        std::lock_guard lock(trim_mu_);
        worker = std::move(trim_thread_);
    }
    if (worker.joinable()) {
        worker.join();
    }
    std::thread watcher;
    {
        std::lock_guard lock(mu_);
        stop_requested_ = true;
        watcher = std::move(watch_thread_);
    }
    cv_.notify_all();
    if (watcher.joinable()) {
        watcher.join();
    }
    running_.store(false, std::memory_order_release);
    limit_bytes_.store(0, std::memory_order_release);
}

bool MemoryWatchdog::request_trim(int32_t level) {
    {
        std::lock_guard lock(trim_mu_);
        if (trim_stop_ || !trim_cb_) return false;
        if (!trim_thread_.joinable()) {
            try {
                trim_thread_ = std::thread([this] { trim_loop(); });
            } catch (...) {
                return false;
            }
        }
        trim_level_ = level;
        trim_pending_ = true;
    }
    trim_cv_.notify_one();
    return true;
}

void MemoryWatchdog::trim_loop() {
    for (;;) {
        TrimCallback cb;
        int32_t level = 0;
        {
            std::unique_lock lock(trim_mu_);
            trim_cv_.wait(lock, [this] { return trim_stop_ || trim_pending_; });
            if (trim_stop_) return;
            trim_pending_ = false;
            level = trim_level_;
            cb = trim_cb_;
        }
        if (cb) {
            cb(level);
        }
    }
}

void MemoryWatchdog::watchdog_loop() {
    const uint64_t limit = limit_bytes_.load(std::memory_order_acquire);
    const uint64_t soft_limit = (limit / 5ull) * 4ull;
    // A large GPU working set can stay above the threshold indefinitely.
    // Notify on entry and significant growth, then rearm below 75%.
    const uint64_t step = std::max<uint64_t>(limit / 20, 1);
    const uint64_t burst_limit =
        (limit <= std::numeric_limits<uint64_t>::max() - limit / 4ull)
            ? (limit + limit / 4ull)
            : std::numeric_limits<uint64_t>::max();

    unsigned consecutive_hard_hits = 0;
    uint64_t last_trim_bytes = 0;
    auto last_trim = std::chrono::steady_clock::time_point{};

    for (;;) {
        {
            std::unique_lock lock(mu_);
            if (cv_.wait_for(lock, poll_interval_, [this] { return stop_requested_; })) {
                return;
            }
        }

        const auto res = metrics::resident(/*detailed=*/false);
        const uint64_t footprint_bytes = kib_to_bytes(res.footprint > 0 ? res.footprint : res.rss);
        const uint64_t rss_bytes = kib_to_bytes(res.rss);
        const uint64_t swap_bytes = kib_to_bytes(res.swap);

        if (footprint_bytes >= limit) {
            ++consecutive_hard_hits;
            if (footprint_bytes >= burst_limit || consecutive_hard_hits >= 2) {
                char msg[320];
                const int n = std::snprintf(
                    msg, sizeof(msg),
                    "[Artlet][OOM] Process memory limit exceeded "
                    "(footprint=%llu MiB, rss=%llu MiB, swap=%llu MiB, limit=%llu MiB). "
                    "Terminating process (exit 137). Pass --max-memory <size|off> to adjust.\n",
                    static_cast<unsigned long long>(to_mib(footprint_bytes)),
                    static_cast<unsigned long long>(to_mib(rss_bytes)),
                    static_cast<unsigned long long>(to_mib(swap_bytes)),
                    static_cast<unsigned long long>(to_mib(limit)));
                if (n > 0) {
                    write_stderr_raw(msg, std::min<size_t>(static_cast<size_t>(n), sizeof(msg) - 1));
                }
                std::_Exit(137);
            }
        } else {
            consecutive_hard_hits = 0;
        }

        if (footprint_bytes < soft_limit) {
            if (footprint_bytes && soft_limit - footprint_bytes > step) last_trim_bytes = 0;
            continue;
        }
        if (last_trim_bytes && (footprint_bytes <= last_trim_bytes ||
                                footprint_bytes - last_trim_bytes < step)) continue;
        const auto now = std::chrono::steady_clock::now();
        if (last_trim != std::chrono::steady_clock::time_point{} && now - last_trim < kTrimCooldown)
            continue;
        if (!request_trim(kTrimMemoryRunningCritical)) continue;
        last_trim = now;
        last_trim_bytes = footprint_bytes;
        char msg[256];
        const int n = std::snprintf(
            msg, sizeof(msg),
            "[Artlet][Memory] Soft memory threshold reached "
            "(footprint=%llu MiB, rss=%llu MiB, limit=%llu MiB); "
            "dispatching trimMemory/lowMemory.\n",
            static_cast<unsigned long long>(to_mib(footprint_bytes)),
            static_cast<unsigned long long>(to_mib(rss_bytes)),
            static_cast<unsigned long long>(to_mib(limit)));
        if (n > 0) {
            write_stderr_raw(msg,
                             std::min<size_t>(static_cast<size_t>(n), sizeof(msg) - 1));
        }
    }
}

}  // namespace artlet::platform
