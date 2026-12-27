#pragma once

#include "runtime/camera/camera_frame_source.hpp"

#include <cstdint>
#include <memory>
#include <mutex>

namespace artlet::runtime::art::camera {

// Thread-safe single-slot holder for the latest decoded live camera frame.
// Decoders publish immutable RGBA frames; Camera2 readers acquire a reference
// if fresh (within kDefaultStaleTimeoutNs), otherwise falling back seamlessly.
class LiveCameraSlot {
public:
    static constexpr int64_t kDefaultStaleTimeoutNs = 750LL * 1000LL * 1000LL;  // 750 ms

    // Binds the slot to a single active publisher session (0 clears ownership and frame).
    void set_active_session(uint64_t session_id);

    // Publishes a frame only if session_id matches the current active owner atomically.
    bool publish(uint64_t session_id, std::shared_ptr<const CameraFrame> frame, int64_t received_ns);
    void clear();

    std::shared_ptr<const CameraFrame> acquire_if_fresh(
        int64_t now_ns,
        int64_t max_age_ns = kDefaultStaleTimeoutNs) const;

    // Returns age of the latest live frame in milliseconds, or -1 if none.
    int64_t latest_frame_age_ms(int64_t now_ns) const;

    uint64_t generation() const;

private:
    mutable std::mutex mu_;
    uint64_t active_session_id_ = 0;
    std::shared_ptr<const CameraFrame> frame_;
    int64_t received_ns_ = 0;
    uint64_t generation_ = 0;
};

// CameraFrameSource decorator that serves fresh frames from a LiveCameraSlot
// and automatically delegates to a static/synthetic fallback source when idle,
// disconnected, or stalled.
class LiveCameraFrameSource final : public CameraFrameSource {
public:
    LiveCameraFrameSource(std::shared_ptr<LiveCameraSlot> live,
                          std::shared_ptr<CameraFrameSource> fallback);

    std::shared_ptr<const CameraFrame> acquire_frame(int64_t timestamp_ns) override;

private:
    std::shared_ptr<LiveCameraSlot> live_;
    std::shared_ptr<CameraFrameSource> fallback_;
};

}  // namespace artlet::runtime::art::camera
