#include "runtime/art_jni.hpp"

#include <algorithm>
#include <cstring>
#include <type_traits>

#include "graphics/frame_telemetry.hpp"

namespace artlet::runtime {

namespace {

// Latest nodes take priority (e.g. a dialog over the activity).
const UiNode* find_node(const std::vector<UiNode>& nodes, const std::string& tag) {
    for (auto it = nodes.rbegin(); it != nodes.rend(); ++it) {
        if (it->test_tag == tag || it->node_id == tag || (!tag.empty() && it->text == tag)) {
            return &*it;
        }
    }
    return nullptr;
}

template <typename T>
auto to_jni_scalar(T v) {
    if constexpr (std::is_same_v<T, float>) {
        return static_cast<jfloat>(v);
    } else {
        return static_cast<jint>(v);
    }
}

gfx::InputKindTag input_kind_from_action(const char* action) {
    if (!action) return gfx::InputKindTag::Unknown;
    if (std::strcmp(action, "tap") == 0) return gfx::InputKindTag::Tap;
    if (std::strcmp(action, "touch") == 0) return gfx::InputKindTag::TouchDown;
    if (std::strcmp(action, "swipe") == 0) return gfx::InputKindTag::Swipe;
    if (std::strcmp(action, "scroll") == 0) return gfx::InputKindTag::Swipe;
    if (std::strcmp(action, "pinch") == 0) return gfx::InputKindTag::Swipe;
    if (std::strcmp(action, "mouse-button") == 0) return gfx::InputKindTag::Tap;
    if (std::strcmp(action, "multi-touch") == 0) return gfx::InputKindTag::TouchDown;
    if (std::strcmp(action, "long-press") == 0) return gfx::InputKindTag::LongPress;
    if (std::strcmp(action, "key") == 0) return gfx::InputKindTag::Key;
    if (std::strcmp(action, "text") == 0) return gfx::InputKindTag::Text;
    return gfx::InputKindTag::Unknown;
}

}  // namespace

template <typename... Args>
artlet_status_t ArtRuntimeBackend::dispatch_input_tagged(const char* method, const char* signature,
                                                         const char* action, bool interactive,
                                                         int64_t received_ns, uint64_t* out_input_seq,
                                                         std::string* error, Args... args) {
    BootstrapCall call(*this, error);
    if (!call.env) return call.status;
    auto mid = call.method(method, signature, error);
    if (!mid) return ARTLET_ERR_EXECUTION;

    auto& tel = gfx::FrameTelemetry::instance();
    const bool diag = tel.enabled();
    const int64_t recv_ns = diag ? (received_ns > 0 ? received_ns : pal::host_monotonic_ns()) : 0;

    uint64_t seq;
    {
        std::lock_guard lock(mu_);
        seq = ++input_seq_;
    }
    // Java owns acknowledging `seq` once dispatch succeeds (either via covering framebuffer commit
    // or explicit clean/no-op ack). On JNI failure, exception, or timeout, release `seq` here so
    // future wait-idle calls are never permanently blocked by a failed input.
    bool java_owns_seq = false;
    struct InputErrorAckGuard {
        ArtRuntimeBackend& self;
        uint64_t seq;
        bool& java_owns;
        ~InputErrorAckGuard() {
            if (!java_owns) {
                self.on_java_ack_input_seq(seq);
            }
        }
    } guard{*this, seq, java_owns_seq};

    if (diag) {
        tel.record_input_received(
            seq,
            interactive ? gfx::InputSourceTag::SdlInteractive : gfx::InputSourceTag::ControlRpc,
            input_kind_from_action(action),
            recv_ns);
    }

    jboolean ok;
    if constexpr (sizeof...(Args) == 1 && (std::is_same_v<Args, const char*> && ...)) {
        jstring text = call.env->NewStringUTF(args...);
        if (call.exception("failed to create input text", error)) return ARTLET_ERR_EXECUTION;
        ok = call.env->CallStaticBooleanMethod(call.cls, mid, text, static_cast<jlong>(seq));
        call.env->DeleteLocalRef(text);
    } else {
        ok = call.env->CallStaticBooleanMethod(call.cls, mid, to_jni_scalar(args)...,
                                               static_cast<jlong>(seq));
    }
    if (diag) {
        tel.record_input_dispatched(seq, pal::host_monotonic_ns());
    }
    if (call.exception("exception while dispatching input", nullptr)) {
        if (error) *error = std::string("exception while dispatching ") + action;
        return ARTLET_ERR_EXECUTION;
    }
    if (!ok) {
        std::lock_guard lock(mu_);
        if (uncaught_error_count_ > 0 && !last_error_.empty()) {
            if (error) *error = "app uncaught exception: " + last_error_;
            return ARTLET_ERR_EXECUTION;
        }
        if (error) *error = std::string(action) + " dispatch failed or timed out on main Looper";
        return ARTLET_ERR_TIMEOUT;
    }
    java_owns_seq = true;
    if (out_input_seq) *out_input_seq = seq;
    return ARTLET_OK;
}

template <typename... Args>
artlet_status_t ArtRuntimeBackend::dispatch_input(const char* method, const char* signature,
                                                    const char* action, uint64_t* out_input_seq,
                                                    std::string* error, Args... args) {
    return dispatch_input_tagged(method, signature, action, /*interactive=*/false, 0,
                                 out_input_seq, error, args...);
}

artlet_status_t ArtRuntimeBackend::tap(int32_t x, int32_t y, uint64_t* out_input_seq, std::string* error) {
    return dispatch_input("dispatchTap", "(IIJ)Z", "tap", out_input_seq, error, x, y);
}

artlet_status_t ArtRuntimeBackend::touch(TouchAction action,
                                           int32_t x,
                                           int32_t y,
                                           uint64_t* out_input_seq,
                                           std::string* error) {
    return dispatch_input("dispatchTouchEvent", "(IIIJ)Z", "touch", out_input_seq, error, action, x, y);
}

artlet_status_t ArtRuntimeBackend::swipe(int32_t x1,
                                           int32_t y1,
                                           int32_t x2,
                                           int32_t y2,
                                           int32_t duration_ms,
                                           uint64_t* out_input_seq,
                                           std::string* error) {
    return dispatch_input("dispatchSwipe", "(IIIIIJ)Z", "swipe", out_input_seq, error,
                          x1, y1, x2, y2, duration_ms > 0 ? duration_ms : 300);
}

artlet_status_t ArtRuntimeBackend::long_press(int32_t x,
                                                int32_t y,
                                                int32_t duration_ms,
                                                uint64_t* out_input_seq,
                                                std::string* error) {
    return dispatch_input("dispatchLongPress", "(IIIJ)Z", "long-press", out_input_seq, error,
                          x, y, duration_ms > 0 ? duration_ms : 650);
}

artlet_status_t ArtRuntimeBackend::key(int32_t keycode, uint64_t* out_input_seq, std::string* error) {
    return dispatch_input("dispatchKey", "(IJ)Z", "key", out_input_seq, error, keycode);
}

artlet_status_t ArtRuntimeBackend::text(const std::string& text,
                                          uint64_t* out_input_seq,
                                          std::string* error) {
    return dispatch_input("dispatchText", "(Ljava/lang/String;J)Z", "text", out_input_seq, error,
                          text.c_str());
}

artlet_status_t ArtRuntimeBackend::clear_text(uint64_t* out_input_seq, std::string* error) {
    BootstrapCall call(*this, error);
    if (!call.env) return call.status;
    auto mid = call.method("dispatchClearText", "(J)Ljava/lang/String;", error);
    if (!mid) return ARTLET_ERR_EXECUTION;

    uint64_t seq = 0;
    {
        std::lock_guard lock(mu_);
        seq = ++input_seq_;
    }
    bool java_owns_seq = false;
    struct ClearAckGuard {
        ArtRuntimeBackend& self;
        uint64_t seq;
        bool& java_owns;
        ~ClearAckGuard() {
            if (!java_owns) self.on_java_ack_input_seq(seq);
        }
    } guard{*this, seq, java_owns_seq};

    auto jres = static_cast<jstring>(
        call.env->CallStaticObjectMethod(call.cls, mid, static_cast<jlong>(seq)));
    if (call.exception("exception while dispatching clear-text", error)) {
        return ARTLET_ERR_EXECUTION;
    }
    std::string res = art::to_string(call.env, jres);
    if (jres) call.env->DeleteLocalRef(jres);
    if (res == "ok") {
        java_owns_seq = true;
        if (out_input_seq) *out_input_seq = seq;
        return ARTLET_OK;
    }
    if (res == "timeout") {
        if (error) *error = "clear-text dispatch timed out on main Looper";
        return ARTLET_ERR_TIMEOUT;
    }
    if (res == "clear_failed_or_unsupported") {
        java_owns_seq = true;
        if (error) *error = "failed to clear text: focused editor is missing, disabled, or does not support clearing";
        return ARTLET_ERR_EXECUTION;
    }
    if (error) {
        std::lock_guard lock(mu_);
        if (uncaught_error_count_ > 0 && !last_error_.empty()) {
            *error = "app uncaught exception: " + last_error_;
        } else {
            *error = "clear-text failed: " + (res.empty() ? "unknown error" : res);
        }
    }
    return ARTLET_ERR_EXECUTION;
}

artlet_status_t ArtRuntimeBackend::ime_action(int32_t action_id,
                                                uint64_t* out_input_seq,
                                                std::string* error) {
    BootstrapCall call(*this, error);
    if (!call.env) return call.status;
    auto mid = call.method("dispatchImeAction", "(IJ)Ljava/lang/String;", error);
    if (!mid) return ARTLET_ERR_EXECUTION;

    uint64_t seq = 0;
    {
        std::lock_guard lock(mu_);
        seq = ++input_seq_;
    }
    bool java_owns_seq = false;
    struct ImeAckGuard {
        ArtRuntimeBackend& self;
        uint64_t seq;
        bool& java_owns;
        ~ImeAckGuard() {
            if (!java_owns) self.on_java_ack_input_seq(seq);
        }
    } guard{*this, seq, java_owns_seq};

    auto jres = static_cast<jstring>(call.env->CallStaticObjectMethod(
        call.cls, mid, static_cast<jint>(action_id), static_cast<jlong>(seq)));
    if (call.exception("exception while dispatching ime-action", error)) {
        return ARTLET_ERR_EXECUTION;
    }
    std::string res = art::to_string(call.env, jres);
    if (jres) call.env->DeleteLocalRef(jres);
    if (res == "ok") {
        java_owns_seq = true;
        if (out_input_seq) *out_input_seq = seq;
        return ARTLET_OK;
    }
    if (res == "timeout") {
        if (error) *error = "ime-action dispatch timed out on main Looper";
        return ARTLET_ERR_TIMEOUT;
    }
    if (res == "no_focused_editor_or_unsupported") {
        java_owns_seq = true;
        if (error) *error = "ime-action failed: no enabled focused editor or action not handled";
        return ARTLET_ERR_EXECUTION;
    }
    if (error) {
        std::lock_guard lock(mu_);
        if (uncaught_error_count_ > 0 && !last_error_.empty()) {
            *error = "app uncaught exception: " + last_error_;
        } else {
            *error = "ime-action failed: " + (res.empty() ? "unknown error" : res);
        }
    }
    return ARTLET_ERR_EXECUTION;
}

artlet_status_t ArtRuntimeBackend::touch_interactive(TouchAction action,
                                                     int32_t x,
                                                     int32_t y,
                                                     int64_t received_ns,
                                                     uint64_t* out_input_seq,
                                                     std::string* error) {
    return dispatch_input_tagged("dispatchInteractiveTouchEvent", "(IIIJ)Z", "touch",
                                 /*interactive=*/true, received_ns, out_input_seq, error,
                                 action, x, y);
}

artlet_status_t ArtRuntimeBackend::swipe_interactive(int32_t x1,
                                                     int32_t y1,
                                                     int32_t x2,
                                                     int32_t y2,
                                                     int32_t duration_ms,
                                                     int64_t received_ns,
                                                     uint64_t* out_input_seq,
                                                     std::string* error) {
    return dispatch_input_tagged("dispatchInteractiveSwipe", "(IIIIIJ)Z", "swipe",
                                 /*interactive=*/true, received_ns, out_input_seq, error,
                                 x1, y1, x2, y2, duration_ms > 0 ? duration_ms : 160);
}

artlet_status_t ArtRuntimeBackend::key_interactive(int32_t keycode,
                                                   int64_t received_ns,
                                                   uint64_t* out_input_seq,
                                                   std::string* error) {
    return dispatch_input_tagged("dispatchInteractiveKey", "(IJ)Z", "key",
                                 /*interactive=*/true, received_ns, out_input_seq, error,
                                 keycode);
}

artlet_status_t ArtRuntimeBackend::text_interactive(const std::string& text_value,
                                                    int64_t received_ns,
                                                    uint64_t* out_input_seq,
                                                    std::string* error) {
    return dispatch_input_tagged("dispatchInteractiveText", "(Ljava/lang/String;J)Z", "text",
                                 /*interactive=*/true, received_ns, out_input_seq, error,
                                 text_value.c_str());
}

artlet_status_t ArtRuntimeBackend::hover_interactive(HoverAction action,
                                                     int32_t x,
                                                     int32_t y,
                                                     int32_t button_state,
                                                     int32_t meta_state,
                                                     std::string* error) {
    BootstrapCall call(*this, error);
    if (!call.env) return call.status;
    auto mid = call.method("dispatchInteractiveHover", "(IIIII)Z", error);
    if (!mid) return ARTLET_ERR_EXECUTION;
    jboolean ok = call.env->CallStaticBooleanMethod(
        call.cls, mid, static_cast<jint>(action), static_cast<jint>(x), static_cast<jint>(y),
        static_cast<jint>(button_state), static_cast<jint>(meta_state));
    if (call.exception("exception while dispatching hover", error)) return ARTLET_ERR_EXECUTION;
    return ok ? ARTLET_OK : ARTLET_ERR_TIMEOUT;
}

artlet_status_t ArtRuntimeBackend::scroll_interactive(int32_t x,
                                                      int32_t y,
                                                      float h_scroll,
                                                      float v_scroll,
                                                      int32_t meta_state,
                                                      int64_t received_ns,
                                                      uint64_t* out_input_seq,
                                                      std::string* error) {
    return dispatch_input_tagged("dispatchInteractiveScroll", "(IIFFIJ)Z", "scroll",
                                 /*interactive=*/true, received_ns, out_input_seq, error,
                                 x, y, h_scroll, v_scroll, meta_state);
}

artlet_status_t ArtRuntimeBackend::mouse_button_interactive(MouseButtonAction action,
                                                            int32_t android_button,
                                                            int32_t x,
                                                            int32_t y,
                                                            int32_t button_state,
                                                            int32_t meta_state,
                                                            int64_t received_ns,
                                                            uint64_t* out_input_seq,
                                                            std::string* error) {
    return dispatch_input_tagged("dispatchInteractiveMouseButton", "(IIIIIIJ)Z", "mouse-button",
                                 /*interactive=*/true, received_ns, out_input_seq, error,
                                 static_cast<int32_t>(action), android_button, x, y, button_state, meta_state);
}

artlet_status_t ArtRuntimeBackend::multi_touch_interactive(TouchAction action,
                                                           int32_t x0,
                                                           int32_t y0,
                                                           int32_t x1,
                                                           int32_t y1,
                                                           int32_t meta_state,
                                                           int64_t received_ns,
                                                           uint64_t* out_input_seq,
                                                           std::string* error) {
    return dispatch_input_tagged("dispatchInteractiveMultiTouch", "(IIIIIIJ)Z", "multi-touch",
                                 /*interactive=*/true, received_ns, out_input_seq, error,
                                 static_cast<int32_t>(action), x0, y0, x1, y1, meta_state);
}

artlet_status_t ArtRuntimeBackend::pinch_interactive(int32_t cx,
                                                     int32_t cy,
                                                     float scale_delta,
                                                     int32_t meta_state,
                                                     int64_t received_ns,
                                                     uint64_t* out_input_seq,
                                                     std::string* error) {
    return dispatch_input_tagged("dispatchInteractivePinch", "(IIFIJ)Z", "pinch",
                                 /*interactive=*/true, received_ns, out_input_seq, error,
                                 cx, cy, scale_delta, meta_state);
}

artlet_status_t ArtRuntimeBackend::key_event_interactive(KeyAction action,
                                                         int32_t keycode,
                                                         int32_t meta_state,
                                                         int32_t repeat_count,
                                                         int64_t received_ns,
                                                         uint64_t* out_input_seq,
                                                         std::string* error) {
    return dispatch_input_tagged("dispatchInteractiveKeyEvent", "(IIIIJ)Z", "key",
                                 /*interactive=*/true, received_ns, out_input_seq, error,
                                 static_cast<int32_t>(action), keycode, meta_state, repeat_count);
}

artlet_status_t ArtRuntimeBackend::text_composition_interactive(const std::string& text_value,
                                                                int32_t cursor_start,
                                                                int32_t selection_len,
                                                                int64_t received_ns,
                                                                uint64_t* out_input_seq,
                                                                std::string* error) {
    BootstrapCall call(*this, error);
    if (!call.env) return call.status;
    auto mid = call.method("dispatchInteractiveTextComposition", "(Ljava/lang/String;IIJ)Z", error);
    if (!mid) return ARTLET_ERR_EXECUTION;

    auto& tel = gfx::FrameTelemetry::instance();
    const bool diag = tel.enabled();
    const int64_t recv_ns = diag ? (received_ns > 0 ? received_ns : pal::host_monotonic_ns()) : 0;

    uint64_t seq;
    {
        std::lock_guard lock(mu_);
        seq = ++input_seq_;
    }
    bool java_owns_seq = false;
    struct ErrorAckGuard {
        ArtRuntimeBackend& self;
        uint64_t seq;
        bool& java_owns;
        ~ErrorAckGuard() {
            if (!java_owns) self.on_java_ack_input_seq(seq);
        }
    } guard{*this, seq, java_owns_seq};

    if (diag) {
        tel.record_input_received(seq, gfx::InputSourceTag::SdlInteractive,
                                  gfx::InputKindTag::Text, recv_ns);
    }
    jstring jtext = call.env->NewStringUTF(text_value.c_str());
    if (call.exception("failed to create composition text", error)) return ARTLET_ERR_EXECUTION;
    jboolean ok = call.env->CallStaticBooleanMethod(
        call.cls, mid, jtext, static_cast<jint>(cursor_start), static_cast<jint>(selection_len),
        static_cast<jlong>(seq));
    call.env->DeleteLocalRef(jtext);
    if (diag) {
        tel.record_input_dispatched(seq, pal::host_monotonic_ns());
    }
    if (call.exception("exception while dispatching text composition", error)) {
        return ARTLET_ERR_EXECUTION;
    }
    if (!ok) {
        if (error) *error = "text composition dispatch failed or timed out";
        return ARTLET_ERR_TIMEOUT;
    }
    java_owns_seq = true;
    if (out_input_seq) *out_input_seq = seq;
    return ARTLET_OK;
}

artlet_status_t ArtRuntimeBackend::node_center(const std::string& tag, int32_t* x, int32_t* y,
                                    std::string* error) {
    std::vector<UiNode> nodes;
    auto status = dump_tree(false, &nodes, error);
    if (status != ARTLET_OK) return status;
    const UiNode* node = find_node(nodes, tag);
    if (!node) {
        if (error) *error = "no visible UI node matched tag: " + tag;
        return ARTLET_ERR_NOT_FOUND;
    }
    *x = (node->left + node->right) / 2;
    *y = (node->top + node->bottom) / 2;
    return ARTLET_OK;
}

artlet_status_t ArtRuntimeBackend::tap_tag(const std::string& tag,
                                             uint64_t* out_input_seq,
                                             std::string* error) {
    int32_t x, y;
    auto status = node_center(tag, &x, &y, error);
    if (status != ARTLET_OK) return status;
    return tap(x, y, out_input_seq, error);
}

artlet_status_t ArtRuntimeBackend::long_press_tag(const std::string& tag,
                                                    int32_t duration_ms,
                                                    uint64_t* out_input_seq,
                                                    std::string* error) {
    int32_t x, y;
    auto status = node_center(tag, &x, &y, error);
    if (status != ARTLET_OK) return status;
    return long_press(x, y, duration_ms, out_input_seq, error);
}

artlet_status_t ArtRuntimeBackend::scroll(const std::string& tag,
                                            const std::string& direction,
                                            int32_t distance_px,
                                            int32_t duration_ms,
                                            uint64_t* out_input_seq,
                                            std::string* error) {
    if (direction != "down" && direction != "up" && direction != "left" && direction != "right") {
        if (error) *error = "invalid scroll direction: " + direction + " (expected down|up|left|right)";
        return ARTLET_ERR_INVALID_ARG;
    }

    std::vector<UiNode> nodes;
    if (!tag.empty()) {
        auto status = dump_tree(false, &nodes, error);
        if (status != ARTLET_OK) return status;
    }
    int32_t left = 0;
    int32_t top = 0;
    int32_t right = 0;
    int32_t bottom = 0;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!running_ || !fb_.valid()) {
            if (error) *error = "live APK runtime is not running";
            return ARTLET_ERR_UNSUPPORTED;
        }
        const int32_t fb_w = static_cast<int32_t>(fb_.width());
        const int32_t fb_h = static_cast<int32_t>(fb_.height());
        if (tag.empty()) {
            left = 0;
            top = 0;
            right = fb_w;
            bottom = fb_h;
        } else {
            const UiNode* node = find_node(nodes, tag);
            if (!node) {
                if (error) *error = "no visible UI node matched tag: " + tag;
                return ARTLET_ERR_NOT_FOUND;
            }
            left = std::clamp(node->left, 0, fb_w);
            top = std::clamp(node->top, 0, fb_h);
            right = std::clamp(node->right, 0, fb_w);
            bottom = std::clamp(node->bottom, 0, fb_h);
        }
    }

    const int32_t w = right - left;
    const int32_t h = bottom - top;
    if (w <= 4 || h <= 4) {
        if (error) *error = "scroll target bounds too small";
        return ARTLET_ERR_INVALID_ARG;
    }

    const int32_t cx = left + w / 2;
    const int32_t cy = top + h / 2;
    const int32_t pad_x = std::max(8, std::min(32, w / 10));
    const int32_t pad_y = std::max(8, std::min(32, h / 10));
    const int32_t min_x = std::min(right - 1, left + pad_x);
    const int32_t max_x = std::max(min_x, right - pad_x);
    const int32_t min_y = std::min(bottom - 1, top + pad_y);
    const int32_t max_y = std::max(min_y, bottom - pad_y);

    int32_t x1 = cx, y1 = cy, x2 = cx, y2 = cy;
    if (direction == "down" || direction == "up") {
        const int32_t avail = std::max(1, max_y - min_y);
        const int32_t dist = distance_px > 0 ? std::min(distance_px, avail) : std::max(1, (avail * 85) / 100);
        if (direction == "down") {
            // Scroll down reveals lower content -> finger drags upward.
            y1 = std::min(max_y, cy + dist / 2);
            y2 = std::max(min_y, y1 - dist);
        } else {
            // Scroll up reveals higher content -> finger drags downward.
            y1 = std::max(min_y, cy - dist / 2);
            y2 = std::min(max_y, y1 + dist);
        }
    } else {
        const int32_t avail = std::max(1, max_x - min_x);
        const int32_t dist = distance_px > 0 ? std::min(distance_px, avail) : std::max(1, (avail * 85) / 100);
        if (direction == "right") {
            // Scroll right reveals content to the right -> finger drags leftward.
            x1 = std::min(max_x, cx + dist / 2);
            x2 = std::max(min_x, x1 - dist);
        } else {
            // Scroll left reveals content to the left -> finger drags rightward.
            x1 = std::max(min_x, cx - dist / 2);
            x2 = std::min(max_x, x1 + dist);
        }
    }

    int32_t dur = duration_ms > 0 ? duration_ms : 320;
    return swipe(x1, y1, x2, y2, dur, out_input_seq, error);
}

artlet_status_t ArtRuntimeBackend::resize_display(uint32_t width,
                                                  uint32_t height,
                                                  uint32_t dpi,
                                                  bool interactive,
                                                  DisplayResizeResult* out_result,
                                                  std::string* error) {
    if (width < 240u || width > 4096u || height < 240u || height > 4096u) {
        if (error) *error = "display width and height must be between 240 and 4096";
        return ARTLET_ERR_INVALID_ARG;
    }
    if (dpi != 0u && (dpi < 120u || dpi > 640u)) {
        if (error) *error = "display dpi must be 0 (keep current) or between 120 and 640";
        return ARTLET_ERR_INVALID_ARG;
    }

    BootstrapCall call(*this, error);
    if (!call.env) return call.status;
    auto mid = call.method("resizeDisplay", "(IIIZZJ)Ljava/lang/String;", error);
    if (!mid) return ARTLET_ERR_EXECUTION;

    uint64_t seq = 0;
    if (!interactive) {
        std::lock_guard<std::mutex> lock(mu_);
        seq = ++input_seq_;
    }

    auto jmode = static_cast<jstring>(call.env->CallStaticObjectMethod(
        call.cls,
        mid,
        static_cast<jint>(width),
        static_cast<jint>(height),
        static_cast<jint>(dpi),
        JNI_TRUE,  // enableFreeform
        interactive ? JNI_TRUE : JNI_FALSE,
        static_cast<jlong>(seq)));
    if (call.exception("exception while resizing display", error)) {
        return ARTLET_ERR_EXECUTION;
    }
    std::string mode = art::to_string(call.env, jmode);
    if (jmode) call.env->DeleteLocalRef(jmode);
    if (mode.empty()) {
        if (error) *error = "display resize failed or timed out";
        return ARTLET_ERR_TIMEOUT;
    }

    DisplayResizeResult res;
    {
        std::lock_guard<std::mutex> lock(mu_);
        res.width = display_width_;
        res.height = display_height_;
        res.dpi = display_dpi_;
        res.freeform = freeform_mode_;
        res.handles_resize_in_place = handles_resize_in_place_;
    }
    res.mode = mode;
    res.input_sequence = seq;
    if (out_result) {
        *out_result = res;
    }

    if (!interactive) {
        DisplayResizeListener cb;
        {
            std::lock_guard<std::mutex> lock(listener_mu_);
            cb = display_resize_listener_;
        }
        if (cb) {
            cb(res.width, res.height, res.dpi, /*from_ctl=*/true);
        }
    }
    return ARTLET_OK;
}

}  // namespace artlet::runtime
