#include "adb/scrcpy_bridge.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "adb/adb_device_server.hpp"
#include "adb/h264_ipcm.hpp"
#include "media/video_codec.hpp"
#include "graphics/frame_commit_hub.hpp"
#include "graphics/shared_frame.hpp"
#include "platform/pal.hpp"
#include "runtime/backend.hpp"

namespace artlet::adb {
namespace {

constexpr uint32_t kCodecIdH264 = 0x68323634u;  // "h264"

// scrcpy 3.x frame flags: bit 63 = config, bit 62 = keyframe.
constexpr uint64_t kV3PacketFlagConfig = 1ULL << 63;
constexpr uint64_t kV3PacketFlagKeyFrame = 1ULL << 62;
constexpr uint64_t kV3PtsMask = (1ULL << 62) - 1ULL;

// scrcpy 4.x frame flags: bit 63 = session header, bit 62 = config, bit 61 = keyframe.
constexpr uint32_t kV4SessionFlagHi = 0x80000000u;
constexpr uint64_t kV4PacketFlagConfig = 1ULL << 62;
constexpr uint64_t kV4PacketFlagKeyFrame = 1ULL << 61;
constexpr uint64_t kV4PtsMask = (1ULL << 61) - 1ULL;

// scrcpy 3.x / 4.x ControlMessage types (verified against ControlMessage.java / control_msg.h).
constexpr uint8_t kCtrlInjectKeycode = 0;
constexpr uint8_t kCtrlInjectText = 1;
constexpr uint8_t kCtrlInjectTouch = 2;
constexpr uint8_t kCtrlInjectScroll = 3;
constexpr uint8_t kCtrlBackOrScreenOn = 4;
constexpr uint8_t kCtrlExpandNotif = 5;
constexpr uint8_t kCtrlExpandSettings = 6;
constexpr uint8_t kCtrlCollapsePanels = 7;
constexpr uint8_t kCtrlGetClipboard = 8;
constexpr uint8_t kCtrlSetClipboard = 9;
constexpr uint8_t kCtrlSetDisplayPower = 10;
constexpr uint8_t kCtrlRotateDevice = 11;
constexpr uint8_t kCtrlUhidCreate = 12;
constexpr uint8_t kCtrlUhidInput = 13;
constexpr uint8_t kCtrlUhidDestroy = 14;
constexpr uint8_t kCtrlOpenHardKbd = 15;
constexpr uint8_t kCtrlStartApp = 16;
constexpr uint8_t kCtrlResetVideo = 17;
constexpr uint8_t kCtrlCameraSetTorch = 18;
constexpr uint8_t kCtrlCameraZoomIn = 19;
constexpr uint8_t kCtrlCameraZoomOut = 20;
constexpr uint8_t kCtrlResizeDisplay = 21;
constexpr uint8_t kCtrlScanFile = 22;

constexpr uint8_t kDevMsgClipboard = 0;
constexpr uint8_t kDevMsgAckClipboard = 1;

struct ScrcpyOptions {
    std::string client_version = "3.1";
    bool protocol_v4 = false;
    int32_t scid = -1;
    bool tunnel_forward = false;
    bool video = true;
    bool audio = true;
    bool control = true;
    bool send_device_meta = true;
    bool send_stream_meta = true;
    bool send_frame_meta = true;
    bool send_dummy_byte = true;
    bool raw_stream = false;
    uint32_t max_size = 0;
    // 0.0 = unthrottled (follow Artlet VSync cadence directly: 60/120/240 Hz).
    double max_fps = 0.0;
    int bit_rate = 8'000'000;
};

uint32_t parse_major_version(const std::string& ver) {
    if (ver.empty()) return 3u;
    char* end = nullptr;
    unsigned long major = std::strtoul(ver.c_str(), &end, 10);
    if (end == ver.c_str()) return 3u;
    return static_cast<uint32_t>(major);
}

bool parse_bool(const std::string& v, bool fallback) {
    if (v == "true" || v == "1") return true;
    if (v == "false" || v == "0") return false;
    return fallback;
}

ScrcpyOptions parse_scrcpy_options(const std::vector<std::string>& argv) {
    ScrcpyOptions opt;
    size_t idx = 0;
    for (size_t i = 0; i < argv.size(); ++i) {
        if (argv[i] == "com.genymobile.scrcpy.Server") {
            idx = i + 1;
            break;
        }
    }
    if (idx < argv.size() && argv[idx].find('=') == std::string::npos) {
        opt.client_version = argv[idx++];
    }
    opt.protocol_v4 = (parse_major_version(opt.client_version) >= 4u);
    for (; idx < argv.size(); ++idx) {
        const size_t eq = argv[idx].find('=');
        if (eq == std::string::npos) continue;
        const std::string k = argv[idx].substr(0, eq);
        const std::string v = argv[idx].substr(eq + 1);
        if (k == "scid") {
            opt.scid = static_cast<int32_t>(std::strtol(v.c_str(), nullptr, 16));
        } else if (k == "tunnel_forward") {
            opt.tunnel_forward = parse_bool(v, false);
        } else if (k == "video") {
            opt.video = parse_bool(v, true);
        } else if (k == "audio") {
            opt.audio = parse_bool(v, true);
        } else if (k == "control") {
            opt.control = parse_bool(v, true);
        } else if (k == "send_device_meta") {
            opt.send_device_meta = parse_bool(v, true);
        } else if (k == "send_codec_meta" || k == "send_stream_meta") {
            opt.send_stream_meta = parse_bool(v, true);
        } else if (k == "send_frame_meta") {
            opt.send_frame_meta = parse_bool(v, true);
        } else if (k == "send_dummy_byte") {
            opt.send_dummy_byte = parse_bool(v, true);
        } else if (k == "raw_stream") {
            opt.raw_stream = parse_bool(v, false);
        } else if (k == "max_size") {
            opt.max_size = static_cast<uint32_t>(std::strtoul(v.c_str(), nullptr, 10));
        } else if (k == "video_bit_rate" || k == "bit_rate") {
            long rate = std::strtol(v.c_str(), nullptr, 10);
            if (rate > 0 && rate <= 200'000'000) opt.bit_rate = static_cast<int>(rate);
        } else if (k == "max_fps") {
            double fps = std::strtod(v.c_str(), nullptr);
            if (fps >= 1.0 && fps <= 360.0) opt.max_fps = fps;
        }
    }
    if (opt.raw_stream) {
        opt.send_device_meta = false;
        opt.send_stream_meta = false;
        opt.send_frame_meta = false;
        opt.send_dummy_byte = false;
    }
    return opt;
}

std::string build_socket_name(int32_t scid) {
    if (scid == -1) return "scrcpy";
    char buf[32];
    std::snprintf(buf, sizeof(buf), "scrcpy_%08x", static_cast<unsigned>(scid));
    return buf;
}

void put_be32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[3] = static_cast<uint8_t>(v & 0xFFu);
}

void put_be64(uint8_t* p, uint64_t v) {
    put_be32(p, static_cast<uint32_t>(v >> 32));
    put_be32(p + 4, static_cast<uint32_t>(v & 0xFFFFFFFFu));
}

uint16_t get_be16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

int16_t get_be_i16(const uint8_t* p) {
    return static_cast<int16_t>(get_be16(p));
}

uint32_t get_be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

int32_t get_be_i32(const uint8_t* p) {
    return static_cast<int32_t>(get_be32(p));
}

uint64_t get_be64(const uint8_t* p) {
    return (static_cast<uint64_t>(get_be32(p)) << 32) | get_be32(p + 4);
}

float i16fp_to_float(int16_t v) {
    if (v == 32767) return 1.0f;
    return static_cast<float>(v) / 32768.0f;
}

void compute_output_dimensions(uint32_t src_w,
                               uint32_t src_h,
                               uint32_t max_size,
                               uint32_t* out_w,
                               uint32_t* out_h) {
    uint32_t w = std::max<uint32_t>(16u, src_w & ~1u);
    uint32_t h = std::max<uint32_t>(16u, src_h & ~1u);
    if (max_size > 0 && (w > max_size || h > max_size)) {
        const double scale = static_cast<double>(max_size) / static_cast<double>(std::max(w, h));
        w = std::max<uint32_t>(16u, static_cast<uint32_t>(std::lround(w * scale)) & ~7u);
        h = std::max<uint32_t>(16u, static_cast<uint32_t>(std::lround(h * scale)) & ~7u);
        if (w < 16u) w = 16u;
        if (h < 16u) h = 16u;
    }
    *out_w = w;
    *out_h = h;
}

struct ControlSharedState {
    std::atomic<uint32_t> fb_w{runtime::kDefaultDisplayWidth};
    std::atomic<uint32_t> fb_h{runtime::kDefaultDisplayHeight};
    std::atomic<bool> reset_video{false};
    std::atomic<bool> client_resized{false};
    std::atomic<bool> stop{false};
    std::mutex clip_mu;
    std::string last_clipboard;

    std::mutex frame_mu;
    std::condition_variable frame_cv;
    uint64_t latest_fid = 0;
    bool commit_events_seen = false;

    void on_frame_committed(uint64_t fid) {
        {
            std::lock_guard<std::mutex> lock(frame_mu);
            commit_events_seen = true;
            if (fid > latest_fid) latest_fid = fid;
        }
        frame_cv.notify_one();
    }

    void request_reset_video() {
        {
            std::lock_guard<std::mutex> lock(frame_mu);
            reset_video.store(true, std::memory_order_release);
        }
        frame_cv.notify_one();
    }

    void request_stop() {
        {
            std::lock_guard<std::mutex> lock(frame_mu);
            stop.store(true, std::memory_order_release);
        }
        frame_cv.notify_all();
    }

    bool has_commit_events() {
        std::lock_guard<std::mutex> lock(frame_mu);
        return commit_events_seen;
    }

    template <typename Pred>
    void wait_for_signal_us(int64_t timeout_us, Pred&& pred) {
        std::unique_lock<std::mutex> lock(frame_mu);
        frame_cv.wait_for(lock, std::chrono::microseconds(std::max<int64_t>(100LL, timeout_us)),
                          [&]() { return pred(latest_fid); });
    }
};

// Async input dispatcher that coalesces high-rate TouchMove, HoverMove, Scroll, and
// ClipboardSync events so 125-1000 Hz desktop mouse streams never stall control packet
// reading or flood Android's Main Looper.
class ScrcpyInputDispatcher {
public:
    struct Cmd {
        enum class Kind {
            TouchDown,
            TouchMove,
            TouchUp,
            TouchCancel,
            HoverEnter,
            HoverMove,
            HoverExit,
            MouseButton,
            Scroll,
            KeyEvent,
            Text,
            ClipboardSync,
            ResizeDisplay,
        };
        Kind kind = Kind::TouchMove;
        int32_t x = 0;
        int32_t y = 0;
        int32_t aux = 0;   // keycode or action_button
        int32_t aux2 = 0;  // action (0=down/press, 1=up/release) or repeat
        int32_t aux3 = 0;  // buttons or meta
        float f1 = 0.0f;   // hscroll
        float f2 = 0.0f;   // vscroll
        int64_t received_ns = 0;
        std::string text;
    };

    explicit ScrcpyInputDispatcher(runtime::IRuntimeBackend& backend)
        : backend_(backend), worker_([this]() { run(); }) {}

    ~ScrcpyInputDispatcher() { finish_and_join(false); }

    ScrcpyInputDispatcher(const ScrcpyInputDispatcher&) = delete;
    ScrcpyInputDispatcher& operator=(const ScrcpyInputDispatcher&) = delete;

    void enqueue(Cmd cmd) {
        std::lock_guard<std::mutex> lock(mu_);
        if (abort_ || eof_) return;
        if (!queue_.empty()) {
            Cmd& back = queue_.back();
            if (cmd.kind == Cmd::Kind::TouchMove && back.kind == Cmd::Kind::TouchMove) {
                back.x = cmd.x;
                back.y = cmd.y;
                back.received_ns = cmd.received_ns;
                return;
            }
            if (cmd.kind == Cmd::Kind::HoverMove && back.kind == Cmd::Kind::HoverMove) {
                back.x = cmd.x;
                back.y = cmd.y;
                back.aux3 = cmd.aux3;
                back.received_ns = cmd.received_ns;
                return;
            }
            if (cmd.kind == Cmd::Kind::Scroll && back.kind == Cmd::Kind::Scroll) {
                back.x = cmd.x;
                back.y = cmd.y;
                back.f1 += cmd.f1;
                back.f2 += cmd.f2;
                back.received_ns = cmd.received_ns;
                return;
            }
            if (cmd.kind == Cmd::Kind::ClipboardSync && back.kind == Cmd::Kind::ClipboardSync) {
                back.text = std::move(cmd.text);
                return;
            }
            if (cmd.kind == Cmd::Kind::ResizeDisplay && back.kind == Cmd::Kind::ResizeDisplay) {
                back.x = cmd.x;
                back.y = cmd.y;
                back.received_ns = cmd.received_ns;
                return;
            }
        }
        const bool droppable =
            (cmd.kind == Cmd::Kind::TouchMove || cmd.kind == Cmd::Kind::HoverMove);
        if (queue_.size() >= 64u && droppable) {
            return;
        }
        queue_.push_back(std::move(cmd));
        cv_.notify_one();
    }

    void finish_and_join(bool drain) {
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (!drain) {
                abort_ = true;
                queue_.clear();
            } else {
                eof_ = true;
            }
        }
        cv_.notify_all();
        if (worker_.joinable()) {
            worker_.join();
        }
    }

private:
    void run() {
        while (true) {
            Cmd cmd;
            {
                std::unique_lock<std::mutex> lock(mu_);
                cv_.wait(lock, [this]() { return abort_ || eof_ || !queue_.empty(); });
                if (abort_) break;
                if (queue_.empty()) {
                    if (eof_) break;
                    continue;
                }
                cmd = std::move(queue_.front());
                queue_.pop_front();
            }
            uint64_t seq = 0;
            std::string err;
            switch (cmd.kind) {
                case Cmd::Kind::TouchDown:
                    backend_.touch_interactive(
                        runtime::TouchAction::Down, cmd.x, cmd.y, cmd.received_ns, &seq, &err);
                    break;
                case Cmd::Kind::TouchMove:
                    backend_.touch_interactive(
                        runtime::TouchAction::Move, cmd.x, cmd.y, cmd.received_ns, &seq, &err);
                    break;
                case Cmd::Kind::TouchUp:
                    backend_.touch_interactive(
                        runtime::TouchAction::Up, cmd.x, cmd.y, cmd.received_ns, &seq, &err);
                    break;
                case Cmd::Kind::TouchCancel:
                    backend_.touch_interactive(
                        runtime::TouchAction::Cancel, cmd.x, cmd.y, cmd.received_ns, &seq, &err);
                    break;
                case Cmd::Kind::HoverEnter:
                    backend_.hover_interactive(
                        runtime::HoverAction::Enter, cmd.x, cmd.y, cmd.aux3, 0, &err);
                    break;
                case Cmd::Kind::HoverMove:
                    backend_.hover_interactive(
                        runtime::HoverAction::Move, cmd.x, cmd.y, cmd.aux3, 0, &err);
                    break;
                case Cmd::Kind::HoverExit:
                    backend_.hover_interactive(
                        runtime::HoverAction::Exit, cmd.x, cmd.y, cmd.aux3, 0, &err);
                    break;
                case Cmd::Kind::MouseButton:
                    backend_.mouse_button_interactive(
                        cmd.aux2 == 0 ? runtime::MouseButtonAction::Press
                                      : runtime::MouseButtonAction::Release,
                        cmd.aux, cmd.x, cmd.y, cmd.aux3, 0, cmd.received_ns, &seq, &err);
                    break;
                case Cmd::Kind::Scroll:
                    backend_.scroll_interactive(
                        cmd.x, cmd.y, cmd.f1, cmd.f2, 0, cmd.received_ns, &seq, &err);
                    break;
                case Cmd::Kind::KeyEvent:
                    backend_.key_event_interactive(
                        cmd.aux2 == 0 ? runtime::KeyAction::Down : runtime::KeyAction::Up,
                        cmd.aux, cmd.aux3, static_cast<int32_t>(cmd.f1), cmd.received_ns, &seq,
                        &err);
                    break;
                case Cmd::Kind::Text:
                    backend_.text_interactive(cmd.text, cmd.received_ns, &seq, &err);
                    break;
                case Cmd::Kind::ClipboardSync:
                    backend_.sync_host_clipboard(cmd.text);
                    break;
                case Cmd::Kind::ResizeDisplay:
                    backend_.resize_display(static_cast<uint32_t>(std::clamp(cmd.x, 240, 4096)),
                                            static_cast<uint32_t>(std::clamp(cmd.y, 240, 4096)),
                                            0u,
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
    std::deque<Cmd> queue_;
    bool eof_ = false;
    bool abort_ = false;
    std::thread worker_;
};

void run_control_loop(const std::shared_ptr<AdbStream>& ctrl,
                      runtime::IRuntimeBackend* backend,
                      ControlSharedState* state,
                      std::atomic<bool>* shell_cancelled) {
    if (!ctrl || !backend) return;

    ScrcpyInputDispatcher dispatcher(*backend);

    auto map_xy = [&](int32_t x, int32_t y, uint16_t sw, uint16_t sh, int32_t* ox, int32_t* oy) {
        const uint32_t fw = std::max<uint32_t>(1u, state->fb_w.load(std::memory_order_acquire));
        const uint32_t fh = std::max<uint32_t>(1u, state->fb_h.load(std::memory_order_acquire));
        int32_t rx = (sw > 0) ? static_cast<int32_t>((static_cast<int64_t>(x) * fw) / sw) : x;
        int32_t ry = (sh > 0) ? static_cast<int32_t>((static_cast<int64_t>(y) * fh) / sh) : y;
        *ox = std::clamp(rx, 0, static_cast<int32_t>(fw) - 1);
        *oy = std::clamp(ry, 0, static_cast<int32_t>(fh) - 1);
    };

    auto skip_bytes = [&](size_t n) -> bool {
        uint8_t sink[1024];
        while (n > 0) {
            const size_t chunk = std::min(sizeof(sink), n);
            if (!ctrl->read_exact(sink, chunk)) return false;
            n -= chunk;
        }
        return true;
    };

    bool stream_ok = true;
    while (stream_ok &&
           !state->stop.load(std::memory_order_acquire) &&
           (!shell_cancelled || !shell_cancelled->load(std::memory_order_acquire)) &&
           !ctrl->is_closed()) {
        uint8_t type = 0;
        if (!ctrl->read_exact(&type, 1)) break;

        const int64_t now_ns = pal::host_monotonic_ns();

        switch (type) {
            case kCtrlInjectKeycode: {
                uint8_t buf[13];
                if (!ctrl->read_exact(buf, sizeof(buf))) { stream_ok = false; break; }
                ScrcpyInputDispatcher::Cmd cmd;
                cmd.kind = ScrcpyInputDispatcher::Cmd::Kind::KeyEvent;
                cmd.aux2 = (buf[0] == 0) ? 0 : 1;
                cmd.aux = get_be_i32(buf + 1);
                cmd.f1 = static_cast<float>(get_be_i32(buf + 5));  // repeat
                cmd.aux3 = get_be_i32(buf + 9);                    // meta
                cmd.received_ns = now_ns;
                dispatcher.enqueue(std::move(cmd));
                break;
            }
            case kCtrlInjectText: {
                uint8_t lbuf[4];
                if (!ctrl->read_exact(lbuf, 4)) { stream_ok = false; break; }
                const uint32_t len = get_be32(lbuf);
                if (len > 4096u) { stream_ok = false; break; }
                std::string text(len, '\0');
                if (len > 0 && !ctrl->read_exact(text.data(), len)) { stream_ok = false; break; }
                if (!text.empty()) {
                    ScrcpyInputDispatcher::Cmd cmd;
                    cmd.kind = ScrcpyInputDispatcher::Cmd::Kind::Text;
                    cmd.text = std::move(text);
                    cmd.received_ns = now_ns;
                    dispatcher.enqueue(std::move(cmd));
                }
                break;
            }
            case kCtrlInjectTouch: {
                uint8_t buf[31];
                if (!ctrl->read_exact(buf, sizeof(buf))) { stream_ok = false; break; }
                const uint8_t action = buf[0];
                // pointer_id at buf+1 (8 bytes)
                const int32_t raw_x = get_be_i32(buf + 9);
                const int32_t raw_y = get_be_i32(buf + 13);
                const uint16_t sw = get_be16(buf + 17);
                const uint16_t sh = get_be16(buf + 19);
                // pressure at buf+21 (2 bytes)
                const int32_t action_button = static_cast<int32_t>(get_be32(buf + 23));
                const int32_t buttons = static_cast<int32_t>(get_be32(buf + 27));
                int32_t x = 0, y = 0;
                map_xy(raw_x, raw_y, sw, sh, &x, &y);

                ScrcpyInputDispatcher::Cmd cmd;
                cmd.x = x;
                cmd.y = y;
                cmd.aux3 = buttons;
                cmd.received_ns = now_ns;
                if (action == 7 || action == 9 || action == 10) {
                    cmd.kind = (action == 9)
                                   ? ScrcpyInputDispatcher::Cmd::Kind::HoverEnter
                                   : (action == 10 ? ScrcpyInputDispatcher::Cmd::Kind::HoverExit
                                                   : ScrcpyInputDispatcher::Cmd::Kind::HoverMove);
                    dispatcher.enqueue(std::move(cmd));
                } else if ((action == 0 || action == 1) && action_button > 1) {
                    cmd.kind = ScrcpyInputDispatcher::Cmd::Kind::MouseButton;
                    cmd.aux = action_button;
                    cmd.aux2 = (action == 0) ? 0 : 1;
                    dispatcher.enqueue(std::move(cmd));
                } else {
                    if (action == 0) cmd.kind = ScrcpyInputDispatcher::Cmd::Kind::TouchDown;
                    else if (action == 1) cmd.kind = ScrcpyInputDispatcher::Cmd::Kind::TouchUp;
                    else if (action == 2) cmd.kind = ScrcpyInputDispatcher::Cmd::Kind::TouchMove;
                    else if (action == 3) cmd.kind = ScrcpyInputDispatcher::Cmd::Kind::TouchCancel;
                    else break;
                    dispatcher.enqueue(std::move(cmd));
                }
                break;
            }
            case kCtrlInjectScroll: {
                uint8_t buf[20];
                if (!ctrl->read_exact(buf, sizeof(buf))) { stream_ok = false; break; }
                const int32_t raw_x = get_be_i32(buf);
                const int32_t raw_y = get_be_i32(buf + 4);
                const uint16_t sw = get_be16(buf + 8);
                const uint16_t sh = get_be16(buf + 10);
                const float hscroll = i16fp_to_float(get_be_i16(buf + 12)) * 16.0f;
                const float vscroll = i16fp_to_float(get_be_i16(buf + 14)) * 16.0f;
                int32_t x = 0, y = 0;
                map_xy(raw_x, raw_y, sw, sh, &x, &y);
                ScrcpyInputDispatcher::Cmd cmd;
                cmd.kind = ScrcpyInputDispatcher::Cmd::Kind::Scroll;
                cmd.x = x;
                cmd.y = y;
                cmd.f1 = hscroll;
                cmd.f2 = vscroll;
                cmd.received_ns = now_ns;
                dispatcher.enqueue(std::move(cmd));
                break;
            }
            case kCtrlBackOrScreenOn: {
                uint8_t action = 0;
                if (!ctrl->read_exact(&action, 1)) { stream_ok = false; break; }
                ScrcpyInputDispatcher::Cmd cmd;
                cmd.kind = ScrcpyInputDispatcher::Cmd::Kind::KeyEvent;
                cmd.aux = 4;  // KEYCODE_BACK
                cmd.aux2 = (action == 0) ? 0 : 1;
                cmd.received_ns = now_ns;
                dispatcher.enqueue(std::move(cmd));
                break;
            }
            case kCtrlExpandNotif:
            case kCtrlExpandSettings:
            case kCtrlCollapsePanels:
            case kCtrlRotateDevice:
            case kCtrlOpenHardKbd:
                break;  // 0-byte payload
            case kCtrlGetClipboard: {
                uint8_t copy_key = 0;
                if (!ctrl->read_exact(&copy_key, 1)) { stream_ok = false; break; }
                std::string clip;
                {
                    std::lock_guard<std::mutex> lock(state->clip_mu);
                    clip = state->last_clipboard;
                }
                std::vector<uint8_t> reply(5u + clip.size());
                reply[0] = kDevMsgClipboard;
                put_be32(reply.data() + 1, static_cast<uint32_t>(clip.size()));
                if (!clip.empty()) std::memcpy(reply.data() + 5, clip.data(), clip.size());
                ctrl->write_all(reply.data(), reply.size());
                break;
            }
            case kCtrlSetClipboard: {
                uint8_t hdr[13];
                if (!ctrl->read_exact(hdr, sizeof(hdr))) { stream_ok = false; break; }
                const uint64_t clip_seq = get_be64(hdr);
                const bool paste = (hdr[8] != 0);
                const uint32_t len = get_be32(hdr + 9);
                if (len > 262144u) { stream_ok = false; break; }
                std::string text(len, '\0');
                if (len > 0 && !ctrl->read_exact(text.data(), len)) { stream_ok = false; break; }
                {
                    std::lock_guard<std::mutex> lock(state->clip_mu);
                    state->last_clipboard = text;
                }
                {
                    ScrcpyInputDispatcher::Cmd sync_cmd;
                    sync_cmd.kind = ScrcpyInputDispatcher::Cmd::Kind::ClipboardSync;
                    sync_cmd.text = text;
                    sync_cmd.received_ns = now_ns;
                    dispatcher.enqueue(std::move(sync_cmd));
                }
                if (paste && !text.empty()) {
                    ScrcpyInputDispatcher::Cmd paste_cmd;
                    paste_cmd.kind = ScrcpyInputDispatcher::Cmd::Kind::Text;
                    paste_cmd.text = std::move(text);
                    paste_cmd.received_ns = now_ns;
                    dispatcher.enqueue(std::move(paste_cmd));
                }
                if (clip_seq != 0) {
                    uint8_t ack[9];
                    ack[0] = kDevMsgAckClipboard;
                    put_be64(ack + 1, clip_seq);
                    ctrl->write_all(ack, sizeof(ack));
                }
                break;
            }
            case kCtrlSetDisplayPower: {
                uint8_t on = 0;
                if (!ctrl->read_exact(&on, 1)) { stream_ok = false; break; }
                break;
            }
            case kCtrlUhidCreate: {
                uint8_t hdr[7];
                if (!ctrl->read_exact(hdr, sizeof(hdr))) { stream_ok = false; break; }
                const uint8_t name_len = hdr[6];
                if (!skip_bytes(name_len)) { stream_ok = false; break; }
                uint8_t dlen_b[2];
                if (!ctrl->read_exact(dlen_b, 2)) { stream_ok = false; break; }
                if (!skip_bytes(get_be16(dlen_b))) { stream_ok = false; break; }
                break;
            }
            case kCtrlUhidInput: {
                uint8_t hdr[4];
                if (!ctrl->read_exact(hdr, sizeof(hdr))) { stream_ok = false; break; }
                if (!skip_bytes(get_be16(hdr + 2))) { stream_ok = false; break; }
                break;
            }
            case kCtrlUhidDestroy: {
                if (!skip_bytes(2)) { stream_ok = false; break; }
                break;
            }
            case kCtrlStartApp: {
                uint8_t len = 0;
                if (!ctrl->read_exact(&len, 1)) { stream_ok = false; break; }
                if (!skip_bytes(len)) { stream_ok = false; break; }
                break;
            }
            case kCtrlResetVideo: {
                state->request_reset_video();
                break;
            }
            case kCtrlCameraSetTorch: {
                uint8_t on = 0;
                if (!ctrl->read_exact(&on, 1)) { stream_ok = false; break; }
                break;
            }
            case kCtrlCameraZoomIn:
            case kCtrlCameraZoomOut:
                break;  // 0-byte payload
            case kCtrlResizeDisplay: {
                uint8_t buf[4];
                if (!ctrl->read_exact(buf, sizeof(buf))) { stream_ok = false; break; }
                const uint16_t rw = get_be16(buf);
                const uint16_t rh = get_be16(buf + 2);
                if (rw >= 240u && rh >= 240u) {
                    state->client_resized.store(true, std::memory_order_release);
                    ScrcpyInputDispatcher::Cmd cmd;
                    cmd.kind = ScrcpyInputDispatcher::Cmd::Kind::ResizeDisplay;
                    cmd.x = static_cast<int32_t>(rw);
                    cmd.y = static_cast<int32_t>(rh);
                    cmd.received_ns = now_ns;
                    dispatcher.enqueue(std::move(cmd));
                }
                break;
            }
            case kCtrlScanFile: {
                uint8_t lbuf[4];
                if (!ctrl->read_exact(lbuf, sizeof(lbuf))) { stream_ok = false; break; }
                const uint32_t len = get_be32(lbuf);
                if (len > 4096u || !skip_bytes(len)) { stream_ok = false; break; }
                break;
            }
            default:
                // Unknown control message type: stop reading to avoid desynchronized stream.
                stream_ok = false;
                break;
        }
    }

    const bool cancelled = (shell_cancelled && shell_cancelled->load(std::memory_order_acquire));
    dispatcher.finish_and_join(/*drain=*/!cancelled);
}

}  // namespace

int run_scrcpy_server_session(AdbDeviceServer& adb_server,
                              const shell::ShellEnvConfig& env_config,
                              const std::vector<std::string>& argv,
                              const shell::ShellStreams& streams) {
    if (!env_config.backend) {
        streams.err("[Artlet][scrcpy] runtime backend unavailable\n");
        return 1;
    }

    const ScrcpyOptions opt = parse_scrcpy_options(argv);
    const std::string sock_name = build_socket_name(opt.scid);
    const std::string local_spec = "localabstract:" + sock_name;

    std::shared_ptr<AdbStream> video_stream;
    std::shared_ptr<AdbStream> audio_stream;
    std::shared_ptr<AdbStream> control_stream;

    auto is_cancelled = [&]() {
        return streams.is_cancelled() || !adb_server.running();
    };

    if (!opt.tunnel_forward) {
        // Default adb reverse mode: device opens streams back to host in exact order:
        // video -> audio -> control.
        auto open_rev = [&](std::shared_ptr<AdbStream>* out) -> bool {
            for (int attempt = 0; attempt < 40 && !is_cancelled(); ++attempt) {
                auto s = adb_server.open_reverse_stream(local_spec, 2000);
                if (s) {
                    *out = std::move(s);
                    return true;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            return false;
        };
        if (opt.video && !open_rev(&video_stream)) {
            streams.err("[Artlet][scrcpy] failed to open reverse video stream on " + local_spec + "\n");
            return 1;
        }
        if (opt.audio && !open_rev(&audio_stream)) {
            streams.err("[Artlet][scrcpy] failed to open reverse audio stream on " + local_spec + "\n");
            return 1;
        }
        if (opt.control && !open_rev(&control_stream)) {
            streams.err("[Artlet][scrcpy] failed to open reverse control stream on " + local_spec + "\n");
            return 1;
        }
    } else {
        // Forward mode (`adb forward tcp:X localabstract:scrcpy_xxxx`):
        // register virtual localabstract listener and accept connections in order.
        struct AcceptQueue {
            std::mutex mu;
            std::condition_variable cv;
            std::deque<std::shared_ptr<AdbStream>> q;
        };
        auto aq = std::make_shared<AcceptQueue>();
        adb_server.register_localabstract_listener(
            sock_name, [aq](std::shared_ptr<AdbStream> s) {
                {
                    std::lock_guard<std::mutex> lock(aq->mu);
                    aq->q.push_back(std::move(s));
                }
                aq->cv.notify_one();
            });
        struct UnregGuard {
            AdbDeviceServer& srv;
            std::string name;
            ~UnregGuard() { srv.unregister_localabstract_listener(name); }
        } unreg{adb_server, sock_name};

        auto accept_one = [&](std::shared_ptr<AdbStream>* out, bool send_dummy) -> bool {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            std::unique_lock<std::mutex> lock(aq->mu);
            while (aq->q.empty()) {
                if (is_cancelled() || std::chrono::steady_clock::now() >= deadline) {
                    return false;
                }
                aq->cv.wait_for(lock, std::chrono::milliseconds(50));
            }
            *out = std::move(aq->q.front());
            aq->q.pop_front();
            lock.unlock();
            if (send_dummy) {
                const uint8_t zero = 0;
                if (!(*out)->write_all(&zero, 1)) return false;
            }
            return true;
        };

        bool first = true;
        if (opt.video) {
            if (!accept_one(&video_stream, first && opt.send_dummy_byte)) {
                streams.err("[Artlet][scrcpy] timed out accepting forward video stream\n");
                return 1;
            }
            first = false;
        }
        if (opt.audio) {
            if (!accept_one(&audio_stream, first && opt.send_dummy_byte)) {
                streams.err("[Artlet][scrcpy] timed out accepting forward audio stream\n");
                return 1;
            }
            first = false;
        }
        if (opt.control) {
            if (!accept_one(&control_stream, first && opt.send_dummy_byte)) {
                streams.err("[Artlet][scrcpy] timed out accepting forward control stream\n");
                return 1;
            }
        }
    }

    // Send 64-byte device name metadata on the first opened socket.
    auto first_sock = video_stream ? video_stream : (audio_stream ? audio_stream : control_stream);
    if (opt.send_device_meta && first_sock) {
        uint8_t meta[64]{};
        const char* dev_name = "Artlet";
        std::memcpy(meta, dev_name, std::strlen(dev_name));
        if (!first_sock->write_all(meta, sizeof(meta))) {
            return 1;
        }
    }

    // Gracefully signal audio disabled (codec_id = 0) so default `scrcpy` works without `--no-audio`.
    if (audio_stream) {
        const uint8_t disabled[4] = {0, 0, 0, 0};
        (void)audio_stream->write_all(disabled, sizeof(disabled));
        audio_stream->close();
        audio_stream.reset();
    }

    ControlSharedState shared_state;
    auto* backend = env_config.backend;
    {
        auto st = backend->status_json();
        if (st.has("display")) {
            auto d = st.get("display");
            shared_state.fb_w.store(static_cast<uint32_t>(d.get("width").as_int(runtime::kDefaultDisplayWidth)),
                                    std::memory_order_release);
            shared_state.fb_h.store(static_cast<uint32_t>(d.get("height").as_int(runtime::kDefaultDisplayHeight)),
                                    std::memory_order_release);
        }
    }

    std::thread ctrl_thread;
    if (control_stream) {
        ctrl_thread = std::thread([control_stream, backend, &shared_state, cancelled = streams.cancelled]() {
            run_control_loop(control_stream, backend, &shared_state, cancelled);
            shared_state.request_stop();
        });
    }

    streams.out("[server] INFO: Artlet scrcpy bridge active (client=" + opt.client_version +
                ", proto=" + (opt.protocol_v4 ? "v4" : "v3") +
                ", codec=h264, socket=" + sock_name + ")\n");

    // ---- Video stream loop (event-driven via FrameCommitHub) ----
    if (video_stream) {
        auto frame_sub = gfx::FrameCommitHub::instance().subscribe(
            *backend, [&shared_state](uint64_t fid) { shared_state.on_frame_committed(fid); });

        const uint64_t flag_config = opt.protocol_v4 ? kV4PacketFlagConfig : kV3PacketFlagConfig;
        const uint64_t flag_keyframe = opt.protocol_v4 ? kV4PacketFlagKeyFrame : kV3PacketFlagKeyFrame;
        const uint64_t pts_mask = opt.protocol_v4 ? kV4PtsMask : kV3PtsMask;

        uint64_t last_fid = 0;
        uint32_t cur_src_w = 0, cur_src_h = 0;
        uint32_t cur_out_w = 0, cur_out_h = 0;
        uint32_t idr_counter = 0;
        std::unique_ptr<media::Encoder> encoder;
        bool codec_header_sent = false;
        bool session_sent = false;
        std::vector<uint8_t> rgba_buf;
        gfx::SharedFrame shared_frame;
        std::vector<uint8_t> config_buf;
        std::vector<uint8_t> wire_buf;
        const int64_t start_ns = pal::host_monotonic_ns();
        const int64_t min_interval_ns =
            (opt.max_fps > 0.0)
                ? static_cast<int64_t>(
                      std::llround(1'000'000'000.0 / std::clamp(opt.max_fps, 1.0, 360.0)))
                : 0LL;
        int64_t next_allowed_ns = 0;

        auto send_session_meta = [&](uint32_t out_w, uint32_t out_h, bool is_client_resize) -> bool {
            if (!opt.protocol_v4 || !opt.send_stream_meta) return true;
            uint8_t shdr[12];
            const uint32_t flags = kV4SessionFlagHi | (is_client_resize ? 1u : 0u);
            put_be32(shdr, flags);
            put_be32(shdr + 4, out_w);
            put_be32(shdr + 8, out_h);
            return video_stream->write_all(shdr, sizeof(shdr));
        };

        auto send_config_packet = [&](const std::vector<uint8_t>& payload) -> bool {
            if (!opt.send_frame_meta) {
                return video_stream->write_all(payload.data(), payload.size());
            }
            wire_buf.resize(12u + payload.size());
            put_be64(wire_buf.data(), flag_config);
            put_be32(wire_buf.data() + 8, static_cast<uint32_t>(payload.size()));
            std::memcpy(wire_buf.data() + 12, payload.data(), payload.size());
            return video_stream->write_all(wire_buf.data(), wire_buf.size());
        };

        auto emit_frame = [&](const uint8_t* pixels,
                              uint32_t w,
                              uint32_t h,
                              uint32_t stride,
                              int64_t capture_ns,
                              bool force_config,
                              gfx::SharedFrame* release_after_encode) -> bool {
            if (!pixels || w < 16u || h < 16u) {
                if (release_after_encode) *release_after_encode = {};
                return true;
            }
            uint32_t out_w = 0, out_h = 0;
            compute_output_dimensions(w, h, opt.max_size, &out_w, &out_h);
            const bool size_changed = (out_w != cur_out_w || out_h != cur_out_h);
            cur_src_w = w;
            cur_src_h = h;
            shared_state.fb_w.store(w, std::memory_order_release);
            shared_state.fb_h.store(h, std::memory_order_release);

            if (!codec_header_sent && opt.send_stream_meta) {
                if (opt.protocol_v4) {
                    uint8_t vhdr[4];
                    put_be32(vhdr, kCodecIdH264);
                    if (!video_stream->write_all(vhdr, sizeof(vhdr))) {
                        if (release_after_encode) *release_after_encode = {};
                        return false;
                    }
                } else {
                    uint8_t vhdr[12];
                    put_be32(vhdr, kCodecIdH264);
                    put_be32(vhdr + 4, out_w);
                    put_be32(vhdr + 8, out_h);
                    if (!video_stream->write_all(vhdr, sizeof(vhdr))) {
                        if (release_after_encode) *release_after_encode = {};
                        return false;
                    }
                }
                codec_header_sent = true;
            }

            const int64_t pts_us = std::max<int64_t>(0, (capture_ns - start_ns) / 1000LL);
            bool need_config = size_changed || force_config;
            if (need_config) {
                if (opt.protocol_v4 && opt.send_stream_meta) {
                    const bool is_client_resize =
                        session_sent && size_changed &&
                        shared_state.client_resized.exchange(false, std::memory_order_acq_rel);
                    if (!send_session_meta(out_w, out_h, is_client_resize)) {
                        if (release_after_encode) *release_after_encode = {};
                        return false;
                    }
                    session_sent = true;
                }
                cur_out_w = out_w;
                cur_out_h = out_h;
                encoder.reset();
                encoder = media::Encoder::open({static_cast<int>(out_w), static_cast<int>(out_h),
                    opt.max_fps ? static_cast<int>(std::round(opt.max_fps)) : 60, opt.bit_rate});
            }
            if (encoder) {
                media::Packet packet;
                if (encoder->encode({pixels, size_t(stride) * h}, media::PixelFormat::Rgba,
                                    w, h, stride, pts_us, packet) &&
                    (!need_config || (packet.key && !packet.config.empty()))) {
                    if (release_after_encode) *release_after_encode = {};
                    if (need_config && media::trace_enabled())
                        std::fprintf(stderr, "[media] scrcpy backend=%s size=%ux%u bitrate=%d bytes=%zu\n",
                                     encoder->name(), out_w, out_h, opt.bit_rate, packet.data.size());
                    if (!packet.config.empty() && !send_config_packet(packet.config)) return false;
                    if (opt.send_frame_meta) {
                        uint8_t header[12];
                        put_be64(header,
                                 (packet.key ? flag_keyframe : 0) |
                                     (static_cast<uint64_t>(pts_us) & pts_mask));
                        put_be32(header + 8, static_cast<uint32_t>(packet.data.size()));
                        if (!video_stream->write_all(header, sizeof(header))) return false;
                    }
                    return video_stream->write_all(packet.data.data(), packet.data.size());
                }
                // Restart the bitstream with fresh parameter sets at the same size.
                encoder.reset();
                need_config = true;
            }
            if (need_config) {
                if (media::trace_enabled()) std::fprintf(stderr, "[media] scrcpy backend=IPCM\n");
                if (!H264IpcmEncoder::encode_sps_pps(cur_out_w, cur_out_h, &config_buf) ||
                    !send_config_packet(config_buf)) {
                    if (release_after_encode) *release_after_encode = {};
                    return false;
                }
            }

            const size_t prefix = opt.send_frame_meta ? 12u : 0u;
            const bool encoded = H264IpcmEncoder::encode_idr_rgba(
                pixels, w, h, stride, cur_out_w, cur_out_h, idr_counter++, &wire_buf, prefix);
            // Release SharedFrame immediately after pixel read so GPU/CPU buffers recycle
            // while ADB/TCP streams the encoded packet.
            if (release_after_encode) *release_after_encode = {};
            if (!encoded) return false;

            if (opt.send_frame_meta) {
                put_be64(wire_buf.data(), flag_keyframe | (static_cast<uint64_t>(pts_us) & pts_mask));
                put_be32(wire_buf.data() + 8, static_cast<uint32_t>(wire_buf.size() - 12u));
            }
            return video_stream->write_all(wire_buf.data(), wire_buf.size());
        };

        // Ensure an initial frame is pushed immediately upon connection.
        for (int wait_i = 0; wait_i < 80 && !is_cancelled() && !video_stream->is_closed(); ++wait_i) {
            uint64_t fid = 0;
            uint32_t w = 0, h = 0, stride = 0;
            if (backend->copy_frame_if_newer(0, &fid, &w, &h, &stride, &rgba_buf, &shared_frame)) {
                const uint8_t* px = shared_frame ? shared_frame.pixels() : rgba_buf.data();
                if (px && w >= 16u && h >= 16u) {
                    const int64_t capture_ns = pal::host_monotonic_ns();
                    last_fid = fid;
                    if (min_interval_ns > 0) next_allowed_ns = capture_ns + min_interval_ns;
                    if (!emit_frame(px, w, h, stride, capture_ns, /*force_config=*/true,
                                    &shared_frame)) {
                        shared_state.request_stop();
                    }
                    break;
                }
                shared_frame = {};
            }
            // Fallback to snapshot() if backend hasn't pushed via copy_frame_if_newer yet.
            runtime::SnapshotResult snap;
            if (backend->snapshot(&snap, nullptr, true, false) == ARTLET_OK &&
                snap.shm_owner.valid() && snap.meta.buffer.width >= 16u) {
                const int64_t capture_ns = pal::host_monotonic_ns();
                last_fid = snap.meta.frame_id;
                if (min_interval_ns > 0) next_allowed_ns = capture_ns + min_interval_ns;
                if (!emit_frame(snap.shm_owner.data(), snap.meta.buffer.width,
                                snap.meta.buffer.height, snap.meta.buffer.stride,
                                capture_ns, /*force_config=*/true, nullptr)) {
                    shared_state.request_stop();
                }
                break;
            }
            shared_state.wait_for_signal_us(25000LL, [&](uint64_t latest) {
                return latest > 0 || shared_state.stop.load(std::memory_order_acquire) ||
                       is_cancelled() || video_stream->is_closed();
            });
        }

        while (!is_cancelled() &&
               !shared_state.stop.load(std::memory_order_acquire) &&
               !video_stream->is_closed()) {
            const bool reset_req = shared_state.reset_video.exchange(false, std::memory_order_acq_rel);
            if (!reset_req && min_interval_ns > 0 && next_allowed_ns > 0) {
                const int64_t now_ns = pal::host_monotonic_ns();
                if (now_ns < next_allowed_ns) {
                    const int64_t wait_us =
                        std::min<int64_t>((next_allowed_ns - now_ns + 999LL) / 1000LL, 25000LL);
                    shared_state.wait_for_signal_us(wait_us, [&](uint64_t) {
                        return shared_state.reset_video.load(std::memory_order_acquire) ||
                               shared_state.stop.load(std::memory_order_acquire) ||
                               is_cancelled() || video_stream->is_closed();
                    });
                    continue;
                }
            }

            uint64_t next_fid = last_fid;
            uint32_t w = cur_src_w, h = cur_src_h, stride = cur_src_w * 4u;
            const uint64_t query_fid = reset_req ? 0u : last_fid;
            if (backend->copy_frame_if_newer(query_fid, &next_fid, &w, &h, &stride, &rgba_buf, &shared_frame)) {
                const int64_t capture_ns = pal::host_monotonic_ns();
                if (min_interval_ns > 0) {
                    if (next_allowed_ns == 0 || capture_ns > next_allowed_ns + min_interval_ns) {
                        next_allowed_ns = capture_ns + min_interval_ns;
                    } else {
                        next_allowed_ns += min_interval_ns;
                    }
                }
                const uint8_t* px = shared_frame ? shared_frame.pixels() : rgba_buf.data();
                if (px && w >= 16u && h >= 16u) {
                    last_fid = next_fid;
                    if (!emit_frame(px, w, h, stride, capture_ns, reset_req, &shared_frame)) {
                        break;
                    }
                } else {
                    shared_frame = {};
                }
                continue;
            }

            // Event-driven wait: wakes immediately on ArtRuntimeBackend::notify_frame_committed;
            // short 10ms fallback only if backend does not emit commit callbacks (e.g. unit test fakes).
            const int64_t fallback_us = shared_state.has_commit_events() ? 50000LL : 10000LL;
            shared_state.wait_for_signal_us(fallback_us, [&](uint64_t latest) {
                return latest > last_fid ||
                       shared_state.reset_video.load(std::memory_order_acquire) ||
                       shared_state.stop.load(std::memory_order_acquire) ||
                       is_cancelled() || video_stream->is_closed();
            });
        }
        frame_sub.reset();
    } else if (control_stream) {
        // Control-only session (`--no-video`): wait until control closes or cancelled.
        while (!is_cancelled() && !shared_state.stop.load(std::memory_order_acquire)) {
            shared_state.wait_for_signal_us(25000LL, [&](uint64_t) {
                return shared_state.stop.load(std::memory_order_acquire) || is_cancelled();
            });
        }
    }

    shared_state.request_stop();
    if (video_stream) video_stream->close();
    if (control_stream) control_stream->close();
    if (ctrl_thread.joinable()) ctrl_thread.join();
    return 0;
}

}  // namespace artlet::adb
