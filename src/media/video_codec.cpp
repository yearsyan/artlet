#include "media/video_native.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace artlet::media {

bool trace_enabled() {
    static const bool enabled = [] {
        const auto* v = std::getenv("ARTLET_TRACE_MEDIA");
        return v && *v && std::strcmp(v, "0");
    }();
    return enabled;
}

namespace {
const std::vector<Backend>& backends() {
    static const auto list = [] {
        std::vector<Backend> result;
#if ARTLET_HW_VIDEO
        const char* mode = std::getenv("ARTLET_HW_VIDEO");
        if (mode && !std::strcmp(mode, "0")) return result;
#ifdef __APPLE__
        result.push_back(videotoolbox());
#else
        result.push_back(nvidia());
        result.push_back(intel());
#endif
#endif
        return result;
    }();
    return list;
}
}  // namespace

const Hardware& hardware() {
    static const Hardware caps = [] {
        Hardware h;
        for (auto& b : backends()) {
            h.avc_decode |= b.caps.avc_decode;
            h.avc_encode |= b.caps.avc_encode;
            h.hevc_decode |= b.caps.hevc_decode;
            h.hevc_encode |= b.caps.hevc_encode;
        }
        if (trace_enabled())
            std::fprintf(stderr, "[media] hardware avc_dec=%d avc_enc=%d hevc_dec=%d hevc_enc=%d\n",
                         h.avc_decode, h.avc_encode, h.hevc_decode, h.hevc_encode);
        return h;
    }();
    return caps;
}

bool valid_size(int w, int h) {
    return w > 0 && h > 0 && w <= 4096 && h <= 4096 &&
           !((w | h) & 1) && w * h <= 4096 * 2304;
}

std::unique_ptr<Encoder> Encoder::open(Format f) {
    if (!valid_size(f.width, f.height) || f.width < 16 || f.height < 16 || f.bitrate <= 0 ||
        f.fps <= 0 || f.fps > 360 || f.key_interval < 0 || f.key_interval > 3600) return {};
    for (auto& b : backends()) {
        if (f.hevc ? b.caps.hevc_encode : b.caps.avc_encode)
            if (auto encoder = b.encode(f)) return encoder;
    }
    return {};
}

int NativeEncoder::gop() const { return std::max(1, fmt_.fps * fmt_.key_interval); }

bool NativeEncoder::encode(Bytes input, PixelFormat type, int width, int height, int stride,
                           int64_t pts, Packet& packet) {
    packet = {};
    return to_nv12(input, type, width, height, stride, fmt_.width, fmt_.height, nv12_) &&
           submit(pts, packet);
}

std::unique_ptr<Decoder> Decoder::open(bool hevc, Bytes config) {
    if (config.size() > (1u << 20)) return {};
    for (auto& b : backends()) {
        if (hevc ? b.caps.hevc_decode : b.caps.avc_decode) {
            auto decoder = b.decode(hevc);
            if (decoder && decoder->configure(config)) return decoder;
        }
    }
    return {};
}

NativeDecoder::~NativeDecoder() {
    if (decoded_ && trace_enabled())
        std::fprintf(stderr, "[media] decoder closed backend=%s frames=%u\n", name_, decoded_);
}

bool NativeDecoder::configure(Bytes config) {
    return normalize_config(hevc_, config, length_size_, config_);
}

bool NativeDecoder::decode(Bytes data, int64_t pts, PixelFormat output, std::vector<Picture>& frames) {
    packet_.clear();
    if (!data.empty()) {
        if (data.size() > (16u << 20)) return false;
        if (!config_.empty()) packet_.swap(config_);
        if (!normalize_packet(data, length_size_, packet_)) return false;
    }
    auto first = frames.size();
    if (!submit(packet_, pts, output, frames)) {
        if (trace_enabled()) std::fprintf(stderr, "[media] %s rejected packet size=%zu\n", name_, data.size());
        return false;
    }
    for (; first < frames.size(); ++first) {
        ++decoded_;
        const auto& p = frames[first];
        if (trace_enabled() && (decoded_ == 1 || decoded_ % 60 == 0))
            std::fprintf(stderr, "[media] decoded backend=%s codec=%s frame=%u size=%dx%d pts=%lld\n",
                         name_, hevc_ ? "hevc" : "h264", decoded_, p.width, p.height,
                         static_cast<long long>(p.pts_us));
    }
    return true;
}

}  // namespace artlet::media
