#pragma once

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <time.h>

namespace artlet::startup {

// The CLI, ART (NativeBridge.nativeMonotonicNs) and the benchmark use the
// same host clock. The simulated Android clock may be frozen during launch.
inline bool enabled() {
    static const bool active = [] {
        const char* value = std::getenv("ARTLET_TRACE_STARTUP");
        return value && std::strcmp(value, "1") == 0;
    }();
    return active;
}

inline void mark(const char* phase, uint64_t id = 0) {
    if (!enabled()) return;
    timespec now{};
    if (::clock_gettime(CLOCK_MONOTONIC, &now) != 0) return;
    const auto ns = static_cast<long long>(now.tv_sec) * 1000000000LL + now.tv_nsec;
    std::fprintf(stderr, "[Artlet][STARTUP] %lld %s %llu\n", ns, phase,
                 static_cast<unsigned long long>(id));
}

// NativeBridge and the UI live in separate DSOs. Keep their optional
// translation counters in the shared graphics library. Snapshots count only
// completed misses, so a block in flight is included in the next sample.
void dart_snapshot(uintptr_t start, uint64_t size);
void record_block(uintptr_t pc, uint64_t translate_ns, uint64_t publish_ns);
void snapshot(const char* phase);

class First {
public:
    void mark(const char* phase) {
        if (enabled() && !seen_.test_and_set(std::memory_order_relaxed)) {
            startup::mark(phase);
            snapshot(phase);
        }
    }
private:
    std::atomic_flag seen_ = ATOMIC_FLAG_INIT;
};

// Guest loading can overlap or nest. Pair events by a process-local ID rather
// than recording file names, addresses or app-supplied paths.
class Span {
public:
    Span(const char* begin, const char* end) : end_(end) {
        if (!enabled()) return;
        static std::atomic<uint64_t> next{0};
        id_ = next.fetch_add(1, std::memory_order_relaxed) + 1;
        mark(begin, id_);
    }
    ~Span() {
        if (id_) mark(end_, id_);
    }
    Span(const Span&) = delete;
    Span& operator=(const Span&) = delete;

private:
    const char* end_;
    uint64_t id_ = 0;
};

// The first root frame can be a placeholder for a SurfaceView. Follow the
// first child pixel read on the UI thread through root commit and SDL, even
// if a newer root frame supersedes it before presentation.
inline thread_local bool read_child = false;
inline std::atomic<uint64_t> child_commit{0};

inline void committed(uint64_t frame) {
    if (!enabled()) return;
    if (frame == 1) mark("first_commit", frame);
    if (read_child && child_commit.load(std::memory_order_relaxed) == 0) {
        mark("child_commit", frame);
        child_commit.store(frame, std::memory_order_release);
    }
}

inline void presented(uint64_t frame, bool first) {
    if (!enabled() || !frame) return;
    if (first) mark("first_present", frame);
    static bool reported = false;  // Only called on the SDL thread.
    if (reported) return;
    auto child = child_commit.load(std::memory_order_acquire);
    if (child && frame >= child) {
        mark("child_present", frame);
        reported = true;
    }
}

}  // namespace artlet::startup
