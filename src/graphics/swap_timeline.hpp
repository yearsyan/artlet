#pragma once

#include <cstdint>

namespace artlet::gfx {

// All times are CLOCK_MONOTONIC nanoseconds. The most recent *delivered*
// pulse is shared by all producers. Each EGL window keeps its own release slot.
struct SwapTimeline {
    int64_t pulse_ns = 0;
    int64_t period_ns = 16'666'667;

    int64_t target(int64_t previous, int interval) const {
        return previous && interval > 0 ? previous + period_ns * interval : 0;
    }

    bool reached(int64_t deadline) const {
        // Round to the closest slot. The rational VSync grid can differ from
        // its rounded interval, and DisplayLink may correct the phase.
        return pulse_ns > 0 && pulse_ns >= deadline - period_ns / 2;
    }

    int64_t release(int64_t deadline, int64_t now) const {
        if (reached(deadline) && now - pulse_ns < period_ns) return pulse_ns;
        // Without a Looper pulse keep the absolute cadence, including after
        // a late wake. Drop the backlog after a stall instead of bursting.
        if (deadline > 0 && now - deadline < period_ns) return deadline;
        return now;
    }
};

}  // namespace artlet::gfx
