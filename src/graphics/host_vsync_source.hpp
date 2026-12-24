#pragma once

#include <memory>
#include <string>

#include "graphics/host_vsync.hpp"

struct SDL_Window;

namespace artlet::gfx {

// Cross-platform host display timing source abstraction.
// Implementations feed DisplayTimingSample updates into HostVsyncEngine without ever calling
// JNI directly from display-link / compositor threads.
class IVsyncSource {
public:
    virtual ~IVsyncSource() = default;

    virtual VsyncSourceKind kind() const = 0;
    virtual std::string name() const = 0;
    virtual bool start() = 0;
    virtual void stop() = 0;
    virtual void on_window_changed(SDL_Window* window) { (void)window; }
};

#if defined(__APPLE__) && defined(ARTLET_ENABLE_SDL)
// Creates a native macOS display-link timing source (NSView/CADisplayLink on macOS 14+,
// falling back to CVDisplayLink on older versions) bound to the given SDL3 Cocoa window.
std::unique_ptr<IVsyncSource> create_darwin_display_link_source(SDL_Window* window);
#endif

#if defined(__linux__) && defined(ARTLET_ENABLE_SDL)
// Use kernel vblank timestamps when available. Otherwise keep the nominal
// display-rate timer. SDL_RenderPresent can return as soon as a frame is queued.
// Locking the timer to that timestamp feeds draw time back into the next pulse.
std::unique_ptr<IVsyncSource> create_linux_display_vsync_source(SDL_Window* window);
#endif

}  // namespace artlet::gfx
