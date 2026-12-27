#include "runtime/camera/live_frame_source.hpp"

#include "platform/pal.hpp"

#include <algorithm>

namespace artlet::runtime::art::camera {

void LiveCameraSlot::set_active_session(uint64_t session_id) {
    std::lock_guard<std::mutex> lock(mu_);
    active_session_id_ = session_id;
    frame_.reset();
    received_ns_ = 0;
    ++generation_;
}

bool LiveCameraSlot::publish(uint64_t session_id,
                             std::shared_ptr<const CameraFrame> frame,
                             int64_t received_ns) {
    if (session_id == 0 || !frame || frame->rgba.empty() || frame->width <= 0 || frame->height <= 0) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mu_);
    if (active_session_id_ != session_id) {
        return false;
    }
    frame_ = std::move(frame);
    received_ns_ = received_ns;
    ++generation_;
    return true;
}

void LiveCameraSlot::clear() {
    std::lock_guard<std::mutex> lock(mu_);
    active_session_id_ = 0;
    frame_.reset();
    received_ns_ = 0;
    ++generation_;
}

std::shared_ptr<const CameraFrame> LiveCameraSlot::acquire_if_fresh(int64_t now_ns,
                                                                    int64_t max_age_ns) const {
    std::lock_guard<std::mutex> lock(mu_);
    if (!frame_ || received_ns_ <= 0) {
        return nullptr;
    }
    if (max_age_ns > 0 && now_ns > received_ns_ && (now_ns - received_ns_) > max_age_ns) {
        return nullptr;
    }
    return frame_;
}

int64_t LiveCameraSlot::latest_frame_age_ms(int64_t now_ns) const {
    std::lock_guard<std::mutex> lock(mu_);
    if (!frame_ || received_ns_ <= 0) {
        return -1;
    }
    const int64_t delta_ns = std::max<int64_t>(0, now_ns - received_ns_);
    return delta_ns / 1'000'000LL;
}

uint64_t LiveCameraSlot::generation() const {
    std::lock_guard<std::mutex> lock(mu_);
    return generation_;
}

LiveCameraFrameSource::LiveCameraFrameSource(std::shared_ptr<LiveCameraSlot> live,
                                             std::shared_ptr<CameraFrameSource> fallback)
    : live_(std::move(live)), fallback_(std::move(fallback)) {}

std::shared_ptr<const CameraFrame> LiveCameraFrameSource::acquire_frame(int64_t timestamp_ns) {
    if (live_) {
        if (auto frame = live_->acquire_if_fresh(pal::host_monotonic_ns())) {
            return frame;
        }
    }
    return fallback_ ? fallback_->acquire_frame(timestamp_ns) : nullptr;
}

}  // namespace artlet::runtime::art::camera
