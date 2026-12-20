#include "media/video_native.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {
using namespace artlet::media;

#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "line %d: %s\n", __LINE__, #expr); std::abort(); \
} } while (0)

void bitstream() {
    const Buffer avcc{1, 100, 0, 31, 0xfd, 0xe1, 0, 2, 0x67, 42, 1, 0, 2, 0x68, 21};
    Buffer buf;
    int length = -1;
    CHECK(normalize_config(false, avcc, length, buf));
    CHECK(length == 2);
    CHECK(normalize_packet(Buffer{0, 2, 0x65, 13}, length, buf));
    Packet avc;
    CHECK(split_encoded(false, buf, avc));
    CHECK(avc.key && units(avc.config).size() == 2);
    CHECK(avc.data == Buffer({0, 0, 0, 1, 0x65, 13}));
    CHECK(!normalize_config(false, Bytes(avcc).first(14), length, buf));

    Buffer hvcc(23);
    hvcc[0] = 1;
    hvcc[21] = 3;
    hvcc[22] = 3;
    for (uint8_t type : {32, 33, 34})
        hvcc.insert(hvcc.end(), {type, 0, 1, 0, 2, uint8_t(type << 1), 1});
    CHECK(normalize_config(true, hvcc, length, buf));
    CHECK(length == 4);
    CHECK(normalize_packet(Buffer{0, 0, 1, 38, 1, 5}, length, buf));
    Packet hevc;
    CHECK(split_encoded(true, buf, hevc));
    CHECK(hevc.key && units(hevc.config).size() == 3 && units(hevc.data).size() == 1);
    CHECK(!normalize_config(true, Bytes(hvcc).first(22), length, buf));
    CHECK(!normalize_packet(Buffer{0, 0, 0, 10, 42}, 4, buf));
    CHECK(!normalize_packet(Buffer{0, 0, 1}, 0, buf));
    CHECK(reorder_depth(false, Buffer{0x67, 66, 0, 31, 0x80}) == 0);
    CHECK(reorder_depth(true, Buffer{0x42, 1}) == 4);
    Buffer sps{0x42, 1, 1};
    sps.insert(sps.end(), 12, 0xaa);
    sps.insert(sps.end(), {0xad, 0xd7});
    CHECK(reorder_depth(true, sps) == 2);

    Buffer ambiguous(4 + 257, 0x55);
    ambiguous[0] = ambiguous[1] = 0;
    ambiguous[2] = ambiguous[3] = 1;
    buf.clear();
    CHECK(normalize_packet(ambiguous, 4, buf));
    CHECK(buf.size() == ambiguous.size() && buf[4] == 0x55);
}

void pixels() {
    Buffer out;
    const Buffer padded{16, 235, 0, 0, 81, 81, 0, 0, 128, 128, 0, 0};
    NV12 s{2, 2, padded.data(), padded.data() + 8, 4, 4};
    CHECK(from_nv12(s, PixelFormat::Rgba, out));
    CHECK(out.size() == 16 && !out[0] && out[3] == 255 && out[4] == 255);
    s.full = true;
    CHECK(from_nv12(s, PixelFormat::Rgba, out) && out[0] == 16 && out[4] == 235);
    const Buffer red{255, 0, 0, 255, 0, 0, 0, 0};
    CHECK(to_nv12(red, PixelFormat::Rgba, 1, 1, 8, 2, 2, out));
    CHECK(out[0] == 82 && out[4] == 90 && out[5] == 240);
    Buffer rgb;
    s = {2, 2, out.data(), out.data() + 4, 2, 2};
    CHECK(from_nv12(s, PixelFormat::Rgba, rgb));
    CHECK(rgb[0] >= 253 && rgb[1] <= 2 && rgb[2] <= 2);
    s.bt709 = true;
    CHECK(from_nv12(s, PixelFormat::Rgba, rgb) && rgb[1] > 18);
    const Buffer planar{16, 17, 18, 19, 20, 21, 22, 23, 90, 92, 122, 124};
    CHECK(to_nv12(planar, PixelFormat::I420, 4, 2, 4, 4, 2, out));
    CHECK(out[9] == 122 && out[10] == 92);
    CHECK(from_nv12({4, 2, out.data(), out.data() + 8, 4, 4}, PixelFormat::I420, rgb));
    CHECK(rgb == planar);
    CHECK(!to_nv12(red, PixelFormat::Rgba, 3, 1, 8, 2, 2, out));
    CHECK(!to_nv12(red, PixelFormat::Nv12, 3, 1, 3, 2, 2, out));
    CHECK(!valid_size(4096, 4096));
}

void roundtrip(bool hevc, int w, int h, int count) {
    Format f{w, h, 30, 900000, 1, hevc};
    auto enc = Encoder::open(f);
    CHECK(enc);
    std::unique_ptr<Decoder> dec;
    std::vector<Picture> frames;
    Buffer input(w * h * 3 / 2, 128);
    for (int i = 0; i < count; ++i) {
        Packet p;
        std::fill_n(input.begin(), w * h, 32 + i * 12);
        for (int k = w * h; k < int(input.size()); k += 2) {
            input[k] = 96;
            input[k + 1] = 160;
        }
        auto pts = 15000LL + i * 33333;
        CHECK(enc->encode(input, PixelFormat::Nv12, w, h, w, pts, p));
        if (!i) {
            CHECK(p.key && !p.config.empty());
            dec = Decoder::open(hevc, p.config);
            CHECK(dec);
        }
        CHECK(dec->decode(p.data, pts, PixelFormat::I420, frames));
    }
    CHECK(dec->decode({}, 0, PixelFormat::I420, frames));
    CHECK(frames.size() == count);
    for (int i = 0; i < count; ++i) {
        auto& pic = frames[i];
        CHECK(pic.width == w && pic.height == h && pic.pixels.size() == input.size());
        CHECK(pic.pts_us == 15000LL + i * 33333);
        CHECK(std::abs(int(pic.pixels[w * h / 2 + w / 2]) - (32 + i * 12)) < 8);
        CHECK(std::abs(int(pic.pixels[w * h]) - 96) < 8);
        CHECK(std::abs(int(pic.pixels[w * h * 5 / 4]) - 160) < 8);
    }
    std::printf("PASS %s %s %dx%d roundtrip, %d frames\n", enc->name(), hevc ? "HEVC" : "AVC", w, h, count);
}
}  // namespace

int main(int argc, char** argv) {
    bitstream();
    pixels();
    const auto& h = hardware();
    if (argc == 2 && !std::strcmp(argv[1], "--disabled")) {
        CHECK(!h.avc_decode && !h.hevc_decode && !h.avc_encode && !h.hevc_encode);
        CHECK(!Encoder::open({320, 240}) && !Decoder::open(false, {}));
    }
    for (bool hevc : {false, true}) {
        if (hevc ? !(h.hevc_decode && h.hevc_encode) : !(h.avc_decode && h.avc_encode)) continue;
        roundtrip(hevc, 320, 240, 12);
        // Check crop and pitched chroma when the coded height is padded to 1088.
        roundtrip(hevc, 1920, 1080, 2);
    }
    return 0;
}
