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

// HostCameraDevice executes each capture job serially on one worker thread with
// a shared timestamp_ns across all targets (Preview, YUV ImageReader, JPEG).
// Pinning the acquired immutable CameraFrame by (camera_id, session_gen, timestamp_ns)
// ensures every target of a single capture sees the exact same live frame without
// adding new JNI signatures.
struct CaptureFramePin {
    int32_t camera_id = -1;
    uint64_t session_gen = 0;
    int64_t timestamp_ns = -1;
    std::shared_ptr<const CameraFrame> frame;
};

thread_local CaptureFramePin tls_capture_pin;
thread_local std::vector<uint8_t> tls_scaled_scratch;

bool is_supported_jpeg_blob(int32_t hal_format, int32_t dataspace) {
    return hal_format == kHalBlob && (dataspace == 0 || dataspace == kDataspaceJfif);
}

std::shared_ptr<const CameraFrame> acquire_pinned_frame(int32_t camera_id,
                                                        int64_t timestamp_ns,
                                                        bool reuse_latest_for_jpeg) {
    auto& reg = CameraSourceRegistry::instance();
    const uint64_t session_gen = reg.session_generation(camera_id);

    if (reuse_latest_for_jpeg) {
        if (tls_capture_pin.frame &&
            tls_capture_pin.camera_id == camera_id &&
            tls_capture_pin.session_gen == session_gen) {
            return tls_capture_pin.frame;
        }
        return reg.acquire_frame(camera_id, 0);
    }

    if (tls_capture_pin.frame &&
        tls_capture_pin.camera_id == camera_id &&
        tls_capture_pin.session_gen == session_gen &&
        tls_capture_pin.timestamp_ns == timestamp_ns) {
        return tls_capture_pin.frame;
    }

    auto frame = reg.acquire_frame(camera_id, timestamp_ns);
    tls_capture_pin.camera_id = camera_id;
    tls_capture_pin.session_gen = session_gen;
    tls_capture_pin.timestamp_ns = timestamp_ns;
    tls_capture_pin.frame = frame;
    return frame;
}

void resolve_frame_transform(int32_t camera_id,
                             const CameraFrame& src,
                             bool is_preview_target,
                             CameraFitMode* out_fit,
                             int32_t* out_rot_cw) {
    if (!src.is_live) {
        *out_fit = CameraFitMode::Cover;
        *out_rot_cw = 0;
        return;
    }
    const auto& reg = CameraSourceRegistry::instance();
    *out_fit = reg.live_fit_mode();
    const CameraRotationMode rot = reg.live_rotation_mode();
    if (rot == CameraRotationMode::Auto) {
        // Artlet preview surfaces (SurfaceView / SurfaceTexture) render buffers upright
        // without applying a Camera2 sensor buffer transform, whereas ImageReader and
        // JPEG consumers expect pixels in sensor coordinates (rotated by SENSOR_ORIENTATION).
        if (is_preview_target) {
            *out_rot_cw = 0;
        } else {
            const int32_t sensor_ori = ((reg.slot_config(camera_id).orientation % 360) + 360) % 360;
            *out_rot_cw = (360 - sensor_ori) % 360;
        }
    } else {
        *out_rot_cw = static_cast<int32_t>(rot);
    }
}

void compute_normalized_crop(int32_t crop_l,
                             int32_t crop_t,
                             int32_t crop_r,
                             int32_t crop_b,
                             int32_t sensor_w,
                             int32_t sensor_h,
                             double* u0,
                             double* v0,
                             double* u1,
                             double* v1) {
    *u0 = 0.0;
    *v0 = 0.0;
    *u1 = 1.0;
    *v1 = 1.0;
    if (sensor_w > 0 && sensor_h > 0 && crop_r > crop_l && crop_b > crop_t) {
        *u0 = std::clamp(static_cast<double>(crop_l) / static_cast<double>(sensor_w), 0.0, 1.0);
        *v0 = std::clamp(static_cast<double>(crop_t) / static_cast<double>(sensor_h), 0.0, 1.0);
        *u1 = std::clamp(static_cast<double>(crop_r) / static_cast<double>(sensor_w), *u0 + 1e-4, 1.0);
        *v1 = std::clamp(static_cast<double>(crop_b) / static_cast<double>(sensor_h), *v0 + 1e-4, 1.0);
    }
}

bool is_exact_identity_frame(const CameraFrame& src,
                             int32_t dst_w,
                             int32_t dst_h,
                             int32_t crop_l,
                             int32_t crop_t,
                             int32_t crop_r,
                             int32_t crop_b,
                             int32_t sensor_w,
                             int32_t sensor_h,
                             CameraFitMode fit,
                             int32_t rot_cw) {
    if (rot_cw != 0 || src.width != dst_w || src.height != dst_h || src.stride_bytes != dst_w * 4) {
        return false;
    }
    (void)fit;  // Identical aspect ratio behaves identically under Cover and Contain.
    double u0 = 0.0, v0 = 0.0, u1 = 1.0, v1 = 1.0;
    compute_normalized_crop(crop_l, crop_t, crop_r, crop_b, sensor_w, sensor_h, &u0, &v0, &u1, &v1);
    return u0 < 1e-4 && v0 < 1e-4 && (1.0 - u1) < 1e-4 && (1.0 - v1) < 1e-4;
}

inline void sample_bilinear_rgba(const uint8_t* src_px,
                                 int32_t src_w,
                                 int32_t src_h,
                                 int32_t src_stride,
                                 double fx,
                                 double fy,
                                 uint8_t* dst_px) {
    const int32_t max_x = src_w - 1;
    const int32_t max_y = src_h - 1;
    const double cx = std::clamp(fx, 0.0, static_cast<double>(max_x));
    const double cy = std::clamp(fy, 0.0, static_cast<double>(max_y));
    const int32_t x0 = static_cast<int32_t>(cx);
    const int32_t y0 = static_cast<int32_t>(cy);
    const int32_t x1 = std::min(x0 + 1, max_x);
    const int32_t y1 = std::min(y0 + 1, max_y);
    const double wx1 = cx - static_cast<double>(x0);
    const double wy1 = cy - static_cast<double>(y0);
    const double wx0 = 1.0 - wx1;
    const double wy0 = 1.0 - wy1;

    const uint8_t* row0 = src_px + static_cast<size_t>(y0) * static_cast<size_t>(src_stride);
    const uint8_t* row1 = src_px + static_cast<size_t>(y1) * static_cast<size_t>(src_stride);
    const uint8_t* p00 = row0 + x0 * 4;
    const uint8_t* p10 = row0 + x1 * 4;
    const uint8_t* p01 = row1 + x0 * 4;
    const uint8_t* p11 = row1 + x1 * 4;

    const double w00 = wx0 * wy0;
    const double w10 = wx1 * wy0;
    const double w01 = wx0 * wy1;
    const double w11 = wx1 * wy1;

    for (int c = 0; c < 3; ++c) {
        const double val = p00[c] * w00 + p10[c] * w10 + p01[c] * w01 + p11[c] * w11;
        dst_px[c] = static_cast<uint8_t>(std::clamp(std::lround(val), 0L, 255L));
    }
    dst_px[3] = 255;
}

inline void rotated_to_source_coords(double rx,
                                     double ry,
                                     int32_t src_w,
                                     int32_t src_h,
                                     int32_t rot_cw,
                                     double* fx,
                                     double* fy) {
    switch (rot_cw) {
        case 90:
            *fx = ry;
            *fy = static_cast<double>(src_h - 1) - rx;
            break;
        case 180:
            *fx = static_cast<double>(src_w - 1) - rx;
            *fy = static_cast<double>(src_h - 1) - ry;
            break;
        case 270:
            *fx = static_cast<double>(src_w - 1) - ry;
            *fy = rx;
            break;
        default:
            *fx = rx;
            *fy = ry;
            break;
    }
}

// Applies optional CW rotation (for live frames), sensor active-array crop, and
// aspect fit (cover center-crop or contain letterbox/pillarbox), then bilinear-resamples
// into tightly packed RGBA8888 (dst_w x dst_h).
void crop_and_scale_rgba(const CameraFrame& src,
                         int32_t dst_w,
                         int32_t dst_h,
                         int32_t crop_l,
                         int32_t crop_t,
                         int32_t crop_r,
                         int32_t crop_b,
                         int32_t sensor_w,
                         int32_t sensor_h,
                         CameraFitMode fit,
                         int32_t rot_cw,
                         std::vector<uint8_t>* out_rgba) {
    out_rgba->resize(static_cast<size_t>(dst_w) * static_cast<size_t>(dst_h) * 4u);

    if (is_exact_identity_frame(src, dst_w, dst_h, crop_l, crop_t, crop_r, crop_b,
                                sensor_w, sensor_h, fit, rot_cw)) {
        std::memcpy(out_rgba->data(), src.rgba.data(), out_rgba->size());
        return;
    }

    double u0 = 0.0, v0 = 0.0, u1 = 1.0, v1 = 1.0;
    compute_normalized_crop(crop_l, crop_t, crop_r, crop_b, sensor_w, sensor_h, &u0, &v0, &u1, &v1);

    const int32_t rot_w = (rot_cw == 90 || rot_cw == 270) ? src.height : src.width;
    const int32_t rot_h = (rot_cw == 90 || rot_cw == 270) ? src.width : src.height;
    const uint8_t* src_px = src.rgba.data();
    uint8_t* dst_px = out_rgba->data();

    if (fit == CameraFitMode::Contain) {
        // Compute effective cropped source region first, then aspect-fit it inside
        // dst_w x dst_h with black letterbox/pillarbox bars so non-proportional
        // SCALER_CROP_REGION values never stretch the image.
        const double rx0 = u0 * static_cast<double>(rot_w);
        const double ry0 = v0 * static_cast<double>(rot_h);
        const double rw = std::max(1.0, (u1 - u0) * static_cast<double>(rot_w));
        const double rh = std::max(1.0, (v1 - v0) * static_cast<double>(rot_h));
        const double crop_aspect = rw / rh;
        const double dst_aspect = static_cast<double>(dst_w) / std::max(1.0, static_cast<double>(dst_h));
        double bx0 = 0.0, bx1 = 1.0, by0 = 0.0, by1 = 1.0;
        if (crop_aspect > dst_aspect * 1.001) {
            const double frac_h = dst_aspect / crop_aspect;
            by0 = (1.0 - frac_h) * 0.5;
            by1 = by0 + frac_h;
        } else if (dst_aspect > crop_aspect * 1.001) {
            const double frac_w = crop_aspect / dst_aspect;
            bx0 = (1.0 - frac_w) * 0.5;
            bx1 = bx0 + frac_w;
        }
        const double bw = std::max(1e-6, bx1 - bx0);
        const double bh = std::max(1e-6, by1 - by0);

        for (int32_t y = 0; y < dst_h; ++y) {
            const double ny = (static_cast<double>(y) + 0.5) / static_cast<double>(dst_h);
            uint8_t* dst_row = dst_px + static_cast<size_t>(y) * static_cast<size_t>(dst_w) * 4u;
            if (ny < by0 || ny >= by1) {
                for (int32_t x = 0; x < dst_w; ++x) {
                    dst_row[x * 4 + 0] = 0;
                    dst_row[x * 4 + 1] = 0;
                    dst_row[x * 4 + 2] = 0;
                    dst_row[x * 4 + 3] = 255;
                }
                continue;
            }
            const double ry = ry0 + ((ny - by0) / bh) * rh - 0.5;
            for (int32_t x = 0; x < dst_w; ++x) {
                const double nx = (static_cast<double>(x) + 0.5) / static_cast<double>(dst_w);
                if (nx < bx0 || nx >= bx1) {
                    dst_row[x * 4 + 0] = 0;
                    dst_row[x * 4 + 1] = 0;
                    dst_row[x * 4 + 2] = 0;
                    dst_row[x * 4 + 3] = 255;
                    continue;
                }
                const double rx = rx0 + ((nx - bx0) / bw) * rw - 0.5;
                double fx = 0.0, fy = 0.0;
                rotated_to_source_coords(rx, ry, src.width, src.height, rot_cw, &fx, &fy);
                sample_bilinear_rgba(src_px, src.width, src.height, src.stride_bytes,
                                     fx, fy, dst_row + x * 4);
            }
        }
        return;
    }

    // Cover mode: center-crop to destination aspect ratio so 4:3 <-> 16:9 never stretches.
    double rx0 = u0 * static_cast<double>(rot_w);
    double ry0 = v0 * static_cast<double>(rot_h);
    double rw = (u1 - u0) * static_cast<double>(rot_w);
    double rh = (v1 - v0) * static_cast<double>(rot_h);

    const double src_aspect = rw / std::max(1.0, rh);
    const double dst_aspect = static_cast<double>(dst_w) / static_cast<double>(dst_h);
    if (src_aspect > dst_aspect * 1.001) {
        const double new_rw = rh * dst_aspect;
        rx0 += (rw - new_rw) * 0.5;
        rw = new_rw;
    } else if (dst_aspect > src_aspect * 1.001) {
        const double new_rh = rw / dst_aspect;
        ry0 += (rh - new_rh) * 0.5;
        rh = new_rh;
    }

    const double scale_x = rw / static_cast<double>(dst_w);
    const double scale_y = rh / static_cast<double>(dst_h);

    if (rot_cw == 0) {
        const int32_t max_x = src.width - 1;
        const int32_t max_y = src.height - 1;
        for (int32_t y = 0; y < dst_h; ++y) {
            const double fy = std::clamp(ry0 + (static_cast<double>(y) + 0.5) * scale_y - 0.5,
                                         0.0, static_cast<double>(max_y));
            const int32_t y0 = static_cast<int32_t>(fy);
            const int32_t y1 = std::min(y0 + 1, max_y);
            const double wy1 = fy - static_cast<double>(y0);
            const double wy0 = 1.0 - wy1;
            const uint8_t* row0 = src_px + static_cast<size_t>(y0) * static_cast<size_t>(src.stride_bytes);
            const uint8_t* row1 = src_px + static_cast<size_t>(y1) * static_cast<size_t>(src.stride_bytes);
            uint8_t* dst_row = dst_px + static_cast<size_t>(y) * static_cast<size_t>(dst_w) * 4u;

            for (int32_t x = 0; x < dst_w; ++x) {
                const double fx = std::clamp(rx0 + (static_cast<double>(x) + 0.5) * scale_x - 0.5,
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
        return;
    }

    for (int32_t y = 0; y < dst_h; ++y) {
        const double ry = ry0 + (static_cast<double>(y) + 0.5) * scale_y - 0.5;
        uint8_t* dst_row = dst_px + static_cast<size_t>(y) * static_cast<size_t>(dst_w) * 4u;
        for (int32_t x = 0; x < dst_w; ++x) {
            const double rx = rx0 + (static_cast<double>(x) + 0.5) * scale_x - 0.5;
            double fx = 0.0, fy = 0.0;
            rotated_to_source_coords(rx, ry, src.width, src.height, rot_cw, &fx, &fy);
            sample_bilinear_rgba(src_px, src.width, src.height, src.stride_bytes,
                                 fx, fy, dst_row + x * 4);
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
    auto src = acquire_pinned_frame(camera_id, -1, /*reuse_latest_for_jpeg=*/true);
    if (!src || src->rgba.empty() || src->width <= 0 || src->height <= 0) {
        return false;
    }
    CameraFitMode fit = CameraFitMode::Cover;
    int32_t rot_cw = 0;
    resolve_frame_transform(camera_id, *src, /*is_preview_target=*/false, &fit, &rot_cw);
    crop_and_scale_rgba(*src, dst_w, dst_h, crop_l, crop_t, crop_r, crop_b,
                        sensor_w, sensor_h, fit, rot_cw, out_rgba);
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
        // Pin the frame for this timestamp_ns before returning 1 so the immediate
        // copy_camera_cropped_rgba() call for JPEG uses the exact same live frame.
        (void)acquire_pinned_frame(camera_id, timestamp_ns, /*reuse_latest_for_jpeg=*/false);
        return 1;
    }

    const int32_t dst_w = (target_w > 0) ? target_w : desc.width;
    const int32_t dst_h = (target_h > 0) ? target_h : desc.height;
    if (dst_w <= 0 || dst_h <= 0 || dst_w > kMaxTargetDim || dst_h > kMaxTargetDim) {
        return -2;
    }

    auto src = acquire_pinned_frame(camera_id, timestamp_ns, /*reuse_latest_for_jpeg=*/false);
    if (!src || src->rgba.empty() || src->width <= 0 || src->height <= 0) {
        return -2;
    }

    const bool is_preview = (desc.kind != gfx::ChildSurfaceKind::ImageReaderConsumer);
    CameraFitMode fit = CameraFitMode::Cover;
    int32_t rot_cw = 0;
    resolve_frame_transform(camera_id, *src, is_preview, &fit, &rot_cw);

    const uint8_t* pixels = nullptr;
    int32_t stride_bytes = dst_w * 4;
    if (is_exact_identity_frame(*src, dst_w, dst_h, crop_l, crop_t, crop_r, crop_b,
                                sensor_w, sensor_h, fit, rot_cw)) {
        pixels = src->rgba.data();
        stride_bytes = src->stride_bytes;
    } else {
        crop_and_scale_rgba(*src, dst_w, dst_h, crop_l, crop_t, crop_r, crop_b,
                            sensor_w, sensor_h, fit, rot_cw, &tls_scaled_scratch);
        pixels = tls_scaled_scratch.data();
    }

    if (desc.kind == gfx::ChildSurfaceKind::ImageReaderConsumer) {
        // Route directly into ImageReaderQueue (do NOT also call publish_rgba to avoid double-enqueue).
        const bool ok = media::ImageReaderRegistry::instance().enqueue_rgba(
            sid, pixels, dst_w, dst_h, stride_bytes, timestamp_ns, true);
        return ok ? 0 : -2;
    }

    // Preview target (SurfaceViewLayer or SurfaceTextureProducer).
    const bool ok = gfx::HostSurfaceRegistry::instance().publish_rgba(
        sid, pixels, dst_w, dst_h, stride_bytes, timestamp_ns);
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
