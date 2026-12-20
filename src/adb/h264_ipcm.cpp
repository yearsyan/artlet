#include "adb/h264_ipcm.hpp"

#include <algorithm>
#include <cstring>

namespace artlet::adb {
namespace {

class BitWriter {
public:
    void write_bits(uint32_t val, int count) {
        for (int i = count - 1; i >= 0; --i) {
            write_bit((val >> i) & 1u);
        }
    }

    void write_bit(uint32_t bit) {
        cur_ = static_cast<uint8_t>((cur_ << 1) | (bit & 1u));
        ++bits_;
        if (bits_ == 8) {
            bytes_.push_back(cur_);
            cur_ = 0;
            bits_ = 0;
        }
    }

    void write_ue(uint32_t v) {
        const uint32_t code = v + 1u;
        int len = 0;
        for (uint32_t tmp = code; tmp > 0; tmp >>= 1) ++len;
        for (int i = 0; i < len - 1; ++i) write_bit(0);
        write_bits(code, len);
    }

    void write_se(int32_t v) {
        const uint32_t mapped = (v <= 0) ? static_cast<uint32_t>(-2 * v)
                                         : static_cast<uint32_t>(2 * v - 1);
        write_ue(mapped);
    }

    // Pad with 0 bits to byte boundary (used for H.264 I_PCM pcm_alignment_zero_bit).
    void align_zero_bits() {
        if (bits_ != 0) {
            cur_ = static_cast<uint8_t>(cur_ << (8 - bits_));
            bytes_.push_back(cur_);
            cur_ = 0;
            bits_ = 0;
        }
    }

    // Write RBSP trailing stop bit (1) followed by zero padding to byte boundary.
    void write_rbsp_trailing_bits() {
        write_bit(1);
        align_zero_bits();
    }

    const std::vector<uint8_t>& bytes() const { return bytes_; }

private:
    std::vector<uint8_t> bytes_;
    uint8_t cur_ = 0;
    int bits_ = 0;
};

int append_nal_ebsp(std::vector<uint8_t>& out, uint8_t nal_header, const std::vector<uint8_t>& rbsp) {
    out.push_back(0x00);
    out.push_back(0x00);
    out.push_back(0x00);
    out.push_back(0x01);
    out.push_back(nal_header);
    int zeros = 0;
    for (uint8_t b : rbsp) {
        if (zeros == 2 && b <= 0x03u) {
            out.push_back(0x03u);
            zeros = 0;
        }
        out.push_back(b);
        zeros = (b == 0x00u) ? (zeros + 1) : 0;
    }
    return zeros;
}

inline uint8_t clamp_pcm(int v) {
    if (v <= 1) return 1u;  // >= 1 guarantees zero start-code emulation conflicts in I_PCM payload.
    if (v >= 255) return 255u;
    return static_cast<uint8_t>(v);
}

inline uint8_t rgb_to_y(int r, int g, int b) {
    return clamp_pcm((77 * r + 150 * g + 29 * b + 128) >> 8);
}

inline uint8_t rgb_to_u(int r, int g, int b) {
    return clamp_pcm(((-43 * r - 85 * g + 128 * b + 128) >> 8) + 128);
}

inline uint8_t rgb_to_v(int r, int g, int b) {
    return clamp_pcm(((128 * r - 107 * g - 21 * b + 128) >> 8) + 128);
}

}  // namespace

bool H264IpcmEncoder::encode_sps_pps(uint32_t width,
                                     uint32_t height,
                                     std::vector<uint8_t>* out_annexb) {
    if (!out_annexb || width < 16u || height < 16u || width > 4096u || height > 4096u) {
        return false;
    }
    const uint32_t even_w = width & ~1u;
    const uint32_t even_h = height & ~1u;
    const uint32_t mb_w = (even_w + 15u) / 16u;
    const uint32_t mb_h = (even_h + 15u) / 16u;
    const uint32_t coded_w = mb_w * 16u;
    const uint32_t coded_h = mb_h * 16u;
    const uint32_t crop_r = (coded_w - even_w) / 2u;
    const uint32_t crop_b = (coded_h - even_h) / 2u;

    out_annexb->clear();
    out_annexb->reserve(64);

    // ---- SPS (NAL type 7, nal_ref_idc 3 -> 0x67) ----
    {
        BitWriter sps;
        sps.write_bits(66u, 8);    // profile_idc = Constrained Baseline
        sps.write_bits(0xC0u, 8);  // constraint_set0_flag=1, constraint_set1_flag=1
        sps.write_bits(51u, 8);    // level_idc = 5.1 (allows high I_PCM bitrates up to 4K)
        sps.write_ue(0u);          // seq_parameter_set_id
        sps.write_ue(0u);          // log2_max_frame_num_minus4 (frame_num = 4 bits)
        sps.write_ue(2u);          // pic_order_cnt_type = 2 (no POC in slice header)
        sps.write_ue(0u);          // max_num_ref_frames = 0 (IDR-only)
        sps.write_bit(0u);         // gaps_in_frame_num_value_allowed_flag
        sps.write_ue(mb_w - 1u);   // pic_width_in_mbs_minus1
        sps.write_ue(mb_h - 1u);   // pic_height_in_map_units_minus1
        sps.write_bit(1u);         // frame_mbs_only_flag
        sps.write_bit(1u);         // direct_8x8_inference_flag
        if (crop_r > 0 || crop_b > 0) {
            sps.write_bit(1u);     // frame_cropping_flag
            sps.write_ue(0u);      // left
            sps.write_ue(crop_r);  // right
            sps.write_ue(0u);      // top
            sps.write_ue(crop_b);  // bottom
        } else {
            sps.write_bit(0u);
        }
        // VUI parameters: full-range BT.601 color + zero frame reordering latency.
        sps.write_bit(1u);         // vui_parameters_present_flag
        sps.write_bit(0u);         // aspect_ratio_info_present_flag
        sps.write_bit(0u);         // overscan_info_present_flag
        sps.write_bit(1u);         // video_signal_type_present_flag
        sps.write_bits(5u, 3);     // video_format = Unspecified
        sps.write_bit(1u);         // video_full_range_flag = 1 (0..255)
        sps.write_bit(1u);         // colour_description_present_flag
        sps.write_bits(1u, 8);     // colour_primaries = BT.709
        sps.write_bits(1u, 8);     // transfer_characteristics = BT.709
        sps.write_bits(6u, 8);     // matrix_coefficients = SMPTE 170M (BT.601)
        sps.write_bit(0u);         // chroma_loc_info_present_flag
        sps.write_bit(0u);         // timing_info_present_flag
        sps.write_bit(0u);         // nal_hrd_parameters_present_flag
        sps.write_bit(0u);         // vcl_hrd_parameters_present_flag
        sps.write_bit(0u);         // pic_struct_present_flag
        sps.write_bit(1u);         // bitstream_restriction_flag
        sps.write_bit(1u);         // motion_vectors_over_pic_boundaries_flag
        sps.write_ue(0u);          // max_bytes_per_pic_denom = 0 (unrestricted for I_PCM)
        sps.write_ue(0u);          // max_bits_per_mb_denom = 0 (unrestricted for I_PCM)
        sps.write_ue(0u);          // log2_max_mv_length_horizontal
        sps.write_ue(0u);          // log2_max_mv_length_vertical
        sps.write_ue(0u);          // max_num_reorder_frames = 0 (zero buffering delay)
        sps.write_ue(1u);          // max_dec_frame_buffering = 1
        sps.write_rbsp_trailing_bits();
        (void)append_nal_ebsp(*out_annexb, 0x67u, sps.bytes());
    }

    // ---- PPS (NAL type 8, nal_ref_idc 3 -> 0x68) ----
    {
        BitWriter pps;
        pps.write_ue(0u);          // pic_parameter_set_id
        pps.write_ue(0u);          // seq_parameter_set_id
        pps.write_bit(0u);         // entropy_coding_mode_flag = CAVLC
        pps.write_bit(0u);         // bottom_field_pic_order_in_frame_present_flag
        pps.write_ue(0u);          // num_slice_groups_minus1
        pps.write_ue(0u);          // num_ref_idx_l0_default_active_minus1
        pps.write_ue(0u);          // num_ref_idx_l1_default_active_minus1
        pps.write_bit(0u);         // weighted_pred_flag
        pps.write_bits(0u, 2);     // weighted_bipred_idc
        pps.write_se(0);           // pic_init_qp_minus26
        pps.write_se(0);           // pic_init_qs_minus26
        pps.write_se(0);           // chroma_qp_index_offset
        pps.write_bit(1u);         // deblocking_filter_control_present_flag = 1
        pps.write_bit(0u);         // constrained_intra_pred_flag
        pps.write_bit(0u);         // redundant_pic_cnt_present_flag
        pps.write_rbsp_trailing_bits();
        (void)append_nal_ebsp(*out_annexb, 0x68u, pps.bytes());
    }

    return true;
}

bool H264IpcmEncoder::encode_idr_rgba(const uint8_t* rgba,
                                      uint32_t src_w,
                                      uint32_t src_h,
                                      uint32_t src_stride,
                                      uint32_t target_w,
                                      uint32_t target_h,
                                      uint32_t idr_pic_id,
                                      std::vector<uint8_t>* out_annexb,
                                      size_t prefix_bytes) {
    if (!rgba || !out_annexb || src_w == 0 || src_h == 0 || src_stride < src_w * 4u ||
        target_w < 16u || target_h < 16u || target_w > 4096u || target_h > 4096u) {
        return false;
    }

    const uint32_t even_w = target_w & ~1u;
    const uint32_t even_h = target_h & ~1u;
    const uint32_t mb_w = (even_w + 15u) / 16u;
    const uint32_t mb_h = (even_h + 15u) / 16u;
    const size_t total_mbs = static_cast<size_t>(mb_w) * mb_h;

    // Slice header + MB 0's mb_type=ue(25) + pcm_alignment_zero_bit.
    BitWriter hdr;
    hdr.write_ue(0u);                   // first_mb_in_slice
    hdr.write_ue(7u);                   // slice_type = I (all slices I)
    hdr.write_ue(0u);                   // pic_parameter_set_id
    hdr.write_bits(0u, 4);              // frame_num = 0 (IDR)
    hdr.write_ue(idr_pic_id & 0xFFFFu); // idr_pic_id
    hdr.write_bit(0u);                  // no_output_of_prior_pics_flag
    hdr.write_bit(0u);                  // long_term_reference_flag
    hdr.write_se(0);                    // slice_qp_delta
    hdr.write_ue(1u);                   // disable_deblocking_filter_idc = 1 (sharp UI)
    hdr.write_ue(25u);                  // MB 0 mb_type = I_PCM
    hdr.align_zero_bits();              // MB 0 pcm_alignment_zero_bit

    out_annexb->resize(prefix_bytes);
    out_annexb->reserve(prefix_bytes + 64u + total_mbs * 386u);
    const int trailing_zeros = append_nal_ebsp(*out_annexb, 0x65u, hdr.bytes());

    const uint32_t coded_w = mb_w * 16u;
    const uint32_t coded_h = mb_h * 16u;
    const bool same_size = (even_w == src_w && even_h == src_h);
    const bool all_mbs_full = same_size && (coded_w == src_w) && (coded_h == src_h);

    // Only build lookup tables if scaling or right/bottom macroblock edge clamping is needed.
    std::vector<uint32_t> x_map;
    std::vector<uint32_t> y_map;
    if (!all_mbs_full) {
        x_map.resize(coded_w);
        y_map.resize(coded_h);
        for (uint32_t x = 0; x < coded_w; ++x) {
            const uint32_t cx = std::min(x, even_w - 1u);
            x_map[x] = same_size
                           ? cx
                           : static_cast<uint32_t>((static_cast<uint64_t>(cx) * src_w) / even_w);
        }
        for (uint32_t y = 0; y < coded_h; ++y) {
            const uint32_t cy = std::min(y, even_h - 1u);
            y_map[y] = same_size
                           ? cy
                           : static_cast<uint32_t>((static_cast<uint64_t>(cy) * src_h) / even_h);
        }
    }

    // Reserve exact final capacity (+1 possible emulation byte on MB0 pixel 0 + 1 RBSP stop byte).
    const size_t base_off = out_annexb->size();
    out_annexb->resize(base_off + total_mbs * 386u + 4u);
    uint8_t* dst = out_annexb->data() + base_off;

    bool first_mb = true;
    for (uint32_t mby = 0; mby < mb_h; ++mby) {
        const uint32_t y0 = mby * 16u;
        const bool full_y = same_size && (y0 + 16u <= src_h);
        for (uint32_t mbx = 0; mbx < mb_w; ++mbx) {
            const uint32_t x0 = mbx * 16u;
            if (!first_mb) {
                // Byte-aligned mb_type = ue(25) (000011010) + 7 alignment zero bits -> 0x0D, 0x00.
                *dst++ = 0x0Du;
                *dst++ = 0x00u;
            }

            uint8_t* y_dst = dst;
            uint8_t* u_dst = dst + 256;
            uint8_t* v_dst = dst + 320;

            // Check rare emulation prevention case for MB 0 pixel 0 if header ended in 00 00.
            if (first_mb && trailing_zeros == 2) {
                const uint32_t sy0 = all_mbs_full ? y0 : y_map[y0];
                const uint32_t sx0 = all_mbs_full ? x0 : x_map[x0];
                const uint8_t* p0 = rgba + static_cast<size_t>(sy0) * src_stride +
                                    static_cast<size_t>(sx0) * 4u;
                const uint8_t first_y = rgb_to_y(p0[0], p0[1], p0[2]);
                if (first_y <= 0x03u) {
                    *dst++ = 0x03u;
                    y_dst = dst;
                    u_dst = dst + 256;
                    v_dst = dst + 320;
                }
            }
            first_mb = false;

            if (full_y && (x0 + 16u <= src_w)) {
                // Fast sequential path for 1:1 interior macroblocks (no indirect x_map/y_map gathers).
                const uint8_t* mb_base =
                    rgba + static_cast<size_t>(y0) * src_stride + static_cast<size_t>(x0) * 4u;
                for (uint32_t dy = 0; dy < 16u; dy += 2u) {
                    const uint8_t* p0 = mb_base + static_cast<size_t>(dy) * src_stride;
                    const uint8_t* p1 = p0 + src_stride;
                    uint8_t* y_out0 = y_dst + dy * 16u;
                    uint8_t* y_out1 = y_out0 + 16u;
                    for (uint32_t dx = 0; dx < 16u; dx += 2u) {
                        const int r00 = p0[0], g00 = p0[1], b00 = p0[2];
                        const int r01 = p0[4], g01 = p0[5], b01 = p0[6];
                        const int r10 = p1[0], g10 = p1[1], b10 = p1[2];
                        const int r11 = p1[4], g11 = p1[5], b11 = p1[6];
                        p0 += 8;
                        p1 += 8;

                        y_out0[dx] = rgb_to_y(r00, g00, b00);
                        y_out0[dx + 1u] = rgb_to_y(r01, g01, b01);
                        y_out1[dx] = rgb_to_y(r10, g10, b10);
                        y_out1[dx + 1u] = rgb_to_y(r11, g11, b11);

                        const int r_avg = (r00 + r01 + r10 + r11 + 2) >> 2;
                        const int g_avg = (g00 + g01 + g10 + g11 + 2) >> 2;
                        const int b_avg = (b00 + b01 + b10 + b11 + 2) >> 2;
                        *u_dst++ = rgb_to_u(r_avg, g_avg, b_avg);
                        *v_dst++ = rgb_to_v(r_avg, g_avg, b_avg);
                    }
                }
            } else {
                // General path (scaled output or clamped right/bottom edge macroblock).
                for (uint32_t dy = 0; dy < 16u; dy += 2u) {
                    const uint8_t* row0 = rgba + static_cast<size_t>(y_map[y0 + dy]) * src_stride;
                    const uint8_t* row1 =
                        rgba + static_cast<size_t>(y_map[y0 + dy + 1u]) * src_stride;
                    uint8_t* y_out0 = y_dst + dy * 16u;
                    uint8_t* y_out1 = y_out0 + 16u;
                    for (uint32_t dx = 0; dx < 16u; dx += 2u) {
                        const uint32_t sx0 = x_map[x0 + dx] * 4u;
                        const uint32_t sx1 = x_map[x0 + dx + 1u] * 4u;
                        const uint8_t* p00 = row0 + sx0;
                        const uint8_t* p01 = row0 + sx1;
                        const uint8_t* p10 = row1 + sx0;
                        const uint8_t* p11 = row1 + sx1;

                        y_out0[dx] = rgb_to_y(p00[0], p00[1], p00[2]);
                        y_out0[dx + 1u] = rgb_to_y(p01[0], p01[1], p01[2]);
                        y_out1[dx] = rgb_to_y(p10[0], p10[1], p10[2]);
                        y_out1[dx + 1u] = rgb_to_y(p11[0], p11[1], p11[2]);

                        const int r_avg =
                            (static_cast<int>(p00[0]) + p01[0] + p10[0] + p11[0] + 2) >> 2;
                        const int g_avg =
                            (static_cast<int>(p00[1]) + p01[1] + p10[1] + p11[1] + 2) >> 2;
                        const int b_avg =
                            (static_cast<int>(p00[2]) + p01[2] + p10[2] + p11[2] + 2) >> 2;
                        *u_dst++ = rgb_to_u(r_avg, g_avg, b_avg);
                        *v_dst++ = rgb_to_v(r_avg, g_avg, b_avg);
                    }
                }
            }
            dst += 384;
        }
    }

    // RBSP trailing stop bit (byte-aligned -> single 0x80 byte).
    *dst++ = 0x80u;
    out_annexb->resize(static_cast<size_t>(dst - out_annexb->data()));
    return true;
}

}  // namespace artlet::adb
