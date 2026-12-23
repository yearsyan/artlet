#include "platform/startup_trace.hpp"
#include "graphics/sdl_window.hpp"
#if defined(__APPLE__)
#include "graphics/metal_presenter.hpp"
#include "platform/darwin_scroll.hpp"
#elif defined(__linux__)
#include "graphics/gl_presenter.hpp"
#endif

#include <SDL3/SDL.h>

#include "graphics/debug_overlay.hpp"
#include "graphics/file_dialog.hpp"
#include "graphics/frame_commit_hub.hpp"
#include "graphics/frame_telemetry.hpp"
#include "graphics/graphics_policy.hpp"
#include "graphics/host_vsync.hpp"
#include "graphics/host_vsync_source.hpp"
#include "graphics/resize_transition.hpp"
#include "platform/pal.hpp"
#include "platform/process_metrics.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace artlet::gfx {

#if defined(ARTLET_SDL_TEST_DRIVER)
bool poll_window_driver(SDL_Window*, SDL_Renderer*);
void capture_window_frame(SDL_Renderer*, SDL_Surface* direct = nullptr);
#endif

namespace {

struct InputCmd {
    enum class Kind {
        TouchDown,
        TouchMove,
        TouchUp,
        TouchCancel,
        MultiTouchDown,
        MultiTouchMove,
        MultiTouchUp,
        MultiTouchCancel,
        HoverMove,
        HoverExit,
        Scroll,
        MouseButton,
        Pinch,
        Swipe,
        KeyEvent,
        Text,
        TextComposition,
        ClipboardSync,
        ResizeDisplay,
    };

    Kind kind = Kind::KeyEvent;
    int32_t x1 = 0;
    int32_t y1 = 0;
    int32_t x2 = 0;
    int32_t y2 = 0;
    int32_t aux = 0;   // keycode, androidButton, action, duration_ms, or cursor_start
    int32_t aux2 = 0;  // action (KeyAction/MouseButtonAction), repeat_count, or selection_len
    int32_t aux3 = 0;  // buttonState or repeat_count
    int32_t meta = 0;  // Android KeyEvent.META_* bitmask
    float f1 = 0.0f;   // hScroll or scaleDelta
    float f2 = 0.0f;   // vScroll
    int64_t received_ns = 0;
    std::string text;
};

// Dedicated single-thread input dispatcher so JNI/Looper work never stalls SDL window
// rendering or close-button responsiveness. Coalesces high-frequency pointer/scroll/IME streams.
class AsyncInputDispatcher {
public:
    explicit AsyncInputDispatcher(runtime::IRuntimeBackend& backend)
        : backend_(backend), worker_(&AsyncInputDispatcher::run, this) {}

    ~AsyncInputDispatcher() {
        stop();
    }

    void enqueue(InputCmd cmd) {
        std::lock_guard<std::mutex> lock(mu_);
        if (stopping_) return;
        if (!queue_.empty()) {
            auto& back = queue_.back();
            if (cmd.kind == InputCmd::Kind::TouchMove && back.kind == InputCmd::Kind::TouchMove) {
                back.x1 = cmd.x1;
                back.y1 = cmd.y1;
                back.received_ns = cmd.received_ns;
                return;
            }
            if (cmd.kind == InputCmd::Kind::MultiTouchMove && back.kind == InputCmd::Kind::MultiTouchMove) {
                back.x1 = cmd.x1;
                back.y1 = cmd.y1;
                back.x2 = cmd.x2;
                back.y2 = cmd.y2;
                back.meta = cmd.meta;
                back.received_ns = cmd.received_ns;
                return;
            }
            if (cmd.kind == InputCmd::Kind::HoverMove && back.kind == InputCmd::Kind::HoverMove) {
                back.x1 = cmd.x1;
                back.y1 = cmd.y1;
                back.aux3 = cmd.aux3;
                back.meta = cmd.meta;
                return;
            }
            if (cmd.kind == InputCmd::Kind::Scroll && back.kind == InputCmd::Kind::Scroll &&
                back.x1 == cmd.x1 && back.y1 == cmd.y1 && back.meta == cmd.meta) {
                back.f1 += cmd.f1;
                back.f2 += cmd.f2;
                back.received_ns = cmd.received_ns;
                return;
            }
            if (cmd.kind == InputCmd::Kind::Pinch && back.kind == InputCmd::Kind::Pinch) {
                back.x1 = cmd.x1;
                back.y1 = cmd.y1;
                back.f1 += cmd.f1;
                back.meta = cmd.meta;
                back.received_ns = cmd.received_ns;
                return;
            }
            if (cmd.kind == InputCmd::Kind::Swipe && back.kind == InputCmd::Kind::Swipe) {
                back = std::move(cmd);
                return;
            }
            if (cmd.kind == InputCmd::Kind::TextComposition &&
                back.kind == InputCmd::Kind::TextComposition) {
                back = std::move(cmd);
                return;
            }
            if (cmd.kind == InputCmd::Kind::ClipboardSync &&
                back.kind == InputCmd::Kind::ClipboardSync) {
                back.text = std::move(cmd.text);
                return;
            }
            if (cmd.kind == InputCmd::Kind::ResizeDisplay &&
                back.kind == InputCmd::Kind::ResizeDisplay) {
                back.x1 = cmd.x1;
                back.y1 = cmd.y1;
                back.aux = cmd.aux;
                return;
            }
        }
        const bool droppable = (cmd.kind == InputCmd::Kind::TouchMove ||
                                cmd.kind == InputCmd::Kind::MultiTouchMove ||
                                cmd.kind == InputCmd::Kind::HoverMove);
        if (queue_.size() >= 64 && droppable) {
            return;
        }
        queue_.push_back(std::move(cmd));
        cv_.notify_one();
    }

    void stop() {
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (stopping_) return;
            stopping_ = true;
            queue_.clear();
        }
        cv_.notify_all();
        if (worker_.joinable()) {
            worker_.join();
        }
    }

private:
    void run() {
        while (true) {
            InputCmd cmd;
            {
                std::unique_lock<std::mutex> lock(mu_);
                cv_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
                if (stopping_) break;
                cmd = std::move(queue_.front());
                queue_.pop_front();
            }
            uint64_t seq = 0;
            std::string err;
            switch (cmd.kind) {
                case InputCmd::Kind::TouchDown:
                    backend_.touch_interactive(
                        runtime::TouchAction::Down, cmd.x1, cmd.y1, cmd.received_ns, &seq, &err);
                    break;
                case InputCmd::Kind::TouchMove:
                    backend_.touch_interactive(
                        runtime::TouchAction::Move, cmd.x1, cmd.y1, cmd.received_ns, &seq, &err);
                    break;
                case InputCmd::Kind::TouchUp:
                    backend_.touch_interactive(
                        runtime::TouchAction::Up, cmd.x1, cmd.y1, cmd.received_ns, &seq, &err);
                    break;
                case InputCmd::Kind::TouchCancel:
                    backend_.touch_interactive(
                        runtime::TouchAction::Cancel, 0, 0, cmd.received_ns, &seq, &err);
                    break;
                case InputCmd::Kind::MultiTouchDown:
                    backend_.multi_touch_interactive(
                        runtime::TouchAction::Down, cmd.x1, cmd.y1, cmd.x2, cmd.y2, cmd.meta,
                        cmd.received_ns, &seq, &err);
                    break;
                case InputCmd::Kind::MultiTouchMove:
                    backend_.multi_touch_interactive(
                        runtime::TouchAction::Move, cmd.x1, cmd.y1, cmd.x2, cmd.y2, cmd.meta,
                        cmd.received_ns, &seq, &err);
                    break;
                case InputCmd::Kind::MultiTouchUp:
                    backend_.multi_touch_interactive(
                        runtime::TouchAction::Up, cmd.x1, cmd.y1, cmd.x2, cmd.y2, cmd.meta,
                        cmd.received_ns, &seq, &err);
                    break;
                case InputCmd::Kind::MultiTouchCancel:
                    backend_.multi_touch_interactive(
                        runtime::TouchAction::Cancel, cmd.x1, cmd.y1, cmd.x2, cmd.y2, cmd.meta,
                        cmd.received_ns, &seq, &err);
                    break;
                case InputCmd::Kind::HoverMove:
                    backend_.hover_interactive(
                        runtime::HoverAction::Move, cmd.x1, cmd.y1, cmd.aux3, cmd.meta, &err);
                    break;
                case InputCmd::Kind::HoverExit:
                    backend_.hover_interactive(runtime::HoverAction::Exit, 0, 0, 0, 0, &err);
                    break;
                case InputCmd::Kind::Scroll:
                    backend_.scroll_interactive(
                        cmd.x1, cmd.y1, cmd.f1, cmd.f2, cmd.meta, cmd.received_ns, &seq, &err);
                    break;
                case InputCmd::Kind::MouseButton:
                    backend_.mouse_button_interactive(
                        cmd.aux2 == 0 ? runtime::MouseButtonAction::Press
                                      : runtime::MouseButtonAction::Release,
                        cmd.aux, cmd.x1, cmd.y1, cmd.aux3, cmd.meta, cmd.received_ns, &seq, &err);
                    break;
                case InputCmd::Kind::Pinch:
                    backend_.pinch_interactive(
                        cmd.x1, cmd.y1, cmd.f1, cmd.meta, cmd.received_ns, &seq, &err);
                    break;
                case InputCmd::Kind::Swipe:
                    backend_.swipe_interactive(
                        cmd.x1, cmd.y1, cmd.x2, cmd.y2, cmd.aux, cmd.received_ns, &seq, &err);
                    break;
                case InputCmd::Kind::KeyEvent:
                    backend_.key_event_interactive(
                        cmd.aux2 == 0 ? runtime::KeyAction::Down : runtime::KeyAction::Up,
                        cmd.aux, cmd.meta, cmd.aux3, cmd.received_ns, &seq, &err);
                    break;
                case InputCmd::Kind::Text:
                    backend_.text_interactive(cmd.text, cmd.received_ns, &seq, &err);
                    break;
                case InputCmd::Kind::TextComposition:
                    backend_.text_composition_interactive(
                        cmd.text, cmd.aux, cmd.aux2, cmd.received_ns, &seq, &err);
                    break;
                case InputCmd::Kind::ClipboardSync:
                    backend_.sync_host_clipboard(cmd.text);
                    break;
                case InputCmd::Kind::ResizeDisplay:
                    backend_.resize_display(static_cast<uint32_t>(std::max(240, cmd.x1)),
                                            static_cast<uint32_t>(std::max(240, cmd.y1)),
                                            static_cast<uint32_t>(std::max(0, cmd.aux)),
                                            /*interactive=*/true,
                                            nullptr,
                                            &err);
                    break;
            }
        }
    }

    runtime::IRuntimeBackend& backend_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<InputCmd> queue_;
    bool stopping_ = false;
    std::thread worker_;
};

int32_t map_sdl_key_to_android(SDL_Keycode key) {
    if (key >= SDLK_A && key <= SDLK_Z) {
        return 29 + static_cast<int32_t>(key - SDLK_A);  // KEYCODE_A..Z
    }
    if (key >= SDLK_0 && key <= SDLK_9) {
        return 7 + static_cast<int32_t>(key - SDLK_0);  // KEYCODE_0..9
    }
    if (key >= SDLK_F1 && key <= SDLK_F12) {
        return 131 + static_cast<int32_t>(key - SDLK_F1);  // KEYCODE_F1..F12
    }
    switch (key) {
        case SDLK_ESCAPE: return 4;        // KEYCODE_BACK
        case SDLK_BACKSPACE: return 67;    // KEYCODE_DEL
        case SDLK_RETURN:
        case SDLK_KP_ENTER: return 66;     // KEYCODE_ENTER
        case SDLK_TAB: return 61;          // KEYCODE_TAB
        case SDLK_SPACE: return 62;        // KEYCODE_SPACE
        case SDLK_UP: return 19;           // KEYCODE_DPAD_UP
        case SDLK_DOWN: return 20;         // KEYCODE_DPAD_DOWN
        case SDLK_LEFT: return 21;         // KEYCODE_DPAD_LEFT
        case SDLK_RIGHT: return 22;        // KEYCODE_DPAD_RIGHT
        case SDLK_DELETE: return 112;      // KEYCODE_FORWARD_DEL
        case SDLK_HOME: return 122;        // KEYCODE_MOVE_HOME
        case SDLK_END: return 123;         // KEYCODE_MOVE_END
        case SDLK_PAGEUP: return 92;       // KEYCODE_PAGE_UP
        case SDLK_PAGEDOWN: return 93;     // KEYCODE_PAGE_DOWN
        case SDLK_INSERT: return 124;      // KEYCODE_INSERT
        case SDLK_COMMA: return 55;        // KEYCODE_COMMA
        case SDLK_PERIOD: return 56;       // KEYCODE_PERIOD
        case SDLK_MINUS: return 69;        // KEYCODE_MINUS
        case SDLK_EQUALS: return 70;       // KEYCODE_EQUALS
        case SDLK_LEFTBRACKET: return 71;  // KEYCODE_LEFT_BRACKET
        case SDLK_RIGHTBRACKET: return 72; // KEYCODE_RIGHT_BRACKET
        case SDLK_BACKSLASH: return 73;    // KEYCODE_BACKSLASH
        case SDLK_SEMICOLON: return 74;    // KEYCODE_SEMICOLON
        case SDLK_APOSTROPHE: return 75;   // KEYCODE_APOSTROPHE
        case SDLK_SLASH: return 76;        // KEYCODE_SLASH
        case SDLK_GRAVE: return 68;        // KEYCODE_GRAVE
        case SDLK_LSHIFT: return 59;       // KEYCODE_SHIFT_LEFT
        case SDLK_RSHIFT: return 60;       // KEYCODE_SHIFT_RIGHT
        case SDLK_LCTRL: return 113;       // KEYCODE_CTRL_LEFT
        case SDLK_RCTRL: return 114;       // KEYCODE_CTRL_RIGHT
        case SDLK_LALT: return 57;         // KEYCODE_ALT_LEFT
        case SDLK_RALT: return 58;         // KEYCODE_ALT_RIGHT
        case SDLK_LGUI: return 117;        // KEYCODE_META_LEFT
        case SDLK_RGUI: return 118;        // KEYCODE_META_RIGHT
        case SDLK_CAPSLOCK: return 115;    // KEYCODE_CAPS_LOCK
        case SDLK_KP_0: return 144;        // KEYCODE_NUMPAD_0
        case SDLK_KP_1: return 145;
        case SDLK_KP_2: return 146;
        case SDLK_KP_3: return 147;
        case SDLK_KP_4: return 148;
        case SDLK_KP_5: return 149;
        case SDLK_KP_6: return 150;
        case SDLK_KP_7: return 151;
        case SDLK_KP_8: return 152;
        case SDLK_KP_9: return 153;
        default: return 0;
    }
}

int32_t map_sdl_mod_to_android(SDL_Keymod mod, int32_t android_key = 0) {
    int32_t meta = 0;
    if (mod & SDL_KMOD_LSHIFT) meta |= (0x01 | 0x40);        // META_SHIFT_ON | META_SHIFT_LEFT_ON
    if (mod & SDL_KMOD_RSHIFT) meta |= (0x01 | 0x80);        // META_SHIFT_ON | META_SHIFT_RIGHT_ON
    if (mod & SDL_KMOD_LALT) meta |= (0x02 | 0x10);          // META_ALT_ON | META_ALT_LEFT_ON
    if (mod & SDL_KMOD_RALT) meta |= (0x02 | 0x20);          // META_ALT_ON | META_ALT_RIGHT_ON
    if (mod & SDL_KMOD_LCTRL) meta |= (0x1000 | 0x2000);     // META_CTRL_ON | META_CTRL_LEFT_ON
    if (mod & SDL_KMOD_RCTRL) meta |= (0x1000 | 0x4000);     // META_CTRL_ON | META_CTRL_RIGHT_ON
    if (mod & SDL_KMOD_LGUI) meta |= (0x10000 | 0x20000);    // META_META_ON | META_META_LEFT_ON
    if (mod & SDL_KMOD_RGUI) meta |= (0x10000 | 0x40000);    // META_META_ON | META_META_RIGHT_ON
    if (mod & SDL_KMOD_CAPS) meta |= 0x100000;               // META_CAPS_LOCK_ON
    if (mod & SDL_KMOD_NUM) meta |= 0x200000;                // META_NUM_LOCK_ON
#if defined(__APPLE__)
    // Map Cmd+A/C/V/X/Z to Android META_CTRL_ON so standard macOS edit shortcuts work natively.
    if ((mod & SDL_KMOD_GUI) && (android_key == 29 || android_key == 31 || android_key == 50 ||
                                 android_key == 52 || android_key == 54)) {
        meta |= (0x1000 | 0x2000);
    }
#else
    (void)android_key;
#endif
    return meta;
}

int32_t map_sdl_mouse_state_to_android(SDL_MouseButtonFlags flags) {
    int32_t out = 0;
    if (flags & SDL_BUTTON_LMASK) out |= 1;   // MotionEvent.BUTTON_PRIMARY
    if (flags & SDL_BUTTON_RMASK) out |= 2;   // MotionEvent.BUTTON_SECONDARY
    if (flags & SDL_BUTTON_MMASK) out |= 4;   // MotionEvent.BUTTON_TERTIARY
    if (flags & SDL_BUTTON_X1MASK) out |= 8;  // MotionEvent.BUTTON_BACK
    if (flags & SDL_BUTTON_X2MASK) out |= 16; // MotionEvent.BUTTON_FORWARD
    return out;
}

int32_t map_sdl_button_to_android(Uint8 button) {
    switch (button) {
        case SDL_BUTTON_LEFT: return 1;    // BUTTON_PRIMARY
        case SDL_BUTTON_RIGHT: return 2;   // BUTTON_SECONDARY
        case SDL_BUTTON_MIDDLE: return 4;  // BUTTON_TERTIARY
        case SDL_BUTTON_X1: return 8;      // BUTTON_BACK
        case SDL_BUTTON_X2: return 16;     // BUTTON_FORWARD
        default: return 0;
    }
}

SDL_SystemCursor map_android_pointer_icon_to_sdl(int32_t icon_type) {
    switch (icon_type) {
        case 1002: return SDL_SYSTEM_CURSOR_POINTER;       // TYPE_HAND
        case 1004: return SDL_SYSTEM_CURSOR_WAIT;          // TYPE_WAIT
        case 1007: return SDL_SYSTEM_CURSOR_CROSSHAIR;     // TYPE_CROSSHAIR
        case 1008:
        case 1009: return SDL_SYSTEM_CURSOR_TEXT;          // TYPE_TEXT / TYPE_VERTICAL_TEXT
        case 1012: return SDL_SYSTEM_CURSOR_NOT_ALLOWED;   // TYPE_NO_DROP
        case 1013: return SDL_SYSTEM_CURSOR_MOVE;          // TYPE_ALL_SCROLL
        case 1014: return SDL_SYSTEM_CURSOR_EW_RESIZE;     // TYPE_HORIZONTAL_DOUBLE_ARROW
        case 1015: return SDL_SYSTEM_CURSOR_NS_RESIZE;     // TYPE_VERTICAL_DOUBLE_ARROW
        case 1016: return SDL_SYSTEM_CURSOR_NESW_RESIZE;   // TYPE_TOP_RIGHT_DIAGONAL_DOUBLE_ARROW
        case 1017: return SDL_SYSTEM_CURSOR_NWSE_RESIZE;   // TYPE_TOP_LEFT_DIAGONAL_DOUBLE_ARROW
        case 1020:
        case 1021: return SDL_SYSTEM_CURSOR_POINTER;       // TYPE_GRAB / TYPE_GRABBING
        default: return SDL_SYSTEM_CURSOR_DEFAULT;         // TYPE_ARROW / TYPE_DEFAULT
    }
}

int32_t clamp_coord(float v, uint32_t limit) {
    if (limit == 0) return 0;
    int32_t iv = static_cast<int32_t>(std::lround(v));
    return std::clamp(iv, 0, static_cast<int32_t>(limit) - 1);
}

// Queries SDL3's exact rational display refresh rate (refresh_rate_numerator / denominator)
// for the monitor hosting `window`, falling back to float refresh_rate and safely defaulting
// to 60/1 when unknown or implausible (never clamping 0 Hz to 24 Hz).
DisplayTimingSample query_sdl_display_timing(SDL_Window* window, uint64_t generation) {
    DisplayTimingSample sample;
    sample.generation = generation;
    sample.kind = TimingSampleKind::Nominal;
    sample.refresh_num = 60;
    sample.refresh_den = 1;

    SDL_DisplayID disp = window ? SDL_GetDisplayForWindow(window) : 0;
    if (disp == 0) {
        disp = SDL_GetPrimaryDisplay();
    }
    sample.display_id = static_cast<uint64_t>(disp);
    if (disp == 0) return sample;

    const SDL_DisplayMode* mode = SDL_GetCurrentDisplayMode(disp);
    if (!mode) return sample;

    if (mode->refresh_rate_numerator > 0 && mode->refresh_rate_denominator > 0) {
        const double hz = static_cast<double>(mode->refresh_rate_numerator) /
                          static_cast<double>(mode->refresh_rate_denominator);
        if (std::isfinite(hz) && hz >= 15.0 && hz <= 360.0) {
            sample.refresh_num = static_cast<uint32_t>(mode->refresh_rate_numerator);
            sample.refresh_den = static_cast<uint32_t>(mode->refresh_rate_denominator);
            return sample;
        }
    }
    if (std::isfinite(mode->refresh_rate) && mode->refresh_rate >= 15.0f && mode->refresh_rate <= 360.0f) {
        const double hz = static_cast<double>(mode->refresh_rate);
        const double rounded = std::round(hz);
        if (std::abs(hz - rounded) < 0.01) {
            sample.refresh_num = static_cast<uint32_t>(rounded);
            sample.refresh_den = 1;
        } else {
            sample.refresh_num = static_cast<uint32_t>(std::llround(hz * 1000.0));
            sample.refresh_den = 1000;
        }
    }
    return sample;
}

}  // namespace

SdlWindow::~SdlWindow() {
#if defined(__linux__)
    WindowImage::sdl_display = nullptr;
    DmaBufFrame::set_window_compatible(true);
#endif
    if (renderer) SDL_DestroyRenderer(renderer);
    if (window) SDL_DestroyWindow(window);
    if (video_ready) SDL_QuitSubSystem(SDL_INIT_VIDEO);
}

bool SdlWindow::prepare(bool hidden, std::string* error) {
    artlet::startup::mark("sdl_begin");
    // The CLI owns SIGINT/SIGTERM and runs the Cocoa event loop on its main thread.
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
#if defined(__linux__)
    // A GLX context cannot import EGLImages or coexist with the readback
    // context on the SDL thread. Keep explicit user driver choices intact.
    const auto& policy = GraphicsPolicy::instance();
    const bool share = options.gpu_allowed && policy.dmabuf;
    const bool dma = share && DmaBufFrame::supported();
    const bool prefer_egl = share && (dma || policy.egl_present);
    if (prefer_egl) {
        SDL_SetHintWithPriority(SDL_HINT_VIDEO_FORCE_EGL, "1", SDL_HINT_DEFAULT);
    }
#endif
#if defined(__APPLE__)
    SDL_SetHint(SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, "1");
#endif
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        if (error) *error = std::string("SDL_Init(SDL_INIT_VIDEO) failed: ") + SDL_GetError();
        return false;
    }

    artlet::startup::mark("video_ready");
    video_ready = true;
    prepared_hidden = hidden;
    uint32_t fb_w = options.display_width > 0 ? options.display_width : runtime::kDefaultDisplayWidth;
    uint32_t fb_h = options.display_height > 0 ? options.display_height : runtime::kDefaultDisplayHeight;

    // Fit portrait phone framebuffers comfortably on standard desktop displays while preserving aspect ratio.
    double max_h = 840.0;
    double max_w = 1200.0;
    SDL_Rect usable;
    if (SDL_GetDisplayUsableBounds(SDL_GetPrimaryDisplay(), &usable)) {
        max_h = std::min(max_h, std::max(240.0, usable.h - 56.0));
        max_w = std::min(max_w, std::max(240.0, usable.w - 32.0));
    }
    double scale = 1.0;
    if (fb_h > max_h) {
        scale = std::min(scale, max_h / static_cast<double>(fb_h));
    }
    if (fb_w > max_w) {
        scale = std::min(scale, max_w / static_cast<double>(fb_w));
    }
    int win_w = std::max(240, static_cast<int>(std::lround(fb_w * scale)));
    int win_h = std::max(240, static_cast<int>(std::lround(fb_h * scale)));
    base_px_per_pt = (scale > 0.0) ? (1.0 / scale) : 1.0;
    initial_win_w = win_w;
    initial_win_h = win_h;
    SDL_WindowFlags flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    if (hidden) flags |= SDL_WINDOW_HIDDEN;
    window = SDL_CreateWindow(options.title.c_str(), win_w, win_h, flags);
    if (!window) {
        if (error) *error = std::string("SDL_CreateWindow failed: ") + SDL_GetError();
        return false;
    }
    if (options.freeform) {
        const int min_win_pt = std::max(180, static_cast<int>(std::ceil(240.0 / base_px_per_pt)));
        SDL_SetWindowMinimumSize(window, min_win_pt, min_win_pt);
    }

    artlet::startup::mark("window_ready");
#if defined(__linux__)
    if (prefer_egl && !SDL_GetHint(SDL_HINT_RENDER_DRIVER)) {
        renderer = SDL_CreateRenderer(window, "opengles2");
    }
#endif
    if (!renderer) renderer = SDL_CreateRenderer(window, nullptr);
    if (!renderer) {
        if (error) *error = std::string("SDL_CreateRenderer failed: ") + SDL_GetError();
        return false;
    }

    artlet::startup::mark("sdl_renderer_ready");
#if defined(__linux__)
    const bool egl_renderer = prefer_egl && renderer &&
            SDL_strcmp(SDL_GetRendererName(renderer), "opengles2") == 0 &&
            SDL_EGL_GetCurrentDisplay() != nullptr;
    DmaBufFrame::set_window_compatible(dma && egl_renderer);
    WindowImage::sdl_display = !dma && egl_renderer ? SDL_EGL_GetCurrentDisplay() : nullptr;
#endif
    return true;
}

bool SdlWindow::supports_window_icon() const {
    if (!window || !video_ready) return false;
    const char* vdrv = SDL_GetCurrentVideoDriver();
    return !(vdrv && std::strcmp(vdrv, "dummy") == 0);
}

bool SdlWindow::run(runtime::IRuntimeBackend& backend,
                    const std::function<bool()>& should_stop, std::string* error) {
    if (!renderer && !prepare(false, error)) return false;
    if (std::string app_title = backend.window_title(); !app_title.empty()) {
        SDL_SetWindowTitle(window, app_title.c_str());
    }
    const char* vdrv_init = SDL_GetCurrentVideoDriver();
    const bool is_dummy_driver = vdrv_init && std::strcmp(vdrv_init, "dummy") == 0;
    auto apply_window_icon = [&]() -> bool {
        if (is_dummy_driver) return false;
        uint32_t iw = 0, ih = 0;
        std::vector<uint8_t> icon_rgba;
        if (!backend.copy_window_icon(&iw, &ih, &icon_rgba) ||
            iw == 0 || ih == 0 ||
            icon_rgba.size() != static_cast<size_t>(iw) * static_cast<size_t>(ih) * 4u) {
            return false;
        }
#if defined(__APPLE__)
        set_macos_app_icon(iw, ih, icon_rgba.data());
#else
        SDL_Surface* surf = SDL_CreateSurfaceFrom(
            static_cast<int>(iw), static_cast<int>(ih), SDL_PIXELFORMAT_RGBA32,
            icon_rgba.data(), static_cast<int>(iw * 4u));
        if (surf) {
            SDL_SetWindowIcon(window, surf);
            SDL_DestroySurface(surf);
        }
#endif
        return true;
    };
    bool app_icon_applied = apply_window_icon();
    if (prepared_hidden && !SDL_ShowWindow(window)) {
        if (error) *error = std::string("SDL_ShowWindow failed: ") + SDL_GetError();
        return false;
    }
    artlet::startup::mark("sdl_activate");
    uint32_t fb_w = options.display_width > 0 ? options.display_width : runtime::kDefaultDisplayWidth;
    uint32_t fb_h = options.display_height > 0 ? options.display_height : runtime::kDefaultDisplayHeight;
    const bool freeform_mode = options.freeform;
    const int desired_vsync = (is_dummy_driver || backend.is_controlled_clock()) ? 0 : 1;
    const bool vsync_set_ok = SDL_SetRenderVSync(renderer, desired_vsync);
    int actual_vsync = 0;
    {
        auto& tel = FrameTelemetry::instance();
        if (!SDL_GetRenderVSync(renderer, &actual_vsync)) {
            actual_vsync = vsync_set_ok ? desired_vsync : 0;
        }
        const char* rname = SDL_GetRendererName(renderer);
        tel.set_sdl_info(vdrv_init ? vdrv_init : "", rname ? rname : "", SDL_GetVersion(),
                         desired_vsync, actual_vsync);
    }

    uint64_t display_gen = 1;
    uint32_t cached_rate_num = 60;
    uint32_t cached_rate_den = 1;
    auto sync_host_display_rate = [&](bool force_notify_java) {
        if (is_dummy_driver || backend.is_controlled_clock()) return;
        const auto sample = query_sdl_display_timing(window, display_gen++);
        cached_rate_num = sample.refresh_num;
        cached_rate_den = sample.refresh_den;
        const bool rate_changed = HostVsyncEngine::instance().update_display_timing(sample);
        if (rate_changed || force_notify_java) {
            backend.notify_display_refresh_rate(
                static_cast<float>(HostVsyncEngine::instance().effective_refresh_hz()));
        }
    };
    sync_host_display_rate(/*force_notify_java=*/true);

    artlet::startup::mark("refresh_ready");
    std::unique_ptr<IVsyncSource> native_vsync_source;
#if defined(__APPLE__)
    if (!is_dummy_driver && !backend.is_controlled_clock()) {
        native_vsync_source = create_darwin_display_link_source(window);
        if (native_vsync_source && !native_vsync_source->start()) {
            native_vsync_source.reset();
        }
    }
#elif defined(__linux__)
    if (!is_dummy_driver && !backend.is_controlled_clock()) {
        native_vsync_source = create_linux_display_vsync_source(window);
        if (native_vsync_source && !native_vsync_source->start()) {
            native_vsync_source.reset();
        }
    }
#endif
    if (!SDL_SetRenderLogicalPresentation(renderer, static_cast<int>(fb_w), static_cast<int>(fb_h),
                                          SDL_LOGICAL_PRESENTATION_LETTERBOX) ||
        !SDL_StartTextInput(window)) {
        if (error) *error = std::string("SDL presentation/text input failed: ") + SDL_GetError();
        return false;
    }

    artlet::startup::mark("vsync_ready");
    SDL_Texture* texture = SDL_CreateTexture(
        renderer, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STREAMING,
        static_cast<int>(fb_w), static_cast<int>(fb_h));
    if (!texture) {
        if (error) *error = std::string("SDL_CreateTexture failed: ") + SDL_GetError();
        return false;
    }
    SDL_SetTextureScaleMode(texture, SDL_SCALEMODE_LINEAR);

#if defined(__APPLE__)
    // A CLI started over SSH may have a visible NSWindow but no keyboard focus.
    SDL_RaiseWindow(window);
#endif
    AsyncInputDispatcher dispatcher(backend);
    const Uint32 frame_ready_event = SDL_RegisterEvents(3);
    const Uint32 desktop_ui_event = (frame_ready_event != 0) ? (frame_ready_event + 1) : 0;
    const Uint32 precise_scroll_event = frame_ready_event ? frame_ready_event + 2 : 0;
#if defined(__APPLE__)
    pal::DarwinScrollMonitor scroll_monitor(window, precise_scroll_event);
#endif
    std::atomic<bool> wake_pending{false};
    std::atomic<bool> push_failed{false};
    std::atomic<bool> desktop_ui_wake_pending{false};

    // Desktop UX state mirrored from Android callbacks onto the SDL main thread.
    std::atomic<int32_t> desired_pointer_icon{1000};
    std::atomic<bool> pointer_icon_dirty{false};
    std::atomic<bool> app_icon_dirty{false};
    std::mutex desktop_ui_mu;
    runtime::ImeFocusRect pending_ime_rect{};
    bool ime_rect_dirty = false;
    std::string pending_outbound_clipboard;
    bool outbound_clipboard_dirty = false;
    uint32_t pending_ctl_resize_w = 0;
    uint32_t pending_ctl_resize_h = 0;
    bool ctl_resize_dirty = false;
    struct PendingFileDialog {
        std::mutex mu;
        std::condition_variable cv;
        std::string mode;
        std::string mime_type;
        std::string default_name;
        FileDialogResult result;
        bool done = false;
    };
    std::shared_ptr<PendingFileDialog> pending_file_dialog;
    std::vector<std::shared_ptr<PendingFileDialog>> active_file_dialogs;
    std::atomic<bool> file_dialog_closed{false};
    std::string last_sdl_clipboard;
    std::array<SDL_Cursor*, SDL_SYSTEM_CURSOR_COUNT> system_cursors{};
    int32_t applied_pointer_icon = 1000;
    bool cursor_hidden = false;

    // Freeform adaptive window resize state (owned strictly by SDL main thread).
    uint32_t last_dispatched_fb_w = fb_w;
    uint32_t last_dispatched_fb_h = fb_h;
    int suppress_resize_echo_w = -1;
    int suppress_resize_echo_h = -1;
    bool has_pending_freeform_resize = false;
    uint32_t pending_freeform_w = fb_w;
    uint32_t pending_freeform_h = fb_h;
    int64_t freeform_resize_due_ns = 0;

    // Frosted-glass interactive resize transition state (owned strictly by SDL main thread).
#if defined(ARTLET_SDL_TEST_DRIVER)
    constexpr bool kIsTestDriver = true;
#else
    constexpr bool kIsTestDriver = false;
#endif
    const bool resize_blur_enabled =
        resolve_resize_blur_enabled(freeform_mode, is_dummy_driver, kIsTestDriver);
    ResizeTransitionConfig transition_cfg{};
    transition_cfg.enabled = resize_blur_enabled;
    ResizeTransitionController resize_transition(transition_cfg);
    SDL_Texture* blur_texture = nullptr;
    SDL_Texture* sharp_snapshot_texture = nullptr;
    uint32_t blur_tex_w = 0;
    uint32_t blur_tex_h = 0;
    uint32_t sharp_snap_w = 0;
    uint32_t sharp_snap_h = 0;
    FrostVeilColor frost_veil = compute_frost_veil(0.5f);
    bool transition_has_metal_snapshot = false;
    bool transition_has_gl_snapshot = false;

    uint64_t last_frame_id = 0;
    uint64_t last_presented_frame_id = 0;
    std::vector<uint8_t> rgba_buf;
    SharedFrame shared;
    using runtime::PresentPath;
    auto upload_path = PresentPath::RgbaUpload;
#if defined(__APPLE__)
    std::unique_ptr<MetalPresenter> metal;
    bool attempted_metal = false;
#elif defined(__linux__)
    std::unique_ptr<GlPresenter> gl_presenter;
    bool attempted_gl_presenter = false;
#endif

    auto clear_transition_resources = [&]() {
        if (blur_texture) {
            SDL_DestroyTexture(blur_texture);
            blur_texture = nullptr;
        }
        if (sharp_snapshot_texture) {
            SDL_DestroyTexture(sharp_snapshot_texture);
            sharp_snapshot_texture = nullptr;
        }
        blur_tex_w = 0;
        blur_tex_h = 0;
        sharp_snap_w = 0;
        sharp_snap_h = 0;
        transition_has_metal_snapshot = false;
        transition_has_gl_snapshot = false;
#if defined(__APPLE__)
        if (metal) {
            metal->clear_resize_snapshot();
        }
#elif defined(__linux__)
        if (gl_presenter) {
            gl_presenter->clear_resize_snapshot();
        }
#endif
    };

    auto capture_resize_snapshot = [&]() -> bool {
        if (!resize_blur_enabled || last_frame_id == 0) return false;
#if defined(__APPLE__)
        if (shared.metal) {
            if (!attempted_metal) {
                metal = MetalPresenter::create(renderer);
                attempted_metal = true;
            }
            uint32_t sw = 0, sh = 0, bw = 0, bh = 0;
            if (metal && metal->capture_resize_snapshot(shared.metal, &sw, &sh, &bw, &bh)) {
                if (blur_texture) {
                    SDL_DestroyTexture(blur_texture);
                    blur_texture = nullptr;
                }
                if (sharp_snapshot_texture) {
                    SDL_DestroyTexture(sharp_snapshot_texture);
                    sharp_snapshot_texture = nullptr;
                }
                blur_tex_w = bw;
                blur_tex_h = bh;
                sharp_snap_w = sw;
                sharp_snap_h = sh;
                transition_has_metal_snapshot = true;
                return true;
            }
        }
#elif defined(__linux__)
        if (shared.is_egl()) {
            if (!attempted_gl_presenter) {
                gl_presenter = GlPresenter::create(window, renderer);
                attempted_gl_presenter = true;
            }
            uint32_t sw = 0, sh = 0, bw = 0, bh = 0;
            if (gl_presenter &&
                gl_presenter->capture_resize_snapshot(shared, &sw, &sh, &bw, &bh)) {
                if (blur_texture) {
                    SDL_DestroyTexture(blur_texture);
                    blur_texture = nullptr;
                }
                if (sharp_snapshot_texture) {
                    SDL_DestroyTexture(sharp_snapshot_texture);
                    sharp_snapshot_texture = nullptr;
                }
                blur_tex_w = bw;
                blur_tex_h = bh;
                sharp_snap_w = sw;
                sharp_snap_h = sh;
                transition_has_gl_snapshot = true;
                return true;
            }
        }
#endif
        uint64_t snap_fid = 0;
        uint32_t sw = 0, sh = 0, sstride = 0;
        std::vector<uint8_t> snap_rgba;
        SharedFrame snap_shared;
        if (!backend.copy_frame_if_newer(0, &snap_fid, &sw, &sh, &sstride, &snap_rgba, &snap_shared)) {
            return false;
        }
        const uint8_t* src_px = snap_shared ? snap_shared.pixels() : snap_rgba.data();
        if (!src_px || sw == 0 || sh == 0 || sstride < sw * 4u) {
            snap_shared = {};
            return false;
        }
        BlurredSnapshot blurred{};
        if (!generate_blurred_snapshot_rgba(src_px, sw, sh, sstride, &blurred)) {
            snap_shared = {};
            return false;
        }

        if (blur_texture) {
            SDL_DestroyTexture(blur_texture);
            blur_texture = nullptr;
        }
        blur_texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC,
                                         static_cast<int>(blurred.width),
                                         static_cast<int>(blurred.height));
        if (!blur_texture ||
            !SDL_UpdateTexture(blur_texture, nullptr, blurred.rgba.data(),
                               static_cast<int>(blurred.width * 4u))) {
            if (blur_texture) {
                SDL_DestroyTexture(blur_texture);
                blur_texture = nullptr;
            }
            snap_shared = {};
            return false;
        }
        SDL_SetTextureScaleMode(blur_texture, SDL_SCALEMODE_LINEAR);
        SDL_SetTextureBlendMode(blur_texture, SDL_BLENDMODE_BLEND);

        if (sharp_snapshot_texture) {
            SDL_DestroyTexture(sharp_snapshot_texture);
            sharp_snapshot_texture = nullptr;
        }
        sharp_snapshot_texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32,
                                                   SDL_TEXTUREACCESS_STATIC,
                                                   static_cast<int>(sw), static_cast<int>(sh));
        if (sharp_snapshot_texture &&
            SDL_UpdateTexture(sharp_snapshot_texture, nullptr, src_px, static_cast<int>(sstride))) {
            SDL_SetTextureScaleMode(sharp_snapshot_texture, SDL_SCALEMODE_LINEAR);
            SDL_SetTextureBlendMode(sharp_snapshot_texture, SDL_BLENDMODE_BLEND);
        } else if (sharp_snapshot_texture) {
            SDL_DestroyTexture(sharp_snapshot_texture);
            sharp_snapshot_texture = nullptr;
        }

        snap_shared = {};
        blur_tex_w = blurred.width;
        blur_tex_h = blurred.height;
        sharp_snap_w = sw;
        sharp_snap_h = sh;
        frost_veil = compute_frost_veil(blurred.avg_luma);
        transition_has_metal_snapshot = false;
        transition_has_gl_snapshot = false;
        return true;
    };

    auto map_win_to_fb = [&](int w_pt, int h_pt, uint32_t* out_w, uint32_t* out_h) {
        double raw_w = std::max(1.0, static_cast<double>(w_pt) * base_px_per_pt);
        double raw_h = std::max(1.0, static_cast<double>(h_pt) * base_px_per_pt);
        if (raw_w > 4096.0 || raw_h > 4096.0) {
            const double fit = std::min(4096.0 / raw_w, 4096.0 / raw_h);
            raw_w *= fit;
            raw_h *= fit;
        }
        uint32_t rw = static_cast<uint32_t>(
            std::clamp(static_cast<int>(std::lround(raw_w)), 240, 4096));
        uint32_t rh = static_cast<uint32_t>(
            std::clamp(static_cast<int>(std::lround(raw_h)), 240, 4096));
        rw = (rw + 1u) & ~1u;
        rh = (rh + 1u) & ~1u;
        *out_w = std::clamp(rw, 240u, 4096u);
        *out_h = std::clamp(rh, 240u, 4096u);
    };

    auto schedule_freeform_resize_from_window = [&]() {
        if (!freeform_mode || is_dummy_driver) return;
        int cw = 0, ch = 0;
        if (!SDL_GetWindowSize(window, &cw, &ch) || cw <= 0 || ch <= 0) return;
        if (suppress_resize_echo_w > 0 && suppress_resize_echo_h > 0 &&
            std::abs(cw - suppress_resize_echo_w) <= 1 &&
            std::abs(ch - suppress_resize_echo_h) <= 1) {
            suppress_resize_echo_w = -1;
            suppress_resize_echo_h = -1;
            return;
        }
        suppress_resize_echo_w = -1;
        suppress_resize_echo_h = -1;
        const int64_t now_ns = pal::host_monotonic_ns();
        if (std::abs(cw - initial_win_w) <= 1 && std::abs(ch - initial_win_h) <= 1 &&
            last_dispatched_fb_w == options.display_width &&
            last_dispatched_fb_h == options.display_height) {
            if (resize_transition.is_active()) {
                resize_transition.on_window_resize(
                    now_ns, fb_w, fb_h, fb_w, fb_h, last_frame_id != 0);
                has_pending_freeform_resize = false;
            }
            return;
        }
        uint32_t target_w = 0, target_h = 0;
        map_win_to_fb(cw, ch, &target_w, &target_h);

        if (target_w == last_dispatched_fb_w && target_h == last_dispatched_fb_h &&
            !resize_transition.is_active()) {
            has_pending_freeform_resize = false;
            return;
        }

        if (resize_blur_enabled && last_frame_id != 0) {
            const bool need_snapshot = resize_transition.on_window_resize(
                now_ns, target_w, target_h, fb_w, fb_h, true);
            if (need_snapshot && !capture_resize_snapshot()) {
                resize_transition.reset();
                clear_transition_resources();
            }
        }

        if (target_w == last_dispatched_fb_w && target_h == last_dispatched_fb_h) {
            has_pending_freeform_resize = false;
            return;
        }
        // With unified frosted-glass transition enabled, coalesce active drag events cleanly
        // (~80ms in-place / ~130ms recreating) so intermediate layouts never flicker mid-drag.
        const int64_t debounce_ms =
            resize_blur_enabled
                ? (backend.handles_resize_in_place() ? 80LL : 130LL)
                : (backend.handles_resize_in_place() ? 20LL : 120LL);
        pending_freeform_w = target_w;
        pending_freeform_h = target_h;
        freeform_resize_due_ns = now_ns + debounce_ms * 1'000'000LL;
        has_pending_freeform_resize = true;
    };

    auto push_desktop_ui_wake = [&]() {
        if (desktop_ui_event == 0) return;
        if (!desktop_ui_wake_pending.exchange(true, std::memory_order_acq_rel)) {
            SDL_Event ev{};
            ev.type = desktop_ui_event;
            if (!SDL_PushEvent(&ev)) {
                desktop_ui_wake_pending.store(false, std::memory_order_release);
            }
        }
    };

    backend.set_pointer_icon_listener([&](int32_t icon_type) {
        desired_pointer_icon.store(icon_type, std::memory_order_release);
        pointer_icon_dirty.store(true, std::memory_order_release);
        push_desktop_ui_wake();
    });
    backend.set_ime_focus_rect_listener([&](const runtime::ImeFocusRect& rect) {
        {
            std::lock_guard<std::mutex> lock(desktop_ui_mu);
            pending_ime_rect = rect;
            ime_rect_dirty = true;
        }
        push_desktop_ui_wake();
    });
    backend.set_clipboard_listener([&](const std::string& text) {
        {
            std::lock_guard<std::mutex> lock(desktop_ui_mu);
            pending_outbound_clipboard = text;
            outbound_clipboard_dirty = true;
        }
        push_desktop_ui_wake();
    });
    std::atomic<uint32_t> live_dpi{options.display_dpi};
    backend.set_display_resize_listener([&](uint32_t w, uint32_t h, uint32_t dpi, bool from_ctl) {
        if (dpi > 0) {
            live_dpi.store(dpi, std::memory_order_release);
        }
        if (!from_ctl) return;
        {
            std::lock_guard<std::mutex> lock(desktop_ui_mu);
            pending_ctl_resize_w = w;
            pending_ctl_resize_h = h;
            ctl_resize_dirty = true;
        }
        push_desktop_ui_wake();
    });
    backend.set_app_icon_listener([&]() {
        app_icon_dirty.store(true, std::memory_order_release);
        push_desktop_ui_wake();
    });
    if (!app_icon_applied) {
        app_icon_applied = apply_window_icon();
    }

    set_file_dialog_handler([&](const std::string& mode,
                                const std::string& mime_type,
                                const std::string& default_name) -> FileDialogResult {
        if (is_dummy_driver || file_dialog_closed.load(std::memory_order_acquire)
                || (should_stop && should_stop())) {
            return {};
        }
        auto req = std::make_shared<PendingFileDialog>();
        req->mode = mode;
        req->mime_type = mime_type;
        req->default_name = default_name;
        {
            std::lock_guard<std::mutex> lock(desktop_ui_mu);
            pending_file_dialog = req;
        }
        push_desktop_ui_wake();
        std::unique_lock<std::mutex> lk(req->mu);
        req->cv.wait(lk, [&]() { return req->done; });
        return req->result;
    });

    auto sync_clipboard_from_sdl = [&]() {
        if (is_dummy_driver || !SDL_HasClipboardText()) return;
        char* raw = SDL_GetClipboardText();
        if (!raw) return;
        std::string txt(raw);
        SDL_free(raw);
        if (!txt.empty() && txt != last_sdl_clipboard) {
            last_sdl_clipboard = txt;
            InputCmd cmd;
            cmd.kind = InputCmd::Kind::ClipboardSync;
            cmd.text = std::move(txt);
            dispatcher.enqueue(std::move(cmd));
        }
    };
    sync_clipboard_from_sdl();

    // Register event-driven frame wakeup BEFORE initial framebuffer copy so no commit can be missed.
    auto frame_commit_sub = FrameCommitHub::instance().subscribe(backend, [&](uint64_t) {
        if (frame_ready_event == 0) {
            push_failed.store(true, std::memory_order_release);
            return;
        }
        if (!wake_pending.exchange(true, std::memory_order_acq_rel)) {
            SDL_Event ev{};
            ev.type = frame_ready_event;
            if (!SDL_PushEvent(&ev)) {
                wake_pending.store(false, std::memory_order_release);
                push_failed.store(true, std::memory_order_release);
            }
        }
    });

    bool dragging = false;
    bool pinching = false;
    int32_t pinch_anchor_x = 0;
    int32_t pinch_anchor_y = 0;
    int32_t pinch_down_x = 0;
    int32_t pinch_down_y = 0;
    int32_t pinch_base_half = 190;
    int32_t last_pinch_x0 = 0;
    int32_t last_pinch_y0 = 0;
    int32_t last_pinch_x1 = 0;
    int32_t last_pinch_y1 = 0;
    bool hover_inside = false;
    int32_t active_aux_buttons = 0;
    std::unordered_map<SDL_Keycode, int32_t> key_repeat_counts;
    bool window_minimized = false;
    bool need_present = true;
    bool quit = false;
    bool ok = true;
    bool presented = false;
    auto inside = [&](float x, float y) {
        return x >= 0 && y >= 0 && x < fb_w && y < fb_h;
    };
    auto compute_pinch_points = [&](int32_t cur_x, int32_t cur_y,
                                    int32_t* x0, int32_t* y0, int32_t* x1, int32_t* y1) {
        const int32_t dx = cur_x - pinch_down_x;
        const int32_t dy = cur_y - pinch_down_y;
        const int32_t hx = std::max<int32_t>(24, pinch_base_half + dx);
        *x0 = clamp_coord(static_cast<float>(pinch_anchor_x - hx), fb_w);
        *y0 = clamp_coord(static_cast<float>(pinch_anchor_y - dy), fb_h);
        *x1 = clamp_coord(static_cast<float>(pinch_anchor_x + hx), fb_w);
        *y1 = clamp_coord(static_cast<float>(pinch_anchor_y + dy), fb_h);
    };
    auto exit_hover = [&]() {
        if (!hover_inside) return;
        hover_inside = false;
        InputCmd cmd;
        cmd.kind = InputCmd::Kind::HoverExit;
        dispatcher.enqueue(std::move(cmd));
    };
    auto cancel_drag = [&] {
        if (pinching) {
            pinching = false;
            InputCmd cmd;
            cmd.kind = InputCmd::Kind::MultiTouchCancel;
            cmd.x1 = last_pinch_x0;
            cmd.y1 = last_pinch_y0;
            cmd.x2 = last_pinch_x1;
            cmd.y2 = last_pinch_y1;
            cmd.received_ns = pal::host_monotonic_ns();
            dispatcher.enqueue(std::move(cmd));
        }
        if (dragging) {
            dragging = false;
            InputCmd cmd;
            cmd.kind = InputCmd::Kind::TouchCancel;
            cmd.received_ns = pal::host_monotonic_ns();
            dispatcher.enqueue(std::move(cmd));
        }
    };

    // Host-composited top-left debug HUD overlay (--debug-info).
    // F3 toggle and Shift+F3 mode switch are strictly gated on debug_hotkey_enabled
    // so normal launches never intercept F3 from Android apps.
    const bool debug_hotkey_enabled = (options.debug_info != DebugOverlayMode::Off);
    bool debug_visible = debug_hotkey_enabled;
    DebugOverlayMode debug_mode =
        debug_hotkey_enabled ? options.debug_info : DebugOverlayMode::Compact;
    DebugOverlay debug_overlay;
    bool hud_dirty = debug_visible;
    int64_t last_hud_render_ns = 0;
    int64_t last_sys_sample_ns = 0;
    uint64_t prev_cpu_ns = 0;
    int64_t prev_cpu_wall_ns = 0;
    double cached_cpu_pct = 0.0;
    uint32_t cached_threads = 0;
    uint64_t cached_mem_bytes = 0;
    runtime::RuntimeDebugSnapshot cached_rt_snap{};
    bool has_rt_snap = false;
    std::string active_present_path;
    SDL_Texture* hud_texture = nullptr;
    uint32_t hud_tex_w = 0;
    uint32_t hud_tex_h = 0;
    uint64_t hud_tex_rev = 0;

    auto refresh_debug_overlay = [&](int64_t now_ns, bool force) {
        if (!debug_hotkey_enabled) return;
        if (!debug_visible) {
            debug_overlay.update(now_ns, debug_mode, false, {}, 1u);
            last_hud_render_ns = now_ns;
            hud_dirty = false;
            return;
        }
        if (force || !has_rt_snap || (now_ns - last_sys_sample_ns >= 500'000'000LL)) {
            const auto res = metrics::resident(/*detailed=*/false);
            cached_mem_bytes =
                (res.footprint > 0) ? (static_cast<uint64_t>(res.footprint) * 1024ULL) : 0ULL;
            const auto usage = metrics::process_usage();
            cached_threads = usage.thread_count;
            if (prev_cpu_wall_ns > 0 && now_ns > prev_cpu_wall_ns &&
                usage.cpu_time_ns >= prev_cpu_ns) {
                const double wall_ns = static_cast<double>(now_ns - prev_cpu_wall_ns);
                const double cpu_ns = static_cast<double>(usage.cpu_time_ns - prev_cpu_ns);
                cached_cpu_pct = std::clamp((cpu_ns / wall_ns) * 100.0, 0.0, 9999.0);
            }
            prev_cpu_ns = usage.cpu_time_ns;
            prev_cpu_wall_ns = now_ns;
            if (backend.debug_snapshot(&cached_rt_snap)) {
                has_rt_snap = true;
                if (cached_rt_snap.display_dpi > 0) {
                    live_dpi.store(cached_rt_snap.display_dpi, std::memory_order_release);
                }
            }
            last_sys_sample_ns = now_ns;
        }

        int win_pt_w = 0, win_pt_h = 0;
        int win_px_w = 0, win_px_h = 0;
        SDL_GetWindowSize(window, &win_pt_w, &win_pt_h);
        SDL_GetWindowSizeInPixels(window, &win_px_w, &win_px_h);
        const double scale_ratio = (win_pt_w > 0 && win_px_w > 0)
                                       ? static_cast<double>(win_px_w) / static_cast<double>(win_pt_w)
                                       : 1.0;
        const uint32_t ui_scale =
            static_cast<uint32_t>(std::clamp(std::lround(scale_ratio), 1L, 3L));

        DebugOverlayInput in{};
        in.android_w = fb_w;
        in.android_h = fb_h;
        in.dpi = live_dpi.load(std::memory_order_acquire);
        in.window_pixel_w = static_cast<uint32_t>(std::max(0, win_px_w));
        in.window_pixel_h = static_cast<uint32_t>(std::max(0, win_px_h));
        in.window_point_w = static_cast<uint32_t>(std::max(0, win_pt_w));
        in.window_point_h = static_cast<uint32_t>(std::max(0, win_pt_h));
        auto& vsync_eng = HostVsyncEngine::instance();
        in.display_refresh_hz = vsync_eng.display_refresh_hz();
        in.effective_refresh_hz = vsync_eng.effective_refresh_hz();
        in.max_fps_cap = vsync_eng.max_fps_cap();
        in.vsync_source = vsync_eng.source_kind();
        in.sdl_vsync_actual = actual_vsync;
        in.freeform_mode = has_rt_snap ? cached_rt_snap.freeform_mode : freeform_mode;
        in.controlled_clock =
            has_rt_snap ? cached_rt_snap.controlled_clock : backend.is_controlled_clock();
        in.network_online = has_rt_snap ? cached_rt_snap.network_online : true;
        in.network_latency_ms = has_rt_snap ? cached_rt_snap.network_latency_ms : 0;
        in.mem_footprint_bytes = cached_mem_bytes;
        in.mem_limit_bytes = options.memory_limit_bytes;
        in.cpu_percent = cached_cpu_pct;
        in.thread_count = cached_threads;
        if (!active_present_path.empty()) {
            in.present_path = active_present_path;
        } else if (has_rt_snap && !cached_rt_snap.renderer_selected.empty()) {
            in.present_path =
                (cached_rt_snap.renderer_selected == "gpu") ? "GPU" : "CPU (SW)";
        } else {
            in.present_path = "SDL";
        }
        if (has_rt_snap) {
            in.gl_renderer = cached_rt_snap.gl_renderer;
            in.package_name = cached_rt_snap.package_name;
            in.activity_name = cached_rt_snap.activity_name;
            in.hw_dropped_frames = cached_rt_snap.hw_dropped_frames;
            in.sync_dropped_frames = cached_rt_snap.sync_dropped_frames;
            in.live_gpu_surfaces = cached_rt_snap.live_gpu_surfaces;
            in.live_child_surfaces = cached_rt_snap.live_child_surfaces;
            in.live_egl_contexts = cached_rt_snap.live_egl_contexts;
            in.live_surface_textures = cached_rt_snap.live_surface_textures;
            in.readback_ms_p50 = cached_rt_snap.readback_ms_p50;
        }
        in.guest_backend = options.guest_backend;

        debug_overlay.update(now_ns, debug_mode, true, in, ui_scale);
        last_hud_render_ns = now_ns;
        hud_dirty = false;
    };

    auto draw_sdl_overlay = [&](bool logical_active) {
        if (!debug_hotkey_enabled) return;
        const DebugOverlayBitmap bmp = debug_overlay.bitmap();
        if (!bmp.valid()) return;
        int out_w = 0, out_h = 0;
        if (!SDL_GetRenderOutputSize(renderer, &out_w, &out_h) || out_w <= 0 || out_h <= 0) {
            return;
        }
        if (!hud_texture || hud_tex_w != bmp.width || hud_tex_h != bmp.height) {
            if (hud_texture) {
                SDL_DestroyTexture(hud_texture);
                hud_texture = nullptr;
            }
            hud_texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32,
                                            SDL_TEXTUREACCESS_STREAMING,
                                            static_cast<int>(bmp.width),
                                            static_cast<int>(bmp.height));
            if (!hud_texture) return;
            SDL_SetTextureScaleMode(hud_texture, SDL_SCALEMODE_LINEAR);
            SDL_SetTextureBlendMode(hud_texture, SDL_BLENDMODE_BLEND_PREMULTIPLIED);
            hud_tex_w = bmp.width;
            hud_tex_h = bmp.height;
            hud_tex_rev = 0;
        }
        if (hud_tex_rev != bmp.revision) {
            if (!SDL_UpdateTexture(hud_texture, nullptr, bmp.rgba,
                                   static_cast<int>(bmp.width * 4u))) {
                return;
            }
            hud_tex_rev = bmp.revision;
        }
        const float margin = static_cast<float>(
            std::clamp(std::floor(std::min(out_w, out_h) / 48.0), 8.0, 20.0));
        const float max_w = std::max(1.0f, static_cast<float>(out_w) - 2.0f * margin);
        const float max_h = std::max(1.0f, static_cast<float>(out_h) - 2.0f * margin);
        float draw_w = static_cast<float>(bmp.width);
        float draw_h = static_cast<float>(bmp.height);
        if (draw_w > max_w || draw_h > max_h) {
            const float fit = std::min(max_w / draw_w, max_h / draw_h);
            draw_w = std::max(1.0f, std::floor(draw_w * fit));
            draw_h = std::max(1.0f, std::floor(draw_h * fit));
        }
        if (logical_active) {
            SDL_SetRenderLogicalPresentation(renderer, 0, 0, SDL_LOGICAL_PRESENTATION_DISABLED);
            SDL_SetRenderViewport(renderer, nullptr);
            SDL_SetRenderClipRect(renderer, nullptr);
        }
        const SDL_FRect dst{margin, margin, draw_w, draw_h};
        SDL_RenderTexture(renderer, hud_texture, nullptr, &dst);
        if (logical_active) {
            SDL_SetRenderLogicalPresentation(renderer, static_cast<int>(fb_w),
                                             static_cast<int>(fb_h),
                                             SDL_LOGICAL_PRESENTATION_LETTERBOX);
        }
    };

    // Perform an immediate first-frame check before entering wait timeout.
    bool immediate_check = true;
    bool in_present = false;
    const std::thread::id main_tid = std::this_thread::get_id();
    constexpr int kMaxEventsPerTurn = 64;
#if defined(ARTLET_SDL_TEST_DRIVER)
    constexpr int kIdleWaitTimeoutMs = 16;
#else
    constexpr int kIdleWaitTimeoutMs = 100;
#endif

    // Unified present helper used both by the main loop and live-drag OS expose callbacks.
    auto present_frame = [&](bool capture_frame) -> bool {
        if (in_present) return true;
        in_present = true;
        struct PresentGuard {
            bool& flag;
            ~PresentGuard() { flag = false; }
        } guard{in_present};

        const int64_t now_ns = pal::host_monotonic_ns();
        const ResizeTransitionSample tr =
            resize_transition.sample(now_ns, has_pending_freeform_resize);
        if (!tr.active &&
            (blur_texture || sharp_snapshot_texture || transition_has_metal_snapshot ||
             transition_has_gl_snapshot)) {
            clear_transition_resources();
        }

        auto notify_present_phase = [&]() {
            if (actual_vsync > 0 && native_vsync_source) {
                native_vsync_source->on_present_completed(
                    pal::host_monotonic_ns(), cached_rate_num, cached_rate_den);
            }
        };

        if (tr.active) {
#if defined(__APPLE__)
            if (transition_has_metal_snapshot && metal && metal->has_resize_snapshot() &&
                (!tr.show_new_frame || shared.metal)) {
                MetalTransitionParams mp{};
                mp.show_new_frame = tr.show_new_frame;
                mp.blur_alpha = tr.blur_alpha;
                mp.sharp_alpha = tr.sharp_snapshot_alpha;
                if (debug_hotkey_enabled) {
                    metal->set_overlay(debug_overlay.bitmap());
                }
                SDL_Surface* captured = nullptr;
                const bool ok_metal = metal->present_transition(
                    tr.show_new_frame ? shared.metal : nullptr,
                    mp,
                    capture_frame ? &captured : nullptr);
                if (ok_metal) {
                    if (active_present_path != "Metal 0-copy") {
                        active_present_path = "Metal 0-copy";
                        hud_dirty = true;
                    }
#if defined(ARTLET_SDL_TEST_DRIVER)
                    if (capture_frame && captured) capture_window_frame(renderer, captured);
#else
                    if (captured) SDL_DestroySurface(captured);
#endif
                    backend.record_present(PresentPath::Metal);
                    return true;
                }
            }
#elif defined(__linux__)
            if (transition_has_gl_snapshot && gl_presenter && gl_presenter->has_resize_snapshot() &&
                (!tr.show_new_frame || shared.is_egl())) {
                GlTransitionParams gp{};
                gp.show_new_frame = tr.show_new_frame;
                gp.blur_alpha = tr.blur_alpha;
                gp.sharp_alpha = tr.sharp_snapshot_alpha;
                if (debug_hotkey_enabled) {
                    gl_presenter->set_overlay(debug_overlay.bitmap());
                }
                if (gl_presenter->present_transition(shared, gp)) {
                    const char* path = shared.window_image ? "EGLImage" : "EGL DMA-BUF";
                    if (active_present_path != path) {
                        active_present_path = path;
                        hud_dirty = true;
                    }
                    backend.record_present(shared.window_image ? PresentPath::EglImage : PresentPath::DmaBuf);
                    notify_present_phase();
                    return true;
                }
            }
#endif
            if (blur_texture && blur_tex_w > 0 && blur_tex_h > 0) {
                int out_w_i = 0, out_h_i = 0;
                // Query physical backbuffer size BEFORE disabling logical presentation.
                // SDL_GetCurrentRenderOutputSize returns the logical size (fb_w x fb_h) while
                // LETTERBOX is active, which previously clipped the blur backdrop to fb_w x fb_h
                // and left the expanded area of the resized window dark.
                if (SDL_GetRenderOutputSize(renderer, &out_w_i, &out_h_i) &&
                    out_w_i > 0 && out_h_i > 0) {
                    const uint32_t out_w = static_cast<uint32_t>(out_w_i);
                    const uint32_t out_h = static_cast<uint32_t>(out_h_i);
                    SDL_SetRenderLogicalPresentation(
                        renderer, 0, 0, SDL_LOGICAL_PRESENTATION_DISABLED);
                    SDL_SetRenderViewport(renderer, nullptr);
                    SDL_SetRenderClipRect(renderer, nullptr);
                    SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_NONE);
                    SDL_SetRenderDrawColor(renderer, 12, 16, 24, 255);
                    bool draw_ok = SDL_RenderClear(renderer);

                    const CoverRectF cov = compute_cover_src_rect(blur_tex_w, blur_tex_h, out_w, out_h);
                    const SDL_FRect src_cov{cov.x, cov.y, cov.w, cov.h};

                    if (draw_ok && !tr.show_new_frame) {
                        // Blurring: full-window opaque blurred cover (no black bars), fading
                        // the sharp pre-resize snapshot cleanly into frosted glass.
                        SDL_SetTextureAlphaModFloat(blur_texture, 1.0f);
                        draw_ok = SDL_RenderTexture(renderer, blur_texture, &src_cov, nullptr);
                        if (draw_ok && tr.sharp_snapshot_alpha > 0.005f &&
                            sharp_snapshot_texture && sharp_snap_w > 0 && sharp_snap_h > 0) {
                            const CoverRectF fit =
                                compute_fit_dst_rect(sharp_snap_w, sharp_snap_h, out_w, out_h);
                            const SDL_FRect dst_fit{fit.x, fit.y, fit.w, fit.h};
                            SDL_SetTextureAlphaModFloat(sharp_snapshot_texture,
                                                        tr.sharp_snapshot_alpha);
                            draw_ok = SDL_RenderTexture(renderer, sharp_snapshot_texture,
                                                        nullptr, &dst_fit);
                        }
                    } else if (draw_ok) {
                        // Revealing: fill full window with blurred backdrop first so even slight
                        // aspect drift during reveal never exposes dark letterbox bars, then draw
                        // the crisp new Android frame and dissolve the frosted overlay out.
                        SDL_SetTextureAlphaModFloat(blur_texture, 1.0f);
                        draw_ok = SDL_RenderTexture(renderer, blur_texture, &src_cov, nullptr);
                        if (draw_ok && last_frame_id != 0 && texture) {
                            const CoverRectF fit =
                                compute_fit_dst_rect(fb_w, fb_h, out_w, out_h);
                            const SDL_FRect dst_fit{fit.x, fit.y, fit.w, fit.h};
                            draw_ok = SDL_RenderTexture(renderer, texture, nullptr, &dst_fit);
                        }
                        if (draw_ok && tr.blur_alpha > 0.005f) {
                            SDL_SetTextureAlphaModFloat(blur_texture, tr.blur_alpha);
                            draw_ok = SDL_RenderTexture(renderer, blur_texture, &src_cov, nullptr);
                        }
                    }

                    const float veil_a = frost_veil.max_alpha * tr.blur_alpha;
                    if (draw_ok && veil_a > 0.004f) {
                        SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
                        SDL_SetRenderDrawColor(
                            renderer, frost_veil.r, frost_veil.g, frost_veil.b,
                            static_cast<Uint8>(std::clamp(std::lround(veil_a * 255.0f), 0L, 255L)));
                        draw_ok = SDL_RenderFillRect(renderer, nullptr);
                        SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_NONE);
                    }
                    if (draw_ok) {
                        draw_sdl_overlay(/*logical_active=*/false);
                    }
#if defined(ARTLET_SDL_TEST_DRIVER)
                    if (draw_ok && capture_frame) capture_window_frame(renderer);
#endif
                    if (draw_ok) {
                        draw_ok = SDL_RenderPresent(renderer);
                        if (draw_ok) backend.record_present(PresentPath::Resize);
                    }
                    SDL_SetRenderLogicalPresentation(
                        renderer, static_cast<int>(fb_w), static_cast<int>(fb_h),
                        SDL_LOGICAL_PRESENTATION_LETTERBOX);
                    if (!draw_ok) {
                        if (error) *error = std::string("SDL transition draw failed: ") + SDL_GetError();
                        return false;
                    }
                    notify_present_phase();
                    return true;
                }
            }
        }

        // Standard crisp steady-state presentation path (zero transition overhead).
        bool direct = false;
#if defined(__APPLE__)
        if (shared.metal) {
            if (!attempted_metal) {
                metal = MetalPresenter::create(renderer);
                attempted_metal = true;
            }
            if (debug_hotkey_enabled && metal) {
                metal->set_overlay(debug_overlay.bitmap());
            }
#if defined(ARTLET_SDL_TEST_DRIVER)
            SDL_Surface* captured = nullptr;
            direct = metal && metal->present(shared.metal, capture_frame ? &captured : nullptr);
            if (direct && capture_frame) capture_window_frame(renderer, captured);
#else
            (void)capture_frame;
            direct = metal && metal->present(shared.metal, nullptr);
#endif
            if (direct) {
                if (active_present_path != "Metal 0-copy") {
                    active_present_path = "Metal 0-copy";
                    hud_dirty = true;
                }
                backend.record_present(PresentPath::Metal);
            } else {
                const auto* pixels = shared.pixels();
                if (!pixels || !SDL_UpdateTexture(texture, nullptr, pixels, static_cast<int>(fb_w * 4u))) {
                    if (error) *error = "Could not present the Metal frame via the SDL fallback";
                    return false;
                }
                upload_path = PresentPath::PresenterFallback;
                shared = {};
            }
        }
#elif defined(__linux__)
        (void)capture_frame;
        if (shared.is_egl()) {
            if (!attempted_gl_presenter) {
                gl_presenter = GlPresenter::create(window, renderer);
                attempted_gl_presenter = true;
            }
            if (debug_hotkey_enabled && gl_presenter) {
                gl_presenter->set_overlay(debug_overlay.bitmap());
            }
            direct = gl_presenter && gl_presenter->present(shared);
            if (direct) {
                const char* path = shared.window_image ? "EGLImage" : "EGL DMA-BUF";
                if (active_present_path != path) {
                    active_present_path = path;
                    hud_dirty = true;
                }
                backend.record_present(shared.window_image ? PresentPath::EglImage : PresentPath::DmaBuf);
            } else {
                const auto* pixels = shared.pixels();
                if (!pixels || !SDL_UpdateTexture(texture, nullptr, pixels, static_cast<int>(fb_w * 4u))) {
                    if (error) *error = "Could not present the EGL frame via the SDL fallback";
                    return false;
                }
                upload_path = PresentPath::PresenterFallback;
                shared = {};
            }
        }
#else
        (void)capture_frame;
#endif
        if (!direct) {
            if (last_frame_id != 0) {
                active_present_path =
                    (has_rt_snap && cached_rt_snap.renderer_selected == "gpu")
                        ? "GPU->SDL copy"
                        : "CPU (SDL)";
            }
            SDL_SetRenderDrawColor(renderer, 12, 16, 24, 255);
            if (!SDL_RenderClear(renderer) ||
                (last_frame_id != 0 && !SDL_RenderTexture(renderer, texture, nullptr, nullptr))) {
                if (error) *error = std::string("SDL draw failed: ") + SDL_GetError();
                return false;
            }
            draw_sdl_overlay(/*logical_active=*/true);
#if defined(ARTLET_SDL_TEST_DRIVER)
            if (capture_frame) capture_window_frame(renderer);
#endif
            if (!SDL_RenderPresent(renderer)) {
                if (error) *error = std::string("SDL_RenderPresent failed: ") + SDL_GetError();
                return false;
            }
            if (last_frame_id != 0) backend.record_present(upload_path);
        }
        notify_present_phase();
        return true;
    };

    // Live-drag repaint watch so Cocoa/X11/Wayland modal resize loops render the frosted
    // transition smoothly on every border drag pixel without waiting for mouse release.
    struct LiveResizeWatchCtx {
        std::thread::id main_tid;
        SDL_WindowID window_id = 0;
        bool* in_present = nullptr;
        bool* window_minimized = nullptr;
        ResizeTransitionController* transition = nullptr;
        std::function<void()> on_resize;
        std::function<void()> on_present;
    } live_watch_ctx{
        main_tid,
        SDL_GetWindowID(window),
        &in_present,
        &window_minimized,
        &resize_transition,
        [&]() { schedule_freeform_resize_from_window(); },
        [&]() { (void)present_frame(false); },
    };
    auto live_resize_watch_cb = [](void* userdata, SDL_Event* ev) -> bool {
        if (!userdata || !ev) return true;
        auto* ctx = static_cast<LiveResizeWatchCtx*>(userdata);
        if (std::this_thread::get_id() != ctx->main_tid || *ctx->window_minimized) {
            return true;
        }
        if (ev->type == SDL_EVENT_WINDOW_RESIZED && ev->window.windowID == ctx->window_id) {
            ctx->on_resize();
            if (!*ctx->in_present && ctx->transition->is_active()) {
                ctx->on_present();
            }
        } else if ((ev->type == SDL_EVENT_WINDOW_EXPOSED ||
                    ev->type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED) &&
                   ev->window.windowID == ctx->window_id &&
                   !*ctx->in_present && ctx->transition->is_active()) {
            ctx->on_present();
        }
        return true;
    };
    bool live_watch_registered = false;
    if (resize_blur_enabled) {
        live_watch_registered = SDL_AddEventWatch(live_resize_watch_cb, &live_watch_ctx);
    }

    artlet::startup::mark("sdl_loop");
    while (!quit && (!should_stop || !should_stop())) {
        auto& tel = FrameTelemetry::instance();
        const bool diag = tel.enabled();
        const bool recover_push = push_failed.exchange(false, std::memory_order_acq_rel);
        int wait_ms = (immediate_check || recover_push) ? 0 : kIdleWaitTimeoutMs;
        if (!window_minimized) {
            const int64_t now_ns = pal::host_monotonic_ns();
            if (wait_ms > 0 && has_pending_freeform_resize) {
                const int64_t rem_ms = (freeform_resize_due_ns - now_ns + 999'999LL) / 1'000'000LL;
                wait_ms = std::clamp(static_cast<int>(rem_ms), 0, wait_ms);
            }
            if (resize_transition.is_active()) {
                const ResizeTransitionSample ts =
                    resize_transition.sample(now_ns, has_pending_freeform_resize);
                if (!ts.active) {
                    clear_transition_resources();
                    need_present = true;
                    wait_ms = 0;
                } else if (ts.needs_animation_tick) {
                    const double hz =
                        std::clamp(HostVsyncEngine::instance().effective_refresh_hz(), 30.0, 240.0);
                    const int anim_ms = std::max(4, static_cast<int>(std::floor(1000.0 / hz)));
                    wait_ms = std::min(wait_ms, anim_ms);
                    need_present = true;
                } else if (ts.next_timeout_ms > 0) {
                    wait_ms = std::min(wait_ms, static_cast<int>(ts.next_timeout_ms));
                }
            }
        }
#if defined(__APPLE__)
        wait_ms = scroll_monitor.limit_wait_ms(wait_ms);
#endif
        immediate_check = false;

        SDL_Event ev;
        const bool got_event =
            (wait_ms == 0) ? SDL_PollEvent(&ev) : SDL_WaitEventTimeout(&ev, wait_ms);
        const int64_t wake_ns = diag ? pal::host_monotonic_ns() : 0;
        bool saw_frame_event = false;
        bool saw_other_event = false;
        if (got_event) {
            int drained = 0;
            do {
                if (frame_ready_event != 0 && ev.type == frame_ready_event) {
                    saw_frame_event = true;
                } else if (desktop_ui_event != 0 && ev.type == desktop_ui_event) {
                    saw_other_event = true;
                } else {
                    saw_other_event = true;
                    const int64_t ev_recv_ns =
                        (diag || debug_hotkey_enabled) ? pal::host_monotonic_ns() : 0;
#if defined(__APPLE__)
                    if (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN || ev.type == SDL_EVENT_KEY_DOWN ||
                        ev.type == SDL_EVENT_WINDOW_FOCUS_LOST || ev.type == SDL_EVENT_WINDOW_HIDDEN ||
                        ev.type == SDL_EVENT_WINDOW_MINIMIZED || ev.type == SDL_EVENT_WINDOW_RESIZED) {
                        scroll_monitor.cancel();
                    }
#endif
                    const bool precise = precise_scroll_event && ev.type == precise_scroll_event;
                    switch (precise ? static_cast<Uint32>(SDL_EVENT_MOUSE_WHEEL) : ev.type) {
                        case SDL_EVENT_QUIT:
                        case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
                            quit = true;
                            break;

                        case SDL_EVENT_WINDOW_EXPOSED:
                        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
                            if (debug_hotkey_enabled) hud_dirty = true;
                            need_present = true;
                            break;

                        case SDL_EVENT_WINDOW_RESIZED:
                            if (debug_hotkey_enabled) hud_dirty = true;
                            need_present = true;
                            if (!window_minimized && !live_watch_registered) {
                                schedule_freeform_resize_from_window();
                            }
                            break;

                        case SDL_EVENT_WINDOW_DISPLAY_CHANGED:
                            sync_host_display_rate(/*force_notify_java=*/false);
                            if (native_vsync_source) {
                                native_vsync_source->on_window_changed(window);
                            }
                            if (debug_hotkey_enabled) hud_dirty = true;
                            need_present = true;
                            break;

                        case SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED: {
                            SDL_DisplayID cur_disp = SDL_GetDisplayForWindow(window);
                            if (cur_disp == 0 || ev.display.displayID == cur_disp) {
                                sync_host_display_rate(/*force_notify_java=*/false);
                            }
                            break;
                        }

                        case SDL_EVENT_WINDOW_MOUSE_LEAVE:
                            exit_hover();
                            break;

                        case SDL_EVENT_WINDOW_FOCUS_GAINED:
                            sync_clipboard_from_sdl();
                            break;

                        case SDL_EVENT_CLIPBOARD_UPDATE:
                            sync_clipboard_from_sdl();
                            break;

                        case SDL_EVENT_WINDOW_FOCUS_LOST:
                            cancel_drag();
                            exit_hover();
                            active_aux_buttons = 0;
                            key_repeat_counts.clear();
                            break;

                        case SDL_EVENT_WINDOW_MINIMIZED:
                        case SDL_EVENT_WINDOW_HIDDEN:
                            cancel_drag();
                            exit_hover();
                            active_aux_buttons = 0;
                            key_repeat_counts.clear();
                            has_pending_freeform_resize = false;
                            if (resize_transition.is_active()) {
                                resize_transition.reset();
                                clear_transition_resources();
                            }
                            if (!window_minimized) {
                                window_minimized = true;
                                backend.set_display_paused(true);
                            }
                            break;

                        case SDL_EVENT_WINDOW_RESTORED:
                        case SDL_EVENT_WINDOW_SHOWN:
                            if (window_minimized) {
                                window_minimized = false;
                                backend.set_display_paused(false);
                                sync_host_display_rate(/*force_notify_java=*/false);
                                schedule_freeform_resize_from_window();
                                need_present = true;
                            }
                            break;

                        case SDL_EVENT_MOUSE_BUTTON_DOWN: {
                            if (!SDL_ConvertEventToRenderCoordinates(renderer, &ev) ||
                                !inside(ev.button.x, ev.button.y)) break;
                            if (debug_hotkey_enabled) {
                                debug_overlay.record_input_event(ev_recv_ns);
                            }
                            const int32_t cx = clamp_coord(ev.button.x, fb_w);
                            const int32_t cy = clamp_coord(ev.button.y, fb_h);
                            const SDL_Keymod mods = SDL_GetModState();
                            const int32_t meta = map_sdl_mod_to_android(mods);
                            if (ev.button.button == SDL_BUTTON_LEFT) {
                                exit_hover();
                                if (mods & SDL_KMOD_CTRL) {
                                    // Cursor-centered 2-finger pinch/rotate: starts with both fingers
                                    // inside the target widget at y=cy and span >= 380px (> mMinSpan).
                                    pinching = true;
                                    const int32_t max_half = std::max<int32_t>(40, static_cast<int32_t>(fb_w) / 2 - 16);
                                    const int32_t target_half = std::max<int32_t>(190, static_cast<int32_t>(fb_w) / 4);
                                    pinch_base_half = std::min<int32_t>(max_half, target_half);
                                    pinch_anchor_x = std::clamp(cx, pinch_base_half + 8,
                                                                std::max(pinch_base_half + 8,
                                                                         static_cast<int32_t>(fb_w) - 8 - pinch_base_half));
                                    pinch_anchor_y = cy;
                                    pinch_down_x = cx;
                                    pinch_down_y = cy;
                                    compute_pinch_points(cx, cy, &last_pinch_x0, &last_pinch_y0,
                                                         &last_pinch_x1, &last_pinch_y1);
                                    InputCmd cmd;
                                    cmd.kind = InputCmd::Kind::MultiTouchDown;
                                    cmd.x1 = last_pinch_x0;
                                    cmd.y1 = last_pinch_y0;
                                    cmd.x2 = last_pinch_x1;
                                    cmd.y2 = last_pinch_y1;
                                    cmd.meta = meta;
                                    cmd.received_ns = ev_recv_ns;
                                    dispatcher.enqueue(std::move(cmd));
                                } else {
                                    dragging = true;
                                    InputCmd cmd;
                                    cmd.kind = InputCmd::Kind::TouchDown;
                                    cmd.x1 = cx;
                                    cmd.y1 = cy;
                                    cmd.received_ns = ev_recv_ns;
                                    dispatcher.enqueue(std::move(cmd));
                                }
                            } else {
                                const int32_t abtn = map_sdl_button_to_android(ev.button.button);
                                if (abtn != 0) {
                                    active_aux_buttons |= abtn;
                                    InputCmd cmd;
                                    cmd.kind = InputCmd::Kind::MouseButton;
                                    cmd.aux = abtn;
                                    cmd.aux2 = 0;  // Press
                                    cmd.aux3 = map_sdl_mouse_state_to_android(
                                                   SDL_GetMouseState(nullptr, nullptr)) |
                                               abtn;
                                    cmd.x1 = cx;
                                    cmd.y1 = cy;
                                    cmd.meta = meta;
                                    cmd.received_ns = ev_recv_ns;
                                    dispatcher.enqueue(std::move(cmd));
                                }
                            }
                            break;
                        }

                        case SDL_EVENT_MOUSE_MOTION: {
                            if (!SDL_ConvertEventToRenderCoordinates(renderer, &ev)) break;
                            if (pinching) {
                                const int32_t cx = clamp_coord(ev.motion.x, fb_w);
                                const int32_t cy = clamp_coord(ev.motion.y, fb_h);
                                compute_pinch_points(cx, cy, &last_pinch_x0, &last_pinch_y0,
                                                     &last_pinch_x1, &last_pinch_y1);
                                InputCmd cmd;
                                cmd.kind = InputCmd::Kind::MultiTouchMove;
                                cmd.x1 = last_pinch_x0;
                                cmd.y1 = last_pinch_y0;
                                cmd.x2 = last_pinch_x1;
                                cmd.y2 = last_pinch_y1;
                                cmd.meta = map_sdl_mod_to_android(SDL_GetModState());
                                cmd.received_ns = ev_recv_ns;
                                dispatcher.enqueue(std::move(cmd));
                            } else if (dragging) {
                                if (debug_hotkey_enabled) {
                                    debug_overlay.record_input_event(ev_recv_ns);
                                }
                                InputCmd cmd;
                                cmd.kind = InputCmd::Kind::TouchMove;
                                cmd.x1 = clamp_coord(ev.motion.x, fb_w);
                                cmd.y1 = clamp_coord(ev.motion.y, fb_h);
                                cmd.received_ns = ev_recv_ns;
                                dispatcher.enqueue(std::move(cmd));
                            } else if (inside(ev.motion.x, ev.motion.y)) {
                                hover_inside = true;
                                InputCmd cmd;
                                cmd.kind = InputCmd::Kind::HoverMove;
                                cmd.x1 = clamp_coord(ev.motion.x, fb_w);
                                cmd.y1 = clamp_coord(ev.motion.y, fb_h);
                                cmd.aux3 = map_sdl_mouse_state_to_android(ev.motion.state);
                                cmd.meta = map_sdl_mod_to_android(SDL_GetModState());
                                dispatcher.enqueue(std::move(cmd));
                            } else {
                                exit_hover();
                            }
                            break;
                        }

                        case SDL_EVENT_MOUSE_BUTTON_UP: {
                            if (ev.button.button == SDL_BUTTON_LEFT) {
                                if (pinching) {
                                    if (!SDL_ConvertEventToRenderCoordinates(renderer, &ev)) {
                                        cancel_drag();
                                        break;
                                    }
                                    pinching = false;
                                    const int32_t cx = clamp_coord(ev.button.x, fb_w);
                                    const int32_t cy = clamp_coord(ev.button.y, fb_h);
                                    compute_pinch_points(cx, cy, &last_pinch_x0, &last_pinch_y0,
                                                         &last_pinch_x1, &last_pinch_y1);
                                    InputCmd cmd;
                                    cmd.kind = InputCmd::Kind::MultiTouchUp;
                                    cmd.x1 = last_pinch_x0;
                                    cmd.y1 = last_pinch_y0;
                                    cmd.x2 = last_pinch_x1;
                                    cmd.y2 = last_pinch_y1;
                                    cmd.meta = map_sdl_mod_to_android(SDL_GetModState());
                                    cmd.received_ns = ev_recv_ns;
                                    dispatcher.enqueue(std::move(cmd));
                                } else if (dragging) {
                                    if (!SDL_ConvertEventToRenderCoordinates(renderer, &ev)) {
                                        cancel_drag();
                                        break;
                                    }
                                    dragging = false;
                                    InputCmd cmd;
                                    cmd.kind = InputCmd::Kind::TouchUp;
                                    cmd.x1 = clamp_coord(ev.button.x, fb_w);
                                    cmd.y1 = clamp_coord(ev.button.y, fb_h);
                                    cmd.received_ns = ev_recv_ns;
                                    dispatcher.enqueue(std::move(cmd));
                                }
                            } else {
                                const int32_t abtn = map_sdl_button_to_android(ev.button.button);
                                if (abtn != 0 && (active_aux_buttons & abtn) != 0) {
                                    active_aux_buttons &= ~abtn;
                                    const bool converted = SDL_ConvertEventToRenderCoordinates(renderer, &ev);
                                    InputCmd cmd;
                                    cmd.kind = InputCmd::Kind::MouseButton;
                                    cmd.aux = abtn;
                                    cmd.aux2 = 1;  // Release
                                    cmd.aux3 = map_sdl_mouse_state_to_android(
                                                   SDL_GetMouseState(nullptr, nullptr)) &
                                               ~abtn;
                                    cmd.x1 = converted ? clamp_coord(ev.button.x, fb_w) : 0;
                                    cmd.y1 = converted ? clamp_coord(ev.button.y, fb_h) : 0;
                                    cmd.meta = map_sdl_mod_to_android(SDL_GetModState());
                                    cmd.received_ns = ev_recv_ns;
                                    dispatcher.enqueue(std::move(cmd));
                                }
                            }
                            break;
                        }

                        case SDL_EVENT_MOUSE_WHEEL: {
                            float x, y;
                            if (window_minimized || dragging || pinching ||
                                !SDL_RenderCoordinatesFromWindow(renderer, ev.wheel.mouse_x,
                                                                 ev.wheel.mouse_y, &x, &y) ||
                                !inside(x, y)) {
                                break;
                            }
                            const int32_t mx = clamp_coord(x, fb_w);
                            const int32_t my = clamp_coord(y, fb_h);
                            // Both sources already respect the OS natural scrolling preference.
                            const float wx = ev.wheel.x;
                            const float wy = ev.wheel.y;
                            if (!std::isfinite(wx) || !std::isfinite(wy) || (wx == 0 && wy == 0)) break;
                            if (debug_hotkey_enabled) {
                                debug_overlay.record_input_event(ev_recv_ns);
                            }
                            const SDL_Keymod mods = SDL_GetModState();
                            const int32_t meta = map_sdl_mod_to_android(mods);
                            if (mods & SDL_KMOD_CTRL) {
                                InputCmd cmd;
                                cmd.kind = InputCmd::Kind::Pinch;
                                cmd.x1 = mx;
                                cmd.y1 = my;
                                cmd.f1 = wy;
                                cmd.meta = meta;
                                cmd.received_ns = ev_recv_ns;
                                dispatcher.enqueue(std::move(cmd));
                            } else {
                                InputCmd cmd;
                                cmd.kind = InputCmd::Kind::Scroll;
                                cmd.x1 = mx;
                                cmd.y1 = my;
                                // Convert the vector with the same transform as the cursor.
                                // Subtracting the origin cancels any letterbox offset. Precise
                                // devices already supply points, SDL wheels supply fractional ticks.
                                constexpr float kPointsPerTick = 40.0f;
                                const float unit = precise ? 1.0f : kPointsPerTick;
                                float end_x, end_y;
                                if (!SDL_RenderCoordinatesFromWindow(renderer, ev.wheel.mouse_x + wx * unit,
                                                                     ev.wheel.mouse_y + wy * unit,
                                                                     &end_x, &end_y)) break;
                                cmd.f1 = end_x - x;
                                cmd.f2 = end_y - y;
                                cmd.meta = meta;
                                cmd.received_ns = ev_recv_ns;
                                dispatcher.enqueue(std::move(cmd));
                            }
                            break;
                        }

                        case SDL_EVENT_TEXT_EDITING: {
                            InputCmd cmd;
                            cmd.kind = InputCmd::Kind::TextComposition;
                            cmd.text = ev.edit.text ? ev.edit.text : "";
                            cmd.aux = ev.edit.start;
                            cmd.aux2 = ev.edit.length;
                            cmd.received_ns = ev_recv_ns;
                            dispatcher.enqueue(std::move(cmd));
                            break;
                        }

                        case SDL_EVENT_TEXT_INPUT:
                            if (ev.text.text && ev.text.text[0] != '\0') {
                                InputCmd cmd;
                                cmd.kind = InputCmd::Kind::Text;
                                cmd.text = ev.text.text;
                                cmd.received_ns = ev_recv_ns;
                                dispatcher.enqueue(std::move(cmd));
                            }
                            break;

                        case SDL_EVENT_KEY_DOWN: {
                            if (debug_hotkey_enabled && ev.key.key == SDLK_F3) {
                                if (!ev.key.repeat) {
                                    if (ev.key.mod & SDL_KMOD_SHIFT) {
                                        debug_mode = (debug_mode == DebugOverlayMode::Compact)
                                                         ? DebugOverlayMode::Full
                                                         : DebugOverlayMode::Compact;
                                        debug_visible = true;
                                    } else {
                                        debug_visible = !debug_visible;
                                    }
                                    hud_dirty = true;
                                    need_present = true;
                                }
                                break;
                            }
                            const int32_t android_key = map_sdl_key_to_android(ev.key.key);
                            if (android_key != 0 && !(android_key == 4 && ev.key.repeat)) {
                                if (debug_hotkey_enabled) {
                                    debug_overlay.record_input_event(ev_recv_ns);
                                }
                                int32_t rep = 0;
                                if (ev.key.repeat) {
                                    rep = ++key_repeat_counts[ev.key.key];
                                } else {
                                    key_repeat_counts[ev.key.key] = 0;
                                }
                                InputCmd cmd;
                                cmd.kind = InputCmd::Kind::KeyEvent;
                                cmd.aux = android_key;
                                cmd.aux2 = 0;  // Down
                                cmd.aux3 = rep;
                                cmd.meta = map_sdl_mod_to_android(ev.key.mod, android_key);
                                cmd.received_ns = ev_recv_ns;
                                dispatcher.enqueue(std::move(cmd));
                            }
                            break;
                        }

                        case SDL_EVENT_KEY_UP: {
                            if (debug_hotkey_enabled && ev.key.key == SDLK_F3) {
                                break;
                            }
                            key_repeat_counts.erase(ev.key.key);
                            const int32_t android_key = map_sdl_key_to_android(ev.key.key);
                            if (android_key != 0) {
                                InputCmd cmd;
                                cmd.kind = InputCmd::Kind::KeyEvent;
                                cmd.aux = android_key;
                                cmd.aux2 = 1;  // Up
                                cmd.aux3 = 0;
                                cmd.meta = map_sdl_mod_to_android(ev.key.mod, android_key);
                                cmd.received_ns = ev_recv_ns;
                                dispatcher.enqueue(std::move(cmd));
                            }
                            break;
                        }

                        default:
                            break;
                    }
                }
                ++drained;
            } while (!quit && drained < kMaxEventsPerTurn && SDL_PollEvent(&ev));
        }
#if defined(__APPLE__)
        if (scroll_monitor.has_pending_fling()) {
            if (quit || window_minimized || dragging || pinching) scroll_monitor.cancel();
            else scroll_monitor.pump(HostVsyncEngine::instance().frame_interval_ns());
        }
#endif
        if (diag) {
            if (saw_frame_event) {
                tel.record_sdl_wakeup(SdlWakeReason::FrameCommit);
            } else if (saw_other_event) {
                tel.record_sdl_wakeup(SdlWakeReason::InputOrWindowEvent);
            } else if (wait_ms > 0) {
                tel.record_sdl_wakeup(SdlWakeReason::Timeout);
            }
        }

        if (quit) break;

        // Apply Android-driven desktop UX updates (app icon, cursor icon, IME rect, outbound clipboard)
        // safely on the SDL main thread.
        desktop_ui_wake_pending.store(false, std::memory_order_release);
        if (!is_dummy_driver && app_icon_dirty.exchange(false, std::memory_order_acq_rel)) {
            if (apply_window_icon()) {
                app_icon_applied = true;
            }
        }
        if (!is_dummy_driver && pointer_icon_dirty.exchange(false, std::memory_order_acq_rel)) {
            const int32_t icon_type = desired_pointer_icon.load(std::memory_order_acquire);
            if (icon_type != applied_pointer_icon) {
                applied_pointer_icon = icon_type;
                if (icon_type == 0) {
                    if (!cursor_hidden) {
                        SDL_HideCursor();
                        cursor_hidden = true;
                    }
                } else {
                    if (cursor_hidden) {
                        SDL_ShowCursor();
                        cursor_hidden = false;
                    }
                    const SDL_SystemCursor sc = map_android_pointer_icon_to_sdl(icon_type);
                    const size_t idx = static_cast<size_t>(sc);
                    if (idx < system_cursors.size()) {
                        if (!system_cursors[idx]) {
                            system_cursors[idx] = SDL_CreateSystemCursor(sc);
                        }
                        if (system_cursors[idx]) {
                            SDL_SetCursor(system_cursors[idx]);
                        }
                    }
                }
            }
        }
        {
            runtime::ImeFocusRect rect{};
            bool apply_ime = false;
            std::string clip_out;
            bool apply_clip = false;
            uint32_t ctl_rw = 0, ctl_rh = 0;
            bool apply_ctl_resize = false;
            {
                std::lock_guard<std::mutex> lock(desktop_ui_mu);
                if (ime_rect_dirty) {
                    rect = pending_ime_rect;
                    ime_rect_dirty = false;
                    apply_ime = true;
                }
                if (outbound_clipboard_dirty) {
                    clip_out = pending_outbound_clipboard;
                    outbound_clipboard_dirty = false;
                    apply_clip = true;
                }
                if (ctl_resize_dirty) {
                    ctl_rw = pending_ctl_resize_w;
                    ctl_rh = pending_ctl_resize_h;
                    ctl_resize_dirty = false;
                    apply_ctl_resize = true;
                }
            }
            std::shared_ptr<PendingFileDialog> dialog_req;
            {
                std::lock_guard<std::mutex> lock(desktop_ui_mu);
                dialog_req = std::move(pending_file_dialog);
            }
            if (dialog_req) {
                active_file_dialogs.push_back(dialog_req);
                auto* holder = new std::shared_ptr<PendingFileDialog>(dialog_req);
                auto cb = [](void* userdata, const char* const* filelist, int /*filter*/) {
                    std::unique_ptr<std::shared_ptr<PendingFileDialog>> owned(
                            static_cast<std::shared_ptr<PendingFileDialog>*>(userdata));
                    auto req = *owned;
                    FileDialogResult res;
                    if (filelist == nullptr) {
                        const char* err = SDL_GetError();
                        const bool unsupported = err && (
                                std::strstr(err, "not built") != nullptr ||
                                std::strstr(err, "not supported") != nullptr ||
                                std::strstr(err, "unavailable") != nullptr);
                        res.handled = !unsupported;
                    } else {
                        res.handled = true;
                        for (int i = 0; filelist[i] != nullptr; ++i) {
                            res.paths.emplace_back(filelist[i]);
                        }
                    }
                    {
                        std::lock_guard<std::mutex> lk(req->mu);
                        if (!req->done) {
                            req->result = std::move(res);
                            req->done = true;
                        }
                    }
                    req->cv.notify_all();
                };
                if (dialog_req->mode == "save") {
                    const char* def_loc = dialog_req->default_name.empty()
                            ? nullptr : dialog_req->default_name.c_str();
                    SDL_ShowSaveFileDialog(cb, holder, window, nullptr, 0, def_loc);
                } else if (dialog_req->mode == "tree") {
                    SDL_ShowOpenFolderDialog(cb, holder, window, nullptr, false);
                } else {
                    const bool multi = (dialog_req->mode == "open_multiple");
                    SDL_ShowOpenFileDialog(cb, holder, window, nullptr, 0, nullptr, multi);
                }
            }
            if (apply_ctl_resize && freeform_mode && !is_dummy_driver && ctl_rw >= 240u && ctl_rh >= 240u) {
                const int target_win_w = std::max(180, static_cast<int>(std::lround(ctl_rw / base_px_per_pt)));
                const int target_win_h = std::max(180, static_cast<int>(std::lround(ctl_rh / base_px_per_pt)));
                last_dispatched_fb_w = ctl_rw;
                last_dispatched_fb_h = ctl_rh;
                has_pending_freeform_resize = false;
                if (resize_transition.is_active()) {
                    resize_transition.reset();
                    clear_transition_resources();
                }
                suppress_resize_echo_w = target_win_w;
                suppress_resize_echo_h = target_win_h;
                SDL_SetWindowSize(window, target_win_w, target_win_h);
                need_present = true;
            }
            if (apply_ime && !is_dummy_driver) {
                if (rect.right > rect.left && rect.bottom > rect.top) {
                    float wx0 = 0.0f, wy0 = 0.0f, wx1 = 0.0f, wy1 = 0.0f;
                    if (SDL_RenderCoordinatesToWindow(renderer, static_cast<float>(rect.left),
                                                      static_cast<float>(rect.top), &wx0, &wy0) &&
                        SDL_RenderCoordinatesToWindow(renderer, static_cast<float>(rect.right),
                                                      static_cast<float>(rect.bottom), &wx1, &wy1)) {
                        SDL_Rect area{};
                        area.x = static_cast<int>(std::lround(wx0));
                        area.y = static_cast<int>(std::lround(wy0));
                        area.w = std::max(1, static_cast<int>(std::lround(wx1 - wx0)));
                        area.h = std::max(1, static_cast<int>(std::lround(wy1 - wy0)));
                        SDL_SetTextInputArea(window, &area, 0);
                    }
                } else {
                    SDL_SetTextInputArea(window, nullptr, 0);
                }
            }
            if (apply_clip && !is_dummy_driver) {
                last_sdl_clipboard = clip_out;
                SDL_SetClipboardText(clip_out.c_str());
            }
        }

        // Dispatch coalesced Freeform window resize once its debounce window elapses.
        if (has_pending_freeform_resize && !window_minimized &&
            pal::host_monotonic_ns() >= freeform_resize_due_ns) {
            const int64_t dispatch_now_ns = pal::host_monotonic_ns();
            has_pending_freeform_resize = false;
            if (pending_freeform_w != last_dispatched_fb_w ||
                pending_freeform_h != last_dispatched_fb_h) {
                last_dispatched_fb_w = pending_freeform_w;
                last_dispatched_fb_h = pending_freeform_h;
                resize_transition.on_resize_dispatched(
                    dispatch_now_ns, pending_freeform_w, pending_freeform_h);
                InputCmd cmd;
                cmd.kind = InputCmd::Kind::ResizeDisplay;
                cmd.x1 = static_cast<int32_t>(pending_freeform_w);
                cmd.y1 = static_cast<int32_t>(pending_freeform_h);
                cmd.aux = 0;
                dispatcher.enqueue(std::move(cmd));
            }
        }

        // Propagate any asynchronous refresh-rate changes from native display sync (e.g. DisplayLink)
        // safely on the SDL main thread.
        float pending_hz = 0.0f;
        if (HostVsyncEngine::instance().consume_pending_rate_notification(&pending_hz)) {
            backend.notify_display_refresh_rate(pending_hz);
        }

        // Clear coalesced wake flag BEFORE copying the newest frame so a commit arriving
        // concurrently during copy_frame_if_newer() is guaranteed to schedule another wake.
        wake_pending.store(false, std::memory_order_release);

        uint64_t next_fid = last_frame_id;
        uint32_t w = fb_w;
        uint32_t h = fb_h;
        uint32_t stride = fb_w * 4u;
        bool got_new_frame = false;
        int64_t copy_start_ns = diag ? pal::host_monotonic_ns() : 0;
        int64_t copy_end_ns = 0;
        int64_t upload_start_ns = 0;
        int64_t upload_end_ns = 0;
        if (backend.copy_frame_if_newer(last_frame_id, &next_fid, &w, &h, &stride, &rgba_buf, &shared)) {
            got_new_frame = true;
            if (diag) copy_end_ns = pal::host_monotonic_ns();
            if (w != fb_w || h != fb_h) {
                fb_w = w;
                fb_h = h;
                SDL_DestroyTexture(texture);
                texture = nullptr;
                if (!SDL_SetRenderLogicalPresentation(renderer, static_cast<int>(fb_w), static_cast<int>(fb_h),
                                                       SDL_LOGICAL_PRESENTATION_LETTERBOX)) {
                    if (error) *error = std::string("SDL logical resize failed: ") + SDL_GetError();
                    ok = false;
                    break;
                }
                texture = SDL_CreateTexture(
                    renderer, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STREAMING,
                    static_cast<int>(fb_w), static_cast<int>(fb_h));
                if (!texture) {
                    ok = false;
                    if (error) *error = std::string("SDL_CreateTexture(resize) failed: ") + SDL_GetError();
                    break;
                }
                SDL_SetTextureScaleMode(texture, SDL_SCALEMODE_LINEAR);
            }
            if (diag) upload_start_ns = pal::host_monotonic_ns();
#if defined(__linux__)
            const bool direct_gpu_frame =
                shared.is_egl() && (!attempted_gl_presenter || gl_presenter != nullptr);
#else
            const bool direct_gpu_frame = shared.is_metal();
#endif
            if (!direct_gpu_frame) {
                upload_path = shared.is_egl() ? PresentPath::PresenterFallback : PresentPath::RgbaUpload;
                const auto* source = shared ? shared.pixels() : rgba_buf.data();
                if (!source || !SDL_UpdateTexture(texture, nullptr, source, static_cast<int>(stride))) {
                    if (error) *error = std::string("SDL_UpdateTexture failed: ") + SDL_GetError();
                    ok = false;
                    break;
                }
                shared = {};
            }
            if (diag) upload_end_ns = pal::host_monotonic_ns();
            last_frame_id = next_fid;
            const int64_t commit_obs_ns = pal::host_monotonic_ns();
            if (debug_hotkey_enabled) {
                const uint64_t skipped =
                    (last_presented_frame_id > 0 && last_frame_id > last_presented_frame_id + 1)
                        ? (last_frame_id - last_presented_frame_id - 1)
                        : 0;
                debug_overlay.record_android_frame(commit_obs_ns, last_frame_id, skipped);
            }
            resize_transition.on_frame_committed(
                commit_obs_ns, fb_w, fb_h, has_pending_freeform_resize);
            need_present = true;
        }

        if (debug_hotkey_enabled && !window_minimized) {
            const int64_t hud_now_ns = pal::host_monotonic_ns();
            if (hud_dirty) {
                refresh_debug_overlay(hud_now_ns, /*force=*/true);
                need_present = true;
            } else if (debug_visible &&
                       (hud_now_ns - last_hud_render_ns >= DebugOverlay::kBucketDurationNs)) {
                refresh_debug_overlay(hud_now_ns, /*force=*/false);
                need_present = true;
            }
        }

#if defined(ARTLET_SDL_TEST_DRIVER)
        const bool capture = poll_window_driver(window, renderer);
        need_present |= capture;
#else
        constexpr bool capture = false;
#endif
        if (need_present) {
            const int64_t present_start_ns = diag ? pal::host_monotonic_ns() : 0;
            if (!present_frame(capture)) {
                ok = false;
                break;
            }
            if (diag) {
                const int64_t present_return_ns = pal::host_monotonic_ns();
                SdlPresentSample sample;
                sample.frame_id = last_frame_id;
                sample.wake_received_ns = wake_ns;
                sample.copy_start_ns = got_new_frame ? copy_start_ns : 0;
                sample.copy_end_ns = got_new_frame ? copy_end_ns : 0;
                sample.upload_start_ns = got_new_frame ? upload_start_ns : 0;
                sample.upload_end_ns = got_new_frame ? upload_end_ns : 0;
                sample.present_start_ns = present_start_ns;
                sample.present_return_ns = present_return_ns;
                sample.new_frame = got_new_frame ? 1 : 0;
                if (got_new_frame && last_presented_frame_id > 0 &&
                    last_frame_id > last_presented_frame_id + 1) {
                    sample.superseded_frames = last_frame_id - last_presented_frame_id - 1;
                }
                tel.record_sdl_present(sample);
            }
            if (got_new_frame) {
                if (debug_hotkey_enabled) {
                    debug_overlay.record_frame_presented(pal::host_monotonic_ns());
                }
                last_presented_frame_id = last_frame_id;
            }
            artlet::startup::presented(last_frame_id, !presented);
            if (!presented && last_frame_id != 0) {
                int pixel_w = 0, pixel_h = 0;
                SDL_GetWindowSizeInPixels(window, &pixel_w, &pixel_h);
                std::fprintf(stderr, "[Artlet] SDL3 first frame video=%s renderer=%s pixels=%dx%d android=%ux%u\n",
                             SDL_GetCurrentVideoDriver(), SDL_GetRendererName(renderer),
                             pixel_w, pixel_h, fb_w, fb_h);
                presented = true;
            }
            need_present = false;
        }
    }

    // Unregister and drain in-flight frame-commit listener & display link BEFORE tearing down SDL.
    if (live_watch_registered) {
        SDL_RemoveEventWatch(live_resize_watch_cb, &live_watch_ctx);
        live_watch_registered = false;
    }
    if (window_minimized) {
        backend.set_display_paused(false);
    }
    if (native_vsync_source) {
        native_vsync_source->stop();
        native_vsync_source.reset();
    }
    frame_commit_sub.reset();
    file_dialog_closed.store(true, std::memory_order_release);
    set_file_dialog_handler(nullptr);
    {
        std::lock_guard<std::mutex> lock(desktop_ui_mu);
        if (pending_file_dialog) {
            active_file_dialogs.push_back(std::move(pending_file_dialog));
        }
    }
    for (auto& req : active_file_dialogs) {
        if (!req) continue;
        {
            std::lock_guard<std::mutex> lk(req->mu);
            if (!req->done) {
                req->result = {};
                req->done = true;
            }
        }
        req->cv.notify_all();
    }
    active_file_dialogs.clear();
    backend.set_pointer_icon_listener(nullptr);
    backend.set_ime_focus_rect_listener(nullptr);
    backend.set_clipboard_listener(nullptr);
    backend.set_display_resize_listener(nullptr);
    backend.set_app_icon_listener(nullptr);
    dispatcher.stop();
    clear_transition_resources();
    if (cursor_hidden) {
        SDL_ShowCursor();
    }
    for (SDL_Cursor*& c : system_cursors) {
        if (c) {
            SDL_DestroyCursor(c);
            c = nullptr;
        }
    }
    SDL_StopTextInput(window);
#if defined(__APPLE__)
    metal.reset();
#elif defined(__linux__)
    gl_presenter.reset();
#endif
    if (hud_texture) SDL_DestroyTexture(hud_texture);
    if (texture) SDL_DestroyTexture(texture);
    return ok;
}

}  // namespace artlet::gfx
