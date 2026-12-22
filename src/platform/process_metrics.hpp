#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace artlet::metrics {

// KiB, in Android Debug.MEMINFO_* order.
struct Memory {
    std::array<int64_t, 29> kb{};
    std::string proc_text() const;
};

struct Resident {
    int64_t size{}, rss{}, file{}, anon{}, shmem{}, swap{};
    int64_t pss{}, private_dirty{}, private_clean{}, shared_dirty{}, shared_clean{}, swap_pss{};
    int64_t footprint{};
    bool has_swap_pss{};
};

struct ProcessUsage {
    uint64_t cpu_time_ns = 0;   // Cumulative user + system CPU time of current process.
    uint32_t thread_count = 0;  // Live OS thread count in current process.
};

// Only the current Artlet process is visible, never an arbitrary host PID.
Memory memory();
Resident resident(bool detailed = false);
ProcessUsage process_usage();
std::vector<int> open_descriptors();

}  // namespace artlet::metrics
