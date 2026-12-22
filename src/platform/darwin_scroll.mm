#include "platform/darwin_scroll.hpp"

#import <Cocoa/Cocoa.h>
#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>

#include "platform/pal.hpp"

namespace artlet::pal {

struct DarwinScrollMonitor::State {
    id monitor = nil;
    SDL_WindowID window_id;
    SDL_EventType event_type;
    NSPoint anchor{};
    NSPoint velocity{};
    double last_sample = 0;
    int64_t last_tick = 0;
    int64_t next_tick = 0;
    bool tracking = false;

    void cancel() {
        tracking = false;
        velocity = {};
        last_sample = 0;
        next_tick = 0;
    }

    // Use the SDL queue to retain ordering with button, key and resize events.
    // A private event type distinguishes points from fractional wheel ticks.
    bool send(double dx, double dy) const {
        if (dx == 0 && dy == 0) return true;
        SDL_Event out{};
        out.wheel.type = event_type;
        out.wheel.windowID = window_id;
        out.wheel.mouse_x = anchor.x;
        out.wheel.mouse_y = anchor.y;
        out.wheel.x = dx;
        out.wheel.y = dy;
        return SDL_PushEvent(&out);
    }

    void sample(double x, double y, double time) {
        const double dt = time - last_sample;
        if (dt > 0.080 || dt <= 0 || x * velocity.x + y * velocity.y < 0) {
            velocity = {};
        } else {
            // Smooth the last few samples in points/s, independently of polling rate.
            const double alpha = 1.0 - std::exp(-dt / 0.030);
            velocity.x += alpha * (x / dt - velocity.x);
            velocity.y += alpha * (y / dt - velocity.y);
        }
        last_sample = time;
    }

    bool scroll(NSEvent* event, NSView* view) {
        if (!event.hasPreciseScrollingDeltas || (event.modifierFlags & NSEventModifierFlagControl)) {
            cancel();
            return false;
        }
        const double dx = -event.scrollingDeltaX, dy = event.scrollingDeltaY;
        if (event.momentumPhase != NSEventPhaseNone) {
            // AppKit owns this tail. Never add the fallback velocity on top.
            next_tick = 0;
            constexpr double momentum_gain = 1.25;
            const bool delivered = !tracking || send(dx * momentum_gain, dy * momentum_gain);
            if (event.momentumPhase & (NSEventPhaseEnded | NSEventPhaseCancelled)) cancel();
            return delivered;
        }

        next_tick = 0;
        if (event.phase & (NSEventPhaseBegan | NSEventPhaseMayBegin)) cancel();
        if (event.phase & NSEventPhaseCancelled) {
            cancel();
            return true;
        }
        NSPoint point = [view convertPoint:event.locationInWindow fromView:nil];
        if (!NSPointInRect(point, view.bounds)) {
            cancel();
            return false;
        }
        if (!view.isFlipped) point.y = NSHeight(view.bounds) - point.y;
        anchor = point;
        tracking = true;
        if (dx != 0 || dy != 0) sample(dx, dy, event.timestamp);

        // Some devices report a gesture end but supply no momentum events.
        // Leave a short handoff window for AppKit. A slow release or a pause
        // before lifting the fingers should stop precisely where the user left it.
        if ((event.phase & NSEventPhaseEnded) && event.timestamp - last_sample < 0.055) {
            const double speed = std::hypot(velocity.x, velocity.y);
            if (speed > 150) {
                const double gain = std::min(1.0, 5000.0 / speed);
                velocity.x *= gain;
                velocity.y *= gain;
                last_tick = host_monotonic_ns();
                next_tick = last_tick + 18'000'000;
            }
        }
        return send(dx, dy);
    }
};

DarwinScrollMonitor::DarwinScrollMonitor(SDL_Window* window, uint32_t precise_event) {
    if (!window || !precise_event) return;
    NSWindow* native = (__bridge NSWindow*)SDL_GetPointerProperty(
        SDL_GetWindowProperties(window), SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, nullptr);
    if (!native) return;

    state_ = std::make_unique<State>();
    State* state = state_.get();
    state->window_id = SDL_GetWindowID(window);
    state->event_type = static_cast<SDL_EventType>(precise_event);
    state->monitor = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskScrollWheel
        handler:^NSEvent*(NSEvent* event) {
            if (event.window != native || native.attachedSheet) return event;
            return state->scroll(event, native.contentView) ? nil : event;
        }];
}

DarwinScrollMonitor::~DarwinScrollMonitor() {
    if (state_ && state_->monitor) [NSEvent removeMonitor:state_->monitor];
}

void DarwinScrollMonitor::cancel() {
    if (state_) state_->cancel();
}

bool DarwinScrollMonitor::has_pending_fling() const {
    return state_ && state_->next_tick;
}

int DarwinScrollMonitor::limit_wait_ms(int timeout_ms) const {
    if (!has_pending_fling()) return timeout_ms;
    auto ms = (state_->next_tick - host_monotonic_ns() + 999'999) / 1'000'000;
    return std::clamp(static_cast<int>(ms), 0, timeout_ms);
}

void DarwinScrollMonitor::pump(int64_t frame_interval_ns) {
    if (!has_pending_fling()) return;
    State& s = *state_;
    const int64_t now = host_monotonic_ns();
    if (now < s.next_tick) return;
    const double dt = (now - s.last_tick) * 1e-9;
    if (dt > 0.1 || std::hypot(s.velocity.x, s.velocity.y) < 12) {
        s.cancel();
        return;
    }
    // Integrate exponential decay over elapsed time so 60 and 120 Hz travel
    // the same distance. No timer or redraw is requested while idle.
    constexpr double tau = 0.27;
    const double decay = std::exp(-dt / tau);
    s.send(s.velocity.x * tau * (1 - decay), s.velocity.y * tau * (1 - decay));
    s.velocity.x *= decay;
    s.velocity.y *= decay;
    s.last_tick = now;
    s.next_tick += frame_interval_ns;
    if (s.next_tick <= now) s.next_tick = now + frame_interval_ns;
}

}  // namespace artlet::pal
