#pragma once

#include <cstdint>
#include <memory>

struct SDL_Window;

namespace artlet::pal {

// Keeps precise Cocoa scrolling in window points. Discrete wheels stay with SDL.
// All operations run on the thread that owns the SDL window.
class DarwinScrollMonitor {
public:
    DarwinScrollMonitor(SDL_Window* window, uint32_t precise_event);
    ~DarwinScrollMonitor();

    void cancel();
    bool has_pending_fling() const;
    int limit_wait_ms(int timeout_ms) const;
    void pump(int64_t frame_interval_ns);

private:
    struct State;
    std::unique_ptr<State> state_;
};

}  // namespace artlet::pal
