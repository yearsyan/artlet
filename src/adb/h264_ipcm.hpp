#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace artlet::adb {

// Pure C++20 zero-dependency Annex-B H.264 I_PCM encoder (Constrained Baseline, BT.601 full-range).
// Produces spec-compliant SPS/PPS + IDR frames decoded natively by FFmpeg / scrcpy with zero
// buffering latency, zero external encoder libraries, and ~1 ms encode time at 720p.
class H264IpcmEncoder {
public:
    // Encodes Annex-B SPS + PPS configuration NAL units for (width x height).
    // Dimensions are rounded down to even >= 16 if needed (cropped via SPS frame_cropping_flag).
    static bool encode_sps_pps(uint32_t width,
                               uint32_t height,
                               std::vector<uint8_t>* out_annexb);

    // Encodes an RGBA8888 frame (or optionally scaled via nearest/box to target_w x target_h)
    // into a single Annex-B IDR slice NAL unit using H.264 I_PCM macroblocks.
    // When prefix_bytes > 0, reserves that many leading bytes in *out_annexb so callers can
    // write framing metadata in place without copying the full IDR payload.
    static bool encode_idr_rgba(const uint8_t* rgba,
                                uint32_t src_w,
                                uint32_t src_h,
                                uint32_t src_stride,
                                uint32_t target_w,
                                uint32_t target_h,
                                uint32_t idr_pic_id,
                                std::vector<uint8_t>* out_annexb,
                                size_t prefix_bytes = 0);
};

}  // namespace artlet::adb
