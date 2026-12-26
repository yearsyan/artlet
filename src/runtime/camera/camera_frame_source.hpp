#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace artlet::runtime::art::camera {

class LiveCameraSlot;

enum class CameraFitMode : uint8_t {
    Cover = 0,
    Contain = 1,
};

enum class CameraRotationMode : int16_t {
    Auto = -1,
    Deg0 = 0,
    Deg90 = 90,
    Deg180 = 180,
    Deg270 = 270,
};

struct CameraFrame {
    int32_t width = 0;
    int32_t height = 0;
    int32_t stride_bytes = 0;
    bool is_live = false;
    std::vector<uint8_t> rgba;  // Tightly packed RGBA8888, top-left origin.
};

// Decoupled frame source abstraction so host webcam capture or live ingest can
// plug in without modifying Camera2 protocol handling or frame routing.
class CameraFrameSource {
public:
    virtual ~CameraFrameSource() = default;
    virtual std::shared_ptr<const CameraFrame> acquire_frame(int64_t timestamp_ns) = 0;
};

class StaticFrameSource final : public CameraFrameSource {
public:
    explicit StaticFrameSource(std::shared_ptr<const CameraFrame> frame);
    std::shared_ptr<const CameraFrame> acquire_frame(int64_t timestamp_ns) override;

private:
    std::shared_ptr<const CameraFrame> frame_;
};

struct CameraSlotConfig {
    int32_t camera_id = 0;  // 0 = back, 1 = front
    bool enabled = false;
    bool has_image = false;
    int32_t width = 1280;
    int32_t height = 960;
    int32_t orientation = 90;  // 90 back, 270 front
    int32_t fps = 30;
    uint64_t image_fingerprint = 0;
};

// Generates a deterministic high-contrast synthetic RGBA8888 test card with
// color bars, framing marks, and camera-facing asymmetry.
std::shared_ptr<const CameraFrame> make_synthetic_camera_frame(int32_t camera_id,
                                                               int32_t width,
                                                               int32_t height);

// Host-side registry owning virtual camera configs and frame sources.
// Image files configured in device config are read exclusively on the host via
// O_NOFOLLOW descriptor traversal and never exposed inside guest VFS mounts.
class CameraSourceRegistry {
public:
    using ConfigChangeCallback = std::function<void(int32_t camera_id, bool enabled)>;

    static CameraSourceRegistry& instance();

    void set_data_dir(const std::filesystem::path& data_dir);

    // Bitmask of slots (bit 0 = back, bit 1 = front) that default to enabled 1280x720@30
    // when not explicitly configured in device-env.json (used by --camera-rtmp).
    void set_default_enabled_slots(uint32_t slot_mask);
    uint32_t default_enabled_slots() const;

    // Configures how live frames are rotated and aspect-fitted into sensor/target buffers.
    void set_live_transform(CameraFitMode fit, CameraRotationMode rotation);
    CameraFitMode live_fit_mode() const;
    CameraRotationMode live_rotation_mode() const;

    // Attaches or detaches a live frame slot without losing the underlying static/synthetic
    // fallback source across `ctl device reload`.
    void set_live_slot(int32_t camera_id, std::shared_ptr<LiveCameraSlot> live_slot);

    // Registers an optional observer notified when camera slot enablement changes on reload/reset.
    void set_config_change_callback(ConfigChangeCallback cb);

    // Parses host device config and updates both camera slots (startup convenience;
    // for transactional Java+native reloads with static image decoding use stage/commit).
    bool reload(std::string* error = nullptr);

    // 2-phase transactional reload: stages config & image bytes under a new monotonic
    // generation without mutating live slots until commit_staged_reload() succeeds.
    uint64_t stage_reload(std::string* error = nullptr);
    std::vector<uint8_t> read_staged_image_bytes(uint64_t generation, int32_t camera_id) const;
    bool set_staged_decoded_rgba(uint64_t generation,
                                 int32_t camera_id,
                                 std::vector<uint8_t> rgba,
                                 int32_t width,
                                 int32_t height);
    bool commit_staged_reload(uint64_t generation, std::string* error = nullptr);
    void abort_staged_reload(uint64_t generation);

    // Session authorization state toggled by HostCameraService after CAMERA permission checks.
    void set_session_open(int32_t camera_id, bool open);
    bool is_session_open(int32_t camera_id) const;
    uint64_t session_generation(int32_t camera_id) const;

    CameraSlotConfig slot_config(int32_t camera_id) const;

    // Sets the fallback source for a camera slot (wrapped automatically when a live slot is attached).
    void set_source(int32_t camera_id, std::shared_ptr<CameraFrameSource> source);

    std::shared_ptr<const CameraFrame> acquire_frame(int32_t camera_id, int64_t timestamp_ns) const;

    void reset();

private:
    CameraSourceRegistry();
    void rebuild_effective_source_locked(int32_t camera_id);

    struct SlotState {
        CameraSlotConfig config;
        std::vector<uint8_t> encoded_bytes;
        std::shared_ptr<CameraFrameSource> fallback;
        std::shared_ptr<CameraFrameSource> effective_source;
        bool fallback_is_decoded = false;
    };

    mutable std::mutex cb_dispatch_mu_;
    mutable std::mutex mu_;
    std::filesystem::path data_dir_;
    uint32_t default_slots_mask_ = 0;
    CameraFitMode live_fit_ = CameraFitMode::Cover;
    CameraRotationMode live_rotation_ = CameraRotationMode::Auto;
    SlotState slots_[2];
    std::shared_ptr<LiveCameraSlot> live_slots_[2];
    bool session_open_[2] = {false, false};
    uint64_t session_gen_[2] = {1, 1};
    ConfigChangeCallback config_change_cb_;
    uint64_t next_stage_gen_ = 1;
    uint64_t staged_gen_ = 0;
    SlotState staged_[2];
};

}  // namespace artlet::runtime::art::camera
