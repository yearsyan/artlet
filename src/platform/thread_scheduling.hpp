#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace artlet::threads {

// Shared by android.os.Process, libc and guest syscalls. Zero TID means self.
// Return errors separately because -1 is a valid nice value.
int get_thread_nice(int tid, int& nice);
int set_thread_nice(int tid, int nice);
int set_thread_name(int tid, const char* name);
int get_thread_name(int tid, std::string& name);
unsigned cpu_count();
using CpuMask = std::vector<uint64_t>;
int get_affinity(int tid, CpuMask& mask);
int set_affinity(int tid, const void* bytes, size_t size);
int current_cpu();
int scheduler(int tid, int& policy);
int set_scheduler(int tid, int policy, int priority);
int priority_limit(int policy, bool maximum);  // Returns -EINVAL for unknown policies.

namespace detail {
int resolve(int& tid, bool& self);
bool live_thread(int tid);
#ifdef __APPLE__
void update_self_qos(int nice);
#endif
}  // namespace detail

}  // namespace artlet::threads
