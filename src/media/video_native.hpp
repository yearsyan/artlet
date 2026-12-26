#pragma once

#include "media/video_codec.hpp"

namespace artlet::media {

using Bytes = std::span<const uint8_t>;
using Buffer = std::vector<uint8_t>;

struct NV12 {
    int width, height;
    const uint8_t *y, *uv;
    size_t y_stride, uv_stride;
    bool bt709 = false;
    bool full = false;
};

bool valid_size(int width, int height);
bool to_nv12(Bytes input, PixelFormat type, int width, int height, int stride,
             int out_width, int out_height, Buffer& result);
bool from_nv12(NV12 src, PixelFormat type, Buffer& result);

// CSD may be an ISO avcC/hvcC record or Android start-code-prefixed parameter sets.
// Normalized access units use four-byte Annex B start codes.
bool normalize_config(bool hevc, Bytes input, int& length_size, Buffer& annex);
bool normalize_packet(Bytes input, int length_size, Buffer& annex);
bool split_encoded(bool hevc, Bytes input, Packet& packet);
void add_nal(Buffer& dst, Bytes nal);
std::vector<Bytes> units(Bytes annex);
int nal_type(bool hevc, Bytes nal);
bool parameter(bool hevc, int type);
int reorder_depth(bool hevc, Bytes sps);

class NativeEncoder : public Encoder {
protected:
    Format fmt_;
    Buffer nv12_;
    int gop() const;
    virtual bool submit(int64_t pts, Packet& packet) = 0;
public:
    explicit NativeEncoder(Format fmt) : fmt_(fmt) {}
    bool encode(Bytes input, PixelFormat type, int width, int height,
                int stride, int64_t pts, Packet& packet) final;
};

class NativeDecoder : public Decoder {
    unsigned decoded_ = 0;
    int length_size_ = 0;
    Buffer config_, packet_;
    const char* name_;
protected:
    bool hevc_;
    virtual bool submit(Bytes annex, int64_t pts, PixelFormat output,
                        std::vector<Picture>& frames) = 0;
public:
    NativeDecoder(bool hevc, const char* name) : name_(name), hevc_(hevc) {}
    ~NativeDecoder() override;
    const char* name() const override { return name_; }
    bool configure(Bytes config);
    bool decode(Bytes data, int64_t pts, PixelFormat output, std::vector<Picture>& frames) final;
};

struct Backend {
    Hardware caps;
    std::unique_ptr<Encoder> (*encode)(Format);
    std::unique_ptr<NativeDecoder> (*decode)(bool);
};

Backend videotoolbox();
Backend nvidia();
Backend intel();

}  // namespace artlet::media
