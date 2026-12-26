#include "runtime/camera/camera_frame_source.hpp"
#include "runtime/camera/live_frame_source.hpp"

#include "agent/json.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <sys/stat.h>
#include <unistd.h>

namespace artlet::runtime::art::camera {
namespace {

constexpr size_t kMaxCameraImageBytes = 32u * 1024u * 1024u;
constexpr int32_t kMinWidth = 640;
constexpr int32_t kMaxWidth = 3840;
constexpr int32_t kMinHeight = 480;
constexpr int32_t kMaxHeight = 2160;
constexpr int32_t kMaxDecodedDim = 4096;

uint64_t fnv1a_64(const uint8_t* data, size_t len) {
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < len; ++i) {
        h ^= static_cast<uint64_t>(data[i]);
        h *= 1099511628211ull;
    }
    return h;
}

struct ScopedFd {
    int fd = -1;
    ScopedFd() = default;
    explicit ScopedFd(int f) : fd(f) {}
    ~ScopedFd() {
        if (fd >= 0) ::close(fd);
    }
    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;
    ScopedFd(ScopedFd&& o) noexcept : fd(o.fd) { o.fd = -1; }
    ScopedFd& operator=(ScopedFd&& o) noexcept {
        if (this != &o) {
            if (fd >= 0) ::close(fd);
            fd = o.fd;
            o.fd = -1;
        }
        return *this;
    }
};

// Opens a regular image file safely using descriptor-relative O_NOFOLLOW traversal.
// Relative paths are confined strictly below base_dir (rejecting "..", symlinks, and
// multi-link files). Explicit absolute host paths canonicalize their parent directory
// and still open the final leaf with O_NOFOLLOW, rejecting symlinks and special files.
bool read_confined_image_file(const std::filesystem::path& base_dir,
                              const std::string& raw_path,
                              std::vector<uint8_t>* out_bytes,
                              std::string* error) {
    if (!out_bytes || raw_path.empty()) {
        if (error) *error = "empty camera image path";
        return false;
    }

    namespace fs = std::filesystem;
    const fs::path input_path(raw_path);
    ScopedFd file_fd;

    if (input_path.is_absolute()) {
        const fs::path leaf = input_path.filename();
        const fs::path parent = input_path.parent_path();
        if (leaf.empty() || leaf == "." || leaf == ".." || parent.empty()) {
            if (error) *error = "invalid absolute camera image path";
            return false;
        }
        std::error_code ec;
        const fs::path canon_parent = fs::canonical(parent, ec);
        if (ec || canon_parent.empty()) {
            if (error) *error = "camera image parent directory does not exist";
            return false;
        }
        ScopedFd dir_fd(::open(canon_parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        if (dir_fd.fd < 0) {
            if (error) *error = "unable to open camera image directory";
            return false;
        }
        file_fd = ScopedFd(
            ::openat(dir_fd.fd, leaf.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
        if (file_fd.fd < 0) {
            if (error) *error = "unable to open camera image file (missing, unreadable, or symlink)";
            return false;
        }
    } else {
        if (base_dir.empty()) {
            if (error) *error = "no base directory for relative camera image path";
            return false;
        }
        std::error_code ec;
        const fs::path canon_base = fs::canonical(base_dir, ec);
        if (ec || canon_base.empty()) {
            if (error) *error = "camera config base directory does not exist";
            return false;
        }
        ScopedFd cur_dir(::open(canon_base.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        if (cur_dir.fd < 0) {
            if (error) *error = "unable to open camera config directory";
            return false;
        }
        std::vector<std::string> parts;
        for (const auto& comp : input_path) {
            const std::string s = comp.string();
            if (s.empty() || s == ".") continue;
            if (s == ".." || s.find('/') != std::string::npos) {
                if (error) *error = "camera image relative path must not traverse parent directories";
                return false;
            }
            parts.push_back(s);
        }
        if (parts.empty()) {
            if (error) *error = "invalid relative camera image path";
            return false;
        }
        for (size_t i = 0; i + 1 < parts.size(); ++i) {
            ScopedFd next_dir(::openat(cur_dir.fd, parts[i].c_str(),
                                       O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
            if (next_dir.fd < 0) {
                if (error) *error = "camera image subdirectory missing or symlinked";
                return false;
            }
            cur_dir = std::move(next_dir);
        }
        file_fd = ScopedFd(
            ::openat(cur_dir.fd, parts.back().c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
        if (file_fd.fd < 0) {
            if (error) *error = "unable to open relative camera image file (missing or symlink)";
            return false;
        }
        struct stat rel_st{};
        if (::fstat(file_fd.fd, &rel_st) != 0 || rel_st.st_nlink > 1) {
            if (error) *error = "relative camera image must not be a hard link";
            return false;
        }
    }

    struct stat st{};
    if (::fstat(file_fd.fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        if (error) *error = "camera image path is not a regular file";
        return false;
    }
    if (st.st_size <= 0 || static_cast<uint64_t>(st.st_size) > kMaxCameraImageBytes) {
        if (error) *error = "camera image file is empty or exceeds 32 MiB limit";
        return false;
    }

    std::vector<uint8_t> buf(static_cast<size_t>(st.st_size));
    size_t offset = 0;
    while (offset < buf.size()) {
        ssize_t n = ::read(file_fd.fd, buf.data() + offset, buf.size() - offset);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (error) *error = "I/O error reading camera image file";
            return false;
        }
        if (n == 0) break;
        offset += static_cast<size_t>(n);
    }
    buf.resize(offset);
    if (buf.empty()) {
        if (error) *error = "camera image file read returned zero bytes";
        return false;
    }
    *out_bytes = std::move(buf);
    return true;
}

CameraSlotConfig make_default_slot_config(int32_t camera_id, bool default_enabled) {
    CameraSlotConfig cfg;
    cfg.camera_id = camera_id;
    cfg.enabled = default_enabled;
    cfg.has_image = false;
    cfg.width = 1280;
    cfg.height = default_enabled ? 720 : 960;
    cfg.orientation = (camera_id == 0) ? 90 : 270;
    cfg.fps = 30;
    cfg.image_fingerprint = 0;
    return cfg;
}

bool parse_camera_slot(const json::Value* obj,
                       int32_t camera_id,
                       bool default_enabled,
                       const std::filesystem::path& config_dir,
                       CameraSlotConfig* out_cfg,
                       std::vector<uint8_t>* out_bytes,
                       std::string* error) {
    CameraSlotConfig cfg = make_default_slot_config(camera_id, default_enabled);

    if (!obj || obj->is_null()) {
        *out_cfg = cfg;
        out_bytes->clear();
        return true;
    }
    if (!obj->is_object()) {
        if (error) *error = "camera slot entry must be a JSON object";
        return false;
    }

    cfg.enabled = obj->has("enabled") ? obj->get("enabled").as_bool(false) : default_enabled;

    if (obj->has("width") && !obj->get("width").is_null()) {
        const int64_t w = obj->get("width").as_int(-1);
        if (w < kMinWidth || w > kMaxWidth || (w & 1) != 0) {
            if (error) *error = "camera width must be an even integer in [640, 3840]";
            return false;
        }
        cfg.width = static_cast<int32_t>(w);
    }
    if (obj->has("height") && !obj->get("height").is_null()) {
        const int64_t h = obj->get("height").as_int(-1);
        if (h < kMinHeight || h > kMaxHeight || (h & 1) != 0) {
            if (error) *error = "camera height must be an even integer in [480, 2160]";
            return false;
        }
        cfg.height = static_cast<int32_t>(h);
    }
    if (obj->has("orientation") && !obj->get("orientation").is_null()) {
        const int64_t ori = obj->get("orientation").as_int(-1);
        if (ori != 0 && ori != 90 && ori != 180 && ori != 270) {
            if (error) *error = "camera orientation must be 0, 90, 180, or 270";
            return false;
        }
        cfg.orientation = static_cast<int32_t>(ori);
    }
    if (obj->has("fps") && !obj->get("fps").is_null()) {
        const int64_t fps = obj->get("fps").as_int(-1);
        if (fps != 15 && fps != 24 && fps != 30) {
            if (error) *error = "camera fps must be 15, 24, or 30";
            return false;
        }
        cfg.fps = static_cast<int32_t>(fps);
    }

    std::vector<uint8_t> bytes;
    if (cfg.enabled && obj->has("image") && !obj->get("image").is_null()) {
        if (!obj->get("image").is_string()) {
            if (error) *error = "camera image field must be a string path";
            return false;
        }
        const std::string img_path = obj->get("image").as_string("");
        if (!img_path.empty()) {
            std::string file_err;
            if (!read_confined_image_file(config_dir, img_path, &bytes, &file_err)) {
                if (error) {
                    *error = std::string(camera_id == 0 ? "back" : "front") +
                             " camera image error: " + file_err;
                }
                return false;
            }
            cfg.has_image = true;
            cfg.image_fingerprint = fnv1a_64(bytes.data(), bytes.size());
        }
    }

    *out_cfg = cfg;
    *out_bytes = std::move(bytes);
    return true;
}

std::filesystem::path resolve_host_config_path(const std::filesystem::path& data_dir) {
    if (const char* env_cfg = std::getenv("ARTLET_DEVICE_CONFIG"); env_cfg && env_cfg[0] != '\0') {
        return std::filesystem::path(env_cfg);
    }
    if (!data_dir.empty()) {
        std::filesystem::path local = data_dir / "device-env.json";
        std::error_code ec;
        if (std::filesystem::is_regular_file(local, ec)) {
            return local;
        }
    }
    return {};
}

}  // namespace

StaticFrameSource::StaticFrameSource(std::shared_ptr<const CameraFrame> frame)
    : frame_(std::move(frame)) {}

std::shared_ptr<const CameraFrame> StaticFrameSource::acquire_frame(int64_t /*timestamp_ns*/) {
    return frame_;
}

std::shared_ptr<const CameraFrame> make_synthetic_camera_frame(int32_t camera_id,
                                                               int32_t width,
                                                               int32_t height) {
    const int32_t w = std::clamp(width, 64, kMaxDecodedDim);
    const int32_t h = std::clamp(height, 64, kMaxDecodedDim);
    auto frame = std::make_shared<CameraFrame>();
    frame->width = w;
    frame->height = h;
    frame->stride_bytes = w * 4;
    frame->rgba.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);

    // Classic SMPTE-inspired color bars + crisp alignment grid + asymmetric corner marker
    // so orientation, back vs front identity, and YUV/JPEG encoding are visually unambiguous.
    static constexpr uint8_t kBackBars[8][3] = {
        {235, 235, 235}, {235, 235, 16}, {16, 235, 235}, {16, 235, 16},
        {235, 16, 235},  {235, 16, 16},  {16, 16, 235},  {32, 32, 32},
    };
    static constexpr uint8_t kFrontBars[8][3] = {
        {240, 220, 180}, {40, 180, 220}, {80, 220, 140}, {220, 140, 60},
        {180, 90, 220},  {60, 110, 220}, {220, 70, 110}, {48, 56, 68},
    };
    const auto& bars = (camera_id == 0) ? kBackBars : kFrontBars;

    uint8_t* dst = frame->rgba.data();
    for (int32_t y = 0; y < h; ++y) {
        const bool lower_band = (y >= (h * 3) / 4);
        const bool border = (y < 8 || y >= h - 8);
        for (int32_t x = 0; x < w; ++x) {
            uint8_t r = 0, g = 0, b = 0;
            if (border || x < 8 || x >= w - 8) {
                r = 255;
                g = (camera_id == 0) ? 255 : 160;
                b = (camera_id == 0) ? 255 : 64;
            } else if (!lower_band) {
                const int bar = std::min(7, (x * 8) / w);
                r = bars[bar][0];
                g = bars[bar][1];
                b = bars[bar][2];
            } else {
                const uint8_t luma = static_cast<uint8_t>((x * 255) / std::max(1, w - 1));
                r = luma;
                g = luma;
                b = luma;
            }

            // Asymmetric top-left fiducial square (high contrast black/white).
            if (x >= 24 && x < 104 && y >= 24 && y < 104) {
                const bool ring = (x < 36 || x >= 92 || y < 36 || y >= 92);
                const bool inner = (x >= 48 && x < 80 && y >= 48 && y < 80);
                const uint8_t v = (ring || inner) ? 16 : 245;
                r = g = b = v;
            }

            // Center crosshair for crop / digital zoom verification.
            const int32_t dx = x - w / 2;
            const int32_t dy = y - h / 2;
            if ((std::abs(dx) <= 2 && std::abs(dy) <= 36) ||
                (std::abs(dy) <= 2 && std::abs(dx) <= 36)) {
                r = 250;
                g = 40;
                b = 40;
            }

            const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(w) +
                                static_cast<size_t>(x)) * 4u;
            dst[idx + 0] = r;
            dst[idx + 1] = g;
            dst[idx + 2] = b;
            dst[idx + 3] = 255;
        }
    }
    return frame;
}

CameraSourceRegistry& CameraSourceRegistry::instance() {
    static CameraSourceRegistry* reg = new CameraSourceRegistry();
    return *reg;
}

CameraSourceRegistry::CameraSourceRegistry() {
    slots_[0].config.camera_id = 0;
    slots_[0].config.orientation = 90;
    slots_[1].config.camera_id = 1;
    slots_[1].config.orientation = 270;
}

void CameraSourceRegistry::set_data_dir(const std::filesystem::path& data_dir) {
    std::lock_guard<std::mutex> lock(mu_);
    data_dir_ = data_dir;
}

void CameraSourceRegistry::set_default_enabled_slots(uint32_t slot_mask) {
    std::lock_guard<std::mutex> lock(mu_);
    default_slots_mask_ = slot_mask & 0x3u;
}

uint32_t CameraSourceRegistry::default_enabled_slots() const {
    std::lock_guard<std::mutex> lock(mu_);
    return default_slots_mask_;
}

void CameraSourceRegistry::set_live_transform(CameraFitMode fit, CameraRotationMode rotation) {
    std::lock_guard<std::mutex> lock(mu_);
    live_fit_ = fit;
    live_rotation_ = rotation;
}

CameraFitMode CameraSourceRegistry::live_fit_mode() const {
    std::lock_guard<std::mutex> lock(mu_);
    return live_fit_;
}

CameraRotationMode CameraSourceRegistry::live_rotation_mode() const {
    std::lock_guard<std::mutex> lock(mu_);
    return live_rotation_;
}

void CameraSourceRegistry::set_live_slot(int32_t camera_id,
                                         std::shared_ptr<LiveCameraSlot> live_slot) {
    if (camera_id < 0 || camera_id > 1) return;
    std::lock_guard<std::mutex> lock(mu_);
    live_slots_[camera_id] = std::move(live_slot);
    rebuild_effective_source_locked(camera_id);
}

void CameraSourceRegistry::set_config_change_callback(ConfigChangeCallback cb) {
    std::lock_guard<std::mutex> dispatch_lock(cb_dispatch_mu_);
    bool enabled_now[2] = {false, false};
    {
        std::lock_guard<std::mutex> lock(mu_);
        config_change_cb_ = std::move(cb);
        enabled_now[0] = slots_[0].config.enabled;
        enabled_now[1] = slots_[1].config.enabled;
    }
    if (config_change_cb_) {
        config_change_cb_(0, enabled_now[0]);
        config_change_cb_(1, enabled_now[1]);
    }
}

void CameraSourceRegistry::rebuild_effective_source_locked(int32_t camera_id) {
    if (camera_id < 0 || camera_id > 1) return;
    auto& slot = slots_[camera_id];
    if (live_slots_[camera_id]) {
        slot.effective_source =
            std::make_shared<LiveCameraFrameSource>(live_slots_[camera_id], slot.fallback);
    } else {
        slot.effective_source = slot.fallback;
    }
}

bool CameraSourceRegistry::reload(std::string* error) {
    const uint64_t gen = stage_reload(error);
    std::lock_guard<std::mutex> dispatch_lock(cb_dispatch_mu_);
    ConfigChangeCallback cb;
    bool enabled_now[2] = {false, false};
    if (gen == 0) {
        // Non-strict startup fallback: keep native camera slots aligned with
        // VirtualDeviceConfig.loadFromDisk(..., false) when config JSON is malformed.
        {
            std::lock_guard<std::mutex> lock(mu_);
            for (int i = 0; i < 2; ++i) {
                const bool def_en = (default_slots_mask_ & (1u << i)) != 0;
                slots_[i] = SlotState{};
                slots_[i].config = make_default_slot_config(i, def_en);
                if (def_en) {
                    slots_[i].fallback = std::make_shared<StaticFrameSource>(
                        make_synthetic_camera_frame(i, slots_[i].config.width, slots_[i].config.height));
                }
                rebuild_effective_source_locked(i);
                enabled_now[i] = slots_[i].config.enabled;
            }
            cb = config_change_cb_;
        }
        if (cb) {
            cb(0, enabled_now[0]);
            cb(1, enabled_now[1]);
        }
        return false;
    }
    // Startup reload before Java BitmapFactory decoding runs: commit config metadata
    // with synthetic fallback until HostCameraService stages/decodes configured images.
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (staged_gen_ != gen) return false;
        for (int i = 0; i < 2; ++i) {
            if (staged_[i].config.enabled && !staged_[i].fallback) {
                staged_[i].fallback = std::make_shared<StaticFrameSource>(
                    make_synthetic_camera_frame(i, staged_[i].config.width, staged_[i].config.height));
            }
            slots_[i] = std::move(staged_[i]);
            slots_[i].encoded_bytes.clear();
            slots_[i].encoded_bytes.shrink_to_fit();
            rebuild_effective_source_locked(i);
            enabled_now[i] = slots_[i].config.enabled;
            staged_[i] = SlotState{};
        }
        staged_gen_ = 0;
        cb = config_change_cb_;
    }
    if (cb) {
        cb(0, enabled_now[0]);
        cb(1, enabled_now[1]);
    }
    return true;
}

uint64_t CameraSourceRegistry::stage_reload(std::string* error) {
    std::filesystem::path data_dir;
    uint32_t default_mask = 0;
    {
        std::lock_guard<std::mutex> lock(mu_);
        data_dir = data_dir_;
        default_mask = default_slots_mask_;
    }

    const std::filesystem::path cfg_path = resolve_host_config_path(data_dir);
    SlotState next[2];
    next[0].config = make_default_slot_config(0, (default_mask & 1u) != 0);
    next[1].config = make_default_slot_config(1, (default_mask & 2u) != 0);

    std::error_code ec;
    if (!cfg_path.empty() && std::filesystem::is_regular_file(cfg_path, ec)) {
        std::ifstream ifs(cfg_path, std::ios::in | std::ios::binary);
        if (!ifs) {
            if (error) *error = "failed to open device config file";
            return 0;
        }
        std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        json::Value root;
        std::string parse_err;
        if (!json::parse(raw, root, &parse_err) || !root.is_object()) {
            if (error) *error = parse_err.empty() ? "invalid device config JSON" : parse_err;
            return 0;
        }
        if (root.has("cameras") && !root.get("cameras").is_null()) {
            const json::Value& cams = root.get("cameras");
            if (!cams.is_object()) {
                if (error) *error = "cameras field in device config must be a JSON object";
                return 0;
            }
            const std::filesystem::path cfg_dir = cfg_path.parent_path();
            const json::Value* back_obj = cams.has("back") ? &cams.get("back") : nullptr;
            const json::Value* front_obj = cams.has("front") ? &cams.get("front") : nullptr;
            if (!parse_camera_slot(back_obj, 0, (default_mask & 1u) != 0, cfg_dir,
                                   &next[0].config, &next[0].encoded_bytes, error)) {
                return 0;
            }
            if (!parse_camera_slot(front_obj, 1, (default_mask & 2u) != 0, cfg_dir,
                                   &next[1].config, &next[1].encoded_bytes, error)) {
                return 0;
            }
        }
    }

    std::lock_guard<std::mutex> lock(mu_);
    const uint64_t gen = next_stage_gen_++;
    for (int i = 0; i < 2; ++i) {
        const bool reuse_existing =
            slots_[i].config.enabled && next[i].config.enabled &&
            slots_[i].config.has_image == next[i].config.has_image &&
            slots_[i].config.image_fingerprint == next[i].config.image_fingerprint &&
            slots_[i].config.width == next[i].config.width &&
            slots_[i].config.height == next[i].config.height &&
            slots_[i].fallback != nullptr &&
            (!next[i].config.has_image || slots_[i].fallback_is_decoded);

        if (reuse_existing) {
            next[i].fallback = slots_[i].fallback;
            next[i].fallback_is_decoded = slots_[i].fallback_is_decoded;
            // Already decoded for this exact fingerprint; no re-decode required.
            next[i].encoded_bytes.clear();
        } else if (next[i].config.enabled && !next[i].config.has_image) {
            next[i].fallback = std::make_shared<StaticFrameSource>(
                make_synthetic_camera_frame(i, next[i].config.width, next[i].config.height));
            next[i].fallback_is_decoded = false;
            next[i].encoded_bytes.clear();
        } else {
            next[i].fallback.reset();
            next[i].fallback_is_decoded = false;
        }
        staged_[i] = std::move(next[i]);
    }
    staged_gen_ = gen;
    return gen;
}

std::vector<uint8_t> CameraSourceRegistry::read_staged_image_bytes(uint64_t generation,
                                                                   int32_t camera_id) const {
    if (generation == 0 || camera_id < 0 || camera_id > 1) return {};
    std::lock_guard<std::mutex> lock(mu_);
    if (staged_gen_ != generation) return {};
    if (!staged_[camera_id].config.enabled || staged_[camera_id].fallback != nullptr) return {};
    return staged_[camera_id].encoded_bytes;
}

bool CameraSourceRegistry::set_staged_decoded_rgba(uint64_t generation,
                                                   int32_t camera_id,
                                                   std::vector<uint8_t> rgba,
                                                   int32_t width,
                                                   int32_t height) {
    if (generation == 0 || camera_id < 0 || camera_id > 1) return false;
    if (rgba.empty() || width <= 0 || height <= 0 ||
        width > kMaxDecodedDim || height > kMaxDecodedDim) {
        return false;
    }
    const size_t expected = static_cast<size_t>(width) * static_cast<size_t>(height) * 4u;
    if (rgba.size() < expected) return false;
    rgba.resize(expected);

    auto frame = std::make_shared<CameraFrame>();
    frame->width = width;
    frame->height = height;
    frame->stride_bytes = width * 4;
    frame->rgba = std::move(rgba);

    std::lock_guard<std::mutex> lock(mu_);
    if (staged_gen_ != generation) return false;
    staged_[camera_id].fallback = std::make_shared<StaticFrameSource>(std::move(frame));
    staged_[camera_id].fallback_is_decoded = true;
    staged_[camera_id].encoded_bytes.clear();
    staged_[camera_id].encoded_bytes.shrink_to_fit();
    return true;
}

bool CameraSourceRegistry::commit_staged_reload(uint64_t generation, std::string* error) {
    if (generation == 0) {
        if (error) *error = "invalid camera reload generation";
        return false;
    }
    std::lock_guard<std::mutex> dispatch_lock(cb_dispatch_mu_);
    ConfigChangeCallback cb;
    bool enabled_now[2] = {false, false};
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (staged_gen_ != generation) {
            if (error) *error = "stale camera reload generation";
            return false;
        }
        for (int i = 0; i < 2; ++i) {
            if (staged_[i].config.enabled && staged_[i].config.has_image && !staged_[i].fallback) {
                if (error) {
                    *error = std::string(i == 0 ? "back" : "front") +
                             " camera static image was not decoded";
                }
                return false;
            }
        }
        for (int i = 0; i < 2; ++i) {
            staged_[i].encoded_bytes.clear();
            staged_[i].encoded_bytes.shrink_to_fit();
            slots_[i] = std::move(staged_[i]);
            rebuild_effective_source_locked(i);
            enabled_now[i] = slots_[i].config.enabled;
            staged_[i] = SlotState{};
        }
        staged_gen_ = 0;
        cb = config_change_cb_;
    }
    if (cb) {
        cb(0, enabled_now[0]);
        cb(1, enabled_now[1]);
    }
    return true;
}

void CameraSourceRegistry::abort_staged_reload(uint64_t generation) {
    if (generation == 0) return;
    std::lock_guard<std::mutex> lock(mu_);
    if (staged_gen_ != generation) return;
    for (int i = 0; i < 2; ++i) {
        staged_[i] = SlotState{};
    }
    staged_gen_ = 0;
}

void CameraSourceRegistry::set_session_open(int32_t camera_id, bool open) {
    if (camera_id < 0 || camera_id > 1) return;
    std::lock_guard<std::mutex> lock(mu_);
    session_open_[camera_id] = open;
    ++session_gen_[camera_id];
}

bool CameraSourceRegistry::is_session_open(int32_t camera_id) const {
    if (camera_id < 0 || camera_id > 1) return false;
    std::lock_guard<std::mutex> lock(mu_);
    return session_open_[camera_id];
}

uint64_t CameraSourceRegistry::session_generation(int32_t camera_id) const {
    if (camera_id < 0 || camera_id > 1) return 0;
    std::lock_guard<std::mutex> lock(mu_);
    return session_gen_[camera_id];
}

CameraSlotConfig CameraSourceRegistry::slot_config(int32_t camera_id) const {
    if (camera_id < 0 || camera_id > 1) return {};
    std::lock_guard<std::mutex> lock(mu_);
    return slots_[camera_id].config;
}

void CameraSourceRegistry::set_source(int32_t camera_id,
                                      std::shared_ptr<CameraFrameSource> source) {
    if (camera_id < 0 || camera_id > 1) return;
    std::lock_guard<std::mutex> lock(mu_);
    slots_[camera_id].fallback = std::move(source);
    rebuild_effective_source_locked(camera_id);
}

std::shared_ptr<const CameraFrame> CameraSourceRegistry::acquire_frame(int32_t camera_id,
                                                                       int64_t timestamp_ns) const {
    if (camera_id < 0 || camera_id > 1) return nullptr;
    std::shared_ptr<CameraFrameSource> src;
    CameraSlotConfig cfg;
    {
        std::lock_guard<std::mutex> lock(mu_);
        src = slots_[camera_id].effective_source;
        cfg = slots_[camera_id].config;
    }
    if (src) {
        return src->acquire_frame(timestamp_ns);
    }
    if (cfg.enabled) {
        return make_synthetic_camera_frame(camera_id, cfg.width, cfg.height);
    }
    return nullptr;
}

void CameraSourceRegistry::reset() {
    std::lock_guard<std::mutex> dispatch_lock(cb_dispatch_mu_);
    ConfigChangeCallback cb;
    {
        std::lock_guard<std::mutex> lock(mu_);
        for (int i = 0; i < 2; ++i) {
            slots_[i] = SlotState{};
            slots_[i].config.camera_id = i;
            slots_[i].config.orientation = (i == 0) ? 90 : 270;
            staged_[i] = SlotState{};
            live_slots_[i].reset();
            session_open_[i] = false;
            ++session_gen_[i];
        }
        default_slots_mask_ = 0;
        live_fit_ = CameraFitMode::Cover;
        live_rotation_ = CameraRotationMode::Auto;
        staged_gen_ = 0;
        cb = std::move(config_change_cb_);
        config_change_cb_ = nullptr;
    }
    if (cb) {
        cb(0, false);
        cb(1, false);
    }
}

}  // namespace artlet::runtime::art::camera
