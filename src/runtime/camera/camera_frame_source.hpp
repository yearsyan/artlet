#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace artlet::runtime::art::camera {

struct CameraFrame {
    int32_t width = 0;
    int32_t height = 0;
    int32_t stride_bytes = 0;
    std::vector<uint8_t> rgba;  // Tightly packed RGBA8888, top-left origin.
};

// Decoupled frame source abstraction so host webcam capture can plug in later
// without modifying Camera2 protocol handling or frame routing.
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
    static CameraSourceRegistry& instance();

    void set_data_dir(const std::filesystem::path& data_dir);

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

    CameraSlotConfig slot_config(int32_t camera_id) const;

    void set_source(int32_t camera_id, std::shared_ptr<CameraFrameSource> source);

    std::shared_ptr<const CameraFrame> acquire_frame(int32_t camera_id, int64_t timestamp_ns) const;

    void reset();

private:
    CameraSourceRegistry();

    struct SlotState {
        CameraSlotConfig config;
        std::vector<uint8_t> encoded_bytes;
        std::shared_ptr<CameraFrameSource> source;
        bool source_is_decoded = false;
    };

    mutable std::mutex mu_;
    std::filesystem::path data_dir_;
    SlotState slots_[2];
    bool session_open_[2] = {false, false};
    uint64_t next_stage_gen_ = 1;
    uint64_t staged_gen_ = 0;
    SlotState staged_[2];
};

}  // namespace artlet::runtime::art::camera
