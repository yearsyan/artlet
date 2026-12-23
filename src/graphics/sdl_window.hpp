#pragma once

#include <cstdint>
#include <functional>
#include <string>

#include "graphics/debug_overlay.hpp"
#include "runtime/backend.hpp"

struct SDL_Window;
struct SDL_Renderer;

namespace artlet::gfx {

struct SdlWindowOptions {
    std::string title = "Artlet";
    uint32_t display_width = runtime::kDefaultDisplayWidth;
    uint32_t display_height = runtime::kDefaultDisplayHeight;
    uint32_t display_dpi = runtime::kDefaultDisplayDpi;
    bool freeform = true;
    bool gpu_allowed = true;
    DebugOverlayMode debug_info = DebugOverlayMode::Off;
    uint64_t memory_limit_bytes = 0;
    std::string guest_backend;
};

// Owned by the CLI thread. On Linux the window can be prepared while ART
// starts, but stays hidden until the backend and its control socket are ready.
class SdlWindow {
public:
    explicit SdlWindow(const SdlWindowOptions& opts) : options(opts) {}
    ~SdlWindow();
    SdlWindow(const SdlWindow&) = delete;
    SdlWindow& operator=(const SdlWindow&) = delete;

    bool prepare(bool hidden, std::string* error);
    bool supports_window_icon() const;
    bool run(runtime::IRuntimeBackend& backend,
             const std::function<bool()>& should_stop, std::string* error);

private:
    const SdlWindowOptions options;
    SDL_Window* window = nullptr;
    SDL_Renderer* renderer = nullptr;
    bool video_ready = false;
    bool prepared_hidden = false;
    int initial_win_w = 0;
    int initial_win_h = 0;
    double base_px_per_pt = 1.0;
};

}  // namespace artlet::gfx
