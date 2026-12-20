#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

#include "graphics/hardware_buffer.hpp"

namespace artlet::gfx {

struct FrameSnapshot;

// State belonging to SurfaceFlinger's buffer-state layers on Android.
// Artlet latches CPU snapshots and composites them in the window scene.
struct SurfaceLayer {
    std::shared_ptr<const FrameSnapshot> source, frame;
    ahb::Rect source_crop{};
    int transform = 0;
    bool dirty = false;
    bool has_color = false;
    float red = 0, green = 0, blue = 0, color_alpha = 0;
    int32_t dataspace = 0, color_dataspace = 0;
    std::array<float, 10> mastering{};
    std::array<float, 2> light{};
    float brightness = 1, desired_brightness = 1, headroom = 0;
    float frame_rate = 0;
    int8_t compatibility = 0, change_strategy = 0;
    bool back_pressure = false;
    std::vector<ahb::Rect> damage;
    int64_t vsync_id = -1;
    void rebuild(bool opaque, uint64_t sequence);
};

struct PendingBuffer {
    PendingBuffer(ahb::Buffer*, int fd);
    ~PendingBuffer();
    PendingBuffer(const PendingBuffer&) = delete;
    PendingBuffer& operator=(const PendingBuffer&) = delete;
    bool ready() const;
    std::shared_ptr<const FrameSnapshot> latch(int64_t time) const;
    ahb::Buffer* buffer;
    int fence;
};

struct TransactionStats {
    struct Surface { uint64_t id; int64_t acquire_time; };
    int64_t latch_time = -1;
    std::vector<Surface> surfaces;
};

struct TransactionListener {
    void* context;
    std::function<void(void*, const TransactionStats*)> function;
    bool complete;
};

}  // namespace artlet::gfx
