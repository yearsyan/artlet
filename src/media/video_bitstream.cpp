#include "media/video_native.hpp"

#include <algorithm>

namespace artlet::media {

int nal_type(bool hevc, Bytes nal) {
    if (nal.size() < (hevc ? 2u : 1u)) return -1;
    return hevc ? (nal.front() >> 1) & 63 : nal.front() & 31;
}

bool parameter(bool hevc, int type) {
    return hevc ? type >= 32 && type <= 34 : type == 7 || type == 8;
}

void add_nal(Buffer& dst, Bytes nal) {
    dst.insert(dst.end(), {0, 0, 0, 1});
    dst.insert(dst.end(), nal.begin(), nal.end());
}

std::vector<Bytes> units(Bytes input) {
    std::vector<Bytes> result;
    size_t start = 0, zeros = 0;
    for (size_t i = 0; i < input.size(); ++i) {
        if (!input[i]) {
            ++zeros;
            continue;
        }
        if (input[i] == 1 && zeros >= 2) {
            if (start) {
                if (i - zeros <= start || result.size() >= 4096) return {};
                result.push_back(input.subspan(start, i - zeros - start));
            } else if (zeros != i) return {};
            start = i + 1;
        }
        zeros = 0;
    }
    if (!start || start >= input.size() - zeros) return {};
    result.push_back(input.subspan(start, input.size() - zeros - start));
    return result;
}

namespace {
bool take(Bytes& bytes, int length, Buffer& out) {
    if (bytes.size() < size_t(length)) return false;
    size_t n = 0;
    for (int j = 0; j < length; ++j) n = (n << 8) | bytes[j];
    bytes = bytes.subspan(length);
    if (!n || n > bytes.size()) return false;
    add_nal(out, bytes.first(n));
    bytes = bytes.subspan(n);
    return true;
}
}  // namespace

bool normalize_packet(Bytes bytes, int length, Buffer& out) {
    if (bytes.empty() || length < 0 || length > 4) return false;
    // An explicit length from avcC/hvcC takes precedence over an ambiguous
    // 00 00 01 xx at the beginning of a 256..511-byte length-prefixed NAL.
    const size_t initial = out.size();
    if (length) {
        Bytes rest = bytes;
        for (int i = 0; i < 4096 && take(rest, length, out); ++i)
            if (rest.empty()) return true;
        out.resize(initial);
    }
    auto nals = units(bytes);
    if (!nals.empty()) {
        for (auto nal : nals) add_nal(out, nal);
        return true;
    }
    if (!length) {
        for (int i = 0; i < 4096 && take(bytes, 4, out); ++i)
            if (bytes.empty()) return true;
    }
    out.resize(initial);
    return false;
}

bool normalize_config(bool hevc, Bytes bytes, int& length, Buffer& out) {
    length = 0;
    out.clear();
    if (bytes.empty()) return true;
    if (bytes[0] != 1) return normalize_packet(bytes, 0, out);
    if (hevc) {
        if (bytes.size() < 23) return false;
        length = (bytes[21] & 3) + 1;
        int arrays = bytes[22];
        bytes = bytes.subspan(23);
        for (int i = 0; i < arrays; ++i) {
            if (bytes.size() < 3) return false;
            int count = bytes[1] * 256 + bytes[2];
            bytes = bytes.subspan(3);
            while (count--) if (!take(bytes, 2, out)) return false;
        }
    } else {
        if (bytes.size() < 7) return false;
        length = (bytes[4] & 3) + 1;
        int count = bytes[5] & 31;
        bytes = bytes.subspan(6);
        while (count--) if (!take(bytes, 2, out)) return false;
        if (bytes.empty()) return false;
        count = bytes.front();
        bytes = bytes.subspan(1);
        while (count--) if (!take(bytes, 2, out)) return false;
    }
    return true;
}

bool split_encoded(bool hevc, Bytes bytes, Packet& packet) {
    for (auto nal : units(bytes)) {
        int type = nal_type(hevc, nal);
        if (type < 0) return false;
        if (hevc ? type >= 16 && type <= 21 : type == 5) packet.key = true;
        add_nal(parameter(hevc, type) ? packet.config : packet.data, nal);
    }
    return !packet.data.empty();
}

namespace {
// Extract just the presentation-order bound from an SPS. A synchronous
// VideoToolbox callback gives decode order. NVDEC and oneVPL reorder internally.
class SpsBits {
    Buffer rbsp_;
    size_t bit_ = 0;
    bool valid_ = true;
public:
    explicit SpsBits(Bytes payload) {
        unsigned zeros = 0;
        for (auto byte : payload.first(std::min<size_t>(payload.size(), 4096))) {
            if (zeros == 2 && byte == 3) {
                zeros = 0;
                continue;
            }
            zeros = byte ? 0 : zeros + 1;
            rbsp_.push_back(byte);
        }
    }
    unsigned read(unsigned n = 1) {
        if (!valid_ || bit_ + n > rbsp_.size() * 8) {
            valid_ = false;
            return 0;
        }
        unsigned v = 0;
        while (n--) {
            v = (v << 1) | ((rbsp_[bit_ / 8] >> (7 - bit_ % 8)) & 1);
            ++bit_;
        }
        return v;
    }
    unsigned ue() {
        unsigned zeros = 0;
        while (!read()) {
            if (!valid_ || ++zeros > 30) {
                valid_ = false;
                return 0;
            }
        }
        return (1u << zeros) - 1 + read(zeros);
    }
    int depth(unsigned n) const { return valid_ && n <= 16 ? int(n) : 4; }
};

int hevc_depth(SpsBits& s) {
    s.read(4);
    unsigned layers = s.read(3);
    if (layers > 6) return 4;
    s.read(1 + 96); // temporal nesting, general profile and level
    auto flags = layers ? s.read(16) : 0;
    for (unsigned i = 0; i < layers; ++i) {
        if (flags & (0x8000 >> (2 * i))) s.read(88);
        if (flags & (0x4000 >> (2 * i))) s.read(8);
    }
    s.ue();
    if (s.ue() == 3) s.read();
    s.ue(); s.ue(); // coded size
    if (s.read()) for (int i = 0; i < 4; ++i) s.ue();
    s.ue(); s.ue(); s.ue(); // bit depths, log2_max_pic_order_cnt_lsb_minus4
    unsigned first = s.read() ? 0 : layers, bound = 0;
    for (unsigned i = first; i <= layers; ++i) {
        s.ue();
        bound = s.ue();
        s.ue();
    }
    return s.depth(bound);
}

bool skip_hrd(SpsBits& s) {
    unsigned count = s.ue();
    if (count > 31) return false;
    s.read(8);
    for (unsigned i = 0; i <= count; ++i) {
        s.ue(); s.ue(); s.read();
    }
    s.read(20);
    return true;
}

int avc_depth(SpsBits& s) {
    auto profile = s.read(8);
    s.read(16);
    s.ue();
    if (profile == 66) return s.depth(0); // Baseline has no B slices
    if (profile == 100 || profile == 110 || profile == 122 || profile == 244) {
        if (s.ue() == 3) s.read();
        s.ue(); s.ue(); s.read();
        if (s.read()) return 4; // custom scaling lists
    } else if (profile != 77 && profile != 88) return 4;
    s.ue();
    auto poc = s.ue();
    if (!poc) s.ue();
    if (poc == 1) {
        s.read(); s.ue(); s.ue();
        auto cycle = s.ue();
        if (cycle > 255) return 4;
        while (cycle--) s.ue();
    }
    s.ue(); s.read(); s.ue(); s.ue();
    if (!s.read()) s.read();
    s.read();
    if (s.read()) for (int i = 0; i < 4; ++i) s.ue();
    if (!s.read()) return 4; // vui_parameters_present_flag
    if (s.read() && s.read(8) == 255) s.read(32);
    if (s.read()) s.read();
    if (s.read()) {
        s.read(4);
        if (s.read()) s.read(24);
    }
    if (s.read()) { s.ue(); s.ue(); }
    if (s.read()) s.read(65);
    bool nal = s.read();
    if (nal && !skip_hrd(s)) return 4;
    bool vcl = s.read();
    if (vcl && !skip_hrd(s)) return 4;
    if (nal || vcl) s.read();
    s.read();
    if (!s.read()) return 4; // bitstream_restriction_flag
    s.read();
    for (int i = 0; i < 4; ++i) s.ue();
    return s.depth(s.ue());
}
}  // namespace

int reorder_depth(bool hevc, Bytes sps) {
    if (nal_type(hevc, sps) != (hevc ? 33 : 7)) return 4;
    SpsBits s(sps.subspan(hevc ? 2 : 1));
    return hevc ? hevc_depth(s) : avc_depth(s);
}

}  // namespace artlet::media
