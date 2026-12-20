#include "platform/startup_trace.hpp"

#include <mutex>

namespace artlet::startup {
namespace {
std::mutex lock;
uint64_t blocks = 0;
uint64_t translate_ns = 0;
uint64_t publish_ns = 0;
uintptr_t snapshot_start = 0;
uint64_t snapshot_size = 0;
uint64_t dart_blocks = 0;
uint64_t dart_ns = 0;
}  // namespace

void dart_snapshot(uintptr_t start, uint64_t size) {
    std::lock_guard guard(lock);
    if (snapshot_start || !start) return;
    snapshot_start = start;
    snapshot_size = size;
    mark("dart_snapshot_resolved");
}

void record_block(uintptr_t pc, uint64_t translate, uint64_t publish) {
    std::lock_guard guard(lock);
    // Check membership without dereferencing the symbol or trusting its size
    // for any memory operation. Only count the first resolved isolate image.
    if (pc >= snapshot_start && pc - snapshot_start < snapshot_size) {
        if (!dart_blocks) mark("dart_first_block");
        ++dart_blocks;
        dart_ns += translate;
    }
    ++blocks;
    translate_ns += translate;
    publish_ns += publish;
}

void snapshot(const char* phase) {
    if (!enabled()) return;
    std::lock_guard guard(lock);
    if (!blocks) return;
    std::fprintf(stderr, "[Artlet][STARTUP_REWRITER] %s %llu %llu %llu %llu %llu\n", phase,
                 static_cast<unsigned long long>(blocks),
                 static_cast<unsigned long long>(translate_ns),
                 static_cast<unsigned long long>(publish_ns),
                 static_cast<unsigned long long>(dart_blocks),
                 static_cast<unsigned long long>(dart_ns));
}

}  // namespace artlet::startup
