#include "runtime/camera/camera_frame_router.hpp"

#include "graphics/host_surface_registry.hpp"
#include "runtime/camera/camera_frame_source.hpp"
#include "runtime/media/image_reader_queue.hpp"
#include "runtime/opengl_jni.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace artlet::runtime::art::camera {
namespace {

constexpr int32_t kHalBlob = 0x21;
constexpr int32_t kDataspaceJfif = (2 << 16) | (3 << 22) | (1 << 27);
constexpr int32_t kMaxTargetDim = 4096;

bool is_supported_jpeg_blob(int32_t hal_format, int32_t dataspace) {
    return hal_format == kHalBlob && (dataspace == 0 || dataspace == kDataspaceJfif);
}

// Maps the requested sensor active-array crop region onto source image coordinates,
// then aspect-crops to match the destination aspect ratio (center-crop, no distortion)
// and bilinear-resamples into tightly packed RGBA8888 (dst_w x dst_h).
void crop_and_scale_rgba(const CameraFrame& src,
                         int32_t dst_w,
                         int32_t dst_h,
                         int32_t crop_l,
                         int32_t crop_t,
                         int32_t crop_r,
                         int32_t crop_b,
                         int32_t sensor_w,
                         int32_t sensor_h,
                         std::vector<uint8_t>* out_rgba) {
    out_rgba->resize(static_cast<size_t>(dst_w) * static_cast<size_t>(dst_h) * 4u);

    double u0 = 0.0, v0 = 0.0, u1 = 1.0, v1 = 1.0;
    if (sensor_w > 0 && sensor_h > 0 && crop_r > crop_l && crop_b > crop_t) {
        u0 = std::clamp(static_cast<double>(crop_l) / static_cast<double>(sensor_w), 0.0, 1.0);
        v0 = std::clamp(static_cast<double>(crop_t) / static_cast<double>(sensor_h), 0.0, 1.0);
        u1 = std::clamp(static_cast<double>(crop_r) / static_cast<double>(sensor_w), u0 + 1e-4, 1.0);
        v1 = std::clamp(static_cast<double>(crop_b) / static_cast<double>(sensor_h), v0 + 1e-4, 1.0);
    }

    double sx0 = u0 * static_cast<double>(src.width);
    double sy0 = v0 * static_cast<double>(src.height);
    double sw = (u1 - u0) * static_cast<double>(src.width);
    double sh = (v1 - v0) * static_cast<double>(src.height);

    // Center-crop to destination aspect ratio so 4:3 <-> 16:9 never stretches barcodes/QR codes.
    const double src_aspect = sw / std::max(1.0, sh);
    const double dst_aspect = static_cast<double>(dst_w) / static_cast<double>(dst_h);
    if (src_aspect > dst_aspect * 1.001) {
        const double new_sw = sh * dst_aspect;
        sx0 += (sw - new_sw) * 0.5;
        sw = new_sw;
    } else if (dst_aspect > src_aspect * 1.001) {
        const double new_sh = sw / dst_aspect;
        sy0 += (sh - new_sh) * 0.5;
        sh = new_sh;
    }

    // Fast path: exact 1:1 copy.
    if (src.width == dst_w && src.height == dst_h &&
        std::abs(sx0) < 0.01 && std::abs(sy0) < 0.01 &&
        std::abs(sw - dst_w) < 0.01 && std::abs(sh - dst_h) < 0.01 &&
        src.stride_bytes == dst_w * 4) {
        std::memcpy(out_rgba->data(), src.rgba.data(), out_rgba->size());
        return;
    }

    const uint8_t* src_px = src.rgba.data();
    uint8_t* dst_px = out_rgba->data();
    const double scale_x = sw / static_cast<double>(dst_w);
    const double scale_y = sh / static_cast<double>(dst_h);
    const int32_t max_x = src.width - 1;
    const int32_t max_y = src.height - 1;

    for (int32_t y = 0; y < dst_h; ++y) {
        const double fy = std::clamp(sy0 + (static_cast<double>(y) + 0.5) * scale_y - 0.5,
                                     0.0, static_cast<double>(max_y));
        const int32_t y0 = static_cast<int32_t>(fy);
        const int32_t y1 = std::min(y0 + 1, max_y);
        const double wy1 = fy - static_cast<double>(y0);
        const double wy0 = 1.0 - wy1;
        const uint8_t* row0 = src_px + static_cast<size_t>(y0) * static_cast<size_t>(src.stride_bytes);
        const uint8_t* row1 = src_px + static_cast<size_t>(y1) * static_cast<size_t>(src.stride_bytes);
        uint8_t* dst_row = dst_px + static_cast<size_t>(y) * static_cast<size_t>(dst_w) * 4u;

        for (int32_t x = 0; x < dst_w; ++x) {
            const double fx = std::clamp(sx0 + (static_cast<double>(x) + 0.5) * scale_x - 0.5,
                                         0.0, static_cast<double>(max_x));
            const int32_t x0 = static_cast<int32_t>(fx);
            const int32_t x1 = std::min(x0 + 1, max_x);
            const double wx1 = fx - static_cast<double>(x0);
            const double wx0 = 1.0 - wx1;

            const double w00 = wx0 * wy0;
            const double w10 = wx1 * wy0;
            const double w01 = wx0 * wy1;
            const double w11 = wx1 * wy1;

            const uint8_t* p00 = row0 + x0 * 4;
            const uint8_t* p10 = row0 + x1 * 4;
            const uint8_t* p01 = row1 + x0 * 4;
            const uint8_t* p11 = row1 + x1 * 4;

            for (int c = 0; c < 3; ++c) {
                const double val = p00[c] * w00 + p10[c] * w10 + p01[c] * w01 + p11[c] * w11;
                dst_row[x * 4 + c] = static_cast<uint8_t>(std::clamp(std::lround(val), 0L, 255L));
            }
            dst_row[x * 4 + 3] = 255;
        }
    }
}

}  // namespace

uint64_t resolve_camera_surface_info(JNIEnv* env, jobject surface, int32_t out_info[5]) {
    if (!env || !surface) return 0;
    const uint64_t sid = surface_id_from_java_surface(env, surface);
    if (sid == 0) return 0;
    gfx::CameraSurfaceDesc desc{};
    if (!gfx::HostSurfaceRegistry::instance().describe_camera_surface(sid, &desc) || !desc.alive) {
        return 0;
    }
    if (out_info) {
        out_info[0] = desc.width;
        out_info[1] = desc.height;
        out_info[2] = desc.hal_format;
        out_info[3] = desc.dataspace;
        out_info[4] = (desc.kind == gfx::ChildSurfaceKind::ImageReaderConsumer) ? 1 : 0;
    }
    return sid;
}

bool copy_camera_cropped_rgba(int32_t camera_id,
                              int32_t dst_w,
                              int32_t dst_h,
                              int32_t crop_l,
                              int32_t crop_t,
                              int32_t crop_r,
                              int32_t crop_b,
                              int32_t sensor_w,
                              int32_t sensor_h,
                              std::vector<uint8_t>* out_rgba) {
    if (!out_rgba || dst_w <= 0 || dst_h <= 0 || dst_w > kMaxTargetDim || dst_h > kMaxTargetDim) {
        return false;
    }
    if (!CameraSourceRegistry::instance().is_session_open(camera_id)) {
        return false;
    }
    auto src = CameraSourceRegistry::instance().acquire_frame(camera_id, 0);
    if (!src || src->rgba.empty() || src->width <= 0 || src->height <= 0) {
        return false;
    }
    crop_and_scale_rgba(*src, dst_w, dst_h, crop_l, crop_t, crop_r, crop_b,
                        sensor_w, sensor_h, out_rgba);
    return true;
}

int32_t deliver_camera_frame_to_surface(JNIEnv* env,
                                        jobject surface,
                                        int32_t camera_id,
                                        int32_t target_w,
                                        int32_t target_h,
                                        int32_t crop_l,
                                        int32_t crop_t,
                                        int32_t crop_r,
                                        int32_t crop_b,
                                        int32_t sensor_w,
                                        int32_t sensor_h,
                                        int64_t timestamp_ns) {
    if (!CameraSourceRegistry::instance().is_session_open(camera_id)) {
        return -2;
    }
    const uint64_t sid = surface_id_from_java_surface(env, surface);
    if (sid == 0) return -1;

    gfx::CameraSurfaceDesc desc{};
    if (!gfx::HostSurfaceRegistry::instance().describe_camera_surface(sid, &desc) || !desc.alive) {
        return -1;
    }

    if (desc.kind == gfx::ChildSurfaceKind::ImageReaderConsumer && desc.hal_format == kHalBlob) {
        if (!is_supported_jpeg_blob(desc.hal_format, desc.dataspace)) {
            return -2;
        }
        // Signal caller to encode JPEG bytes via Bitmap.compress and call deliver_camera_jpeg_to_surface.
        return 1;
    }

    const int32_t dst_w = (target_w > 0) ? target_w : desc.width;
    const int32_t dst_h = (target_h > 0) ? target_h : desc.height;
    if (dst_w <= 0 || dst_h <= 0 || dst_w > kMaxTargetDim || dst_h > kMaxTargetDim) {
        return -2;
    }

    auto src = CameraSourceRegistry::instance().acquire_frame(camera_id, timestamp_ns);
    if (!src || src->rgba.empty() || src->width <= 0 || src->height <= 0) {
        return -2;
    }

    std::vector<uint8_t> scaled;
    crop_and_scale_rgba(*src, dst_w, dst_h, crop_l, crop_t, crop_r, crop_b,
                        sensor_w, sensor_h, &scaled);

    if (desc.kind == gfx::ChildSurfaceKind::ImageReaderConsumer) {
        // Route directly into ImageReaderQueue (do NOT also call publish_rgba to avoid double-enqueue).
        const bool ok = media::ImageReaderRegistry::instance().enqueue_rgba(
            sid, scaled.data(), dst_w, dst_h, dst_w * 4, timestamp_ns, true);
        return ok ? 0 : -2;
    }

    // Preview target (SurfaceViewLayer or SurfaceTextureProducer).
    const bool ok = gfx::HostSurfaceRegistry::instance().publish_rgba(
        sid, scaled.data(), dst_w, dst_h, dst_w * 4, timestamp_ns);
    return ok ? 0 : -2;
}

bool deliver_camera_jpeg_to_surface(JNIEnv* env,
                                    jobject surface,
                                    const uint8_t* jpeg_bytes,
                                    size_t jpeg_len,
                                    int32_t width,
                                    int32_t height,
                                    int64_t timestamp_ns) {
    if (!env || !surface || !jpeg_bytes || jpeg_len == 0) return false;
    const uint64_t sid = surface_id_from_java_surface(env, surface);
    if (sid == 0) return false;
    return media::ImageReaderRegistry::instance().enqueue_jpeg(
        sid, jpeg_bytes, jpeg_len, width, height, timestamp_ns);
}

}  // namespace artlet::runtime::art::camera
