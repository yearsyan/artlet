#include "media/audio_decoder.hpp"

#if ARTLET_AUDIO_DECODING
#include "media/audio_source.hpp"

#include <miniaudio.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <unistd.h>

namespace artlet::audio {

int64_t Slice::read_at(int64_t offset, void* dst, size_t bytes) const {
    if (offset < 0 || offset > size) return -1;
    bytes = std::min<uint64_t>(bytes, size - offset);
    size_t done = 0;
    while (done < bytes) {
        ssize_t n = pread(fd, static_cast<uint8_t*>(dst) + done, bytes - done, start + offset + done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        done += n;
    }
    return int64_t(done);
}

int64_t Slice::read(void* data, size_t bytes) {
    auto n = read_at(pos, data, bytes);
    if (n > 0) pos += n;
    return n;
}

bool Slice::seek(int64_t offset, int whence) {
    int64_t base;
    switch (whence) {
        case SEEK_SET: base = 0; break;
        case SEEK_CUR: base = pos; break;
        case SEEK_END: base = size; break;
        default: return false;
    }
    if (offset < -base || offset > size - base) return false;
    pos = base + offset;
    return true;
}

bool BufferedSlice::copy(int64_t offset, void* dst, size_t bytes) {
    if (offset < 0 || offset > size || bytes > uint64_t(size - offset)) return false;
    if (bytes > window_.size()) return read_at(offset, dst, bytes) == int64_t(bytes);
    if (offset < begin_ || offset + int64_t(bytes) > end_) {
        begin_ = end_ = offset;
        auto n = read_at(offset, window_.data(), window_.size());
        if (n < int64_t(bytes)) return false;
        end_ += n;
    }
    if (bytes) std::memcpy(dst, window_.data() + (offset - begin_), bytes);
    return true;
}

void Source::set_frames(int64_t frames) {
    if (rate > 0 && frames > 0 && frames < int64_t(UINT32_MAX) * rate / 1000)
        duration = uint32_t(frames * 1000 / rate);
}

namespace {
class PcmDecoder final : public Decoder {
    std::unique_ptr<Source> source_;
    ma_data_converter converter_{};
    std::vector<float> pcm_;
    const int rate_, channels_;
    const ma_format format_;
    static constexpr int block_frames = 8192;
    int queued_ = 0, offset_ = 0;
    // Keep fractional frames across packet boundaries. Each input frame adds
    // rate_ units and each delivered frame consumes source_->rate units.
    int64_t balance_ = 0;
    ma_uint64 priming_ = 0;
    bool initialized_ = false;
    bool eof_ = false;

    void reset() {
        if (initialized_) ma_data_converter_uninit(&converter_, nullptr);
        initialized_ = eof_ = false;
        queued_ = offset_ = 0;
        balance_ = 0;
    }

    bool init() {
        if (source_->rate < 1000 || source_->rate > 768000 ||
            source_->channels < 1 || source_->channels > 8) return false;
        auto cfg = ma_data_converter_config_init(ma_format_f32, format_, source_->channels,
                                                  channels_, source_->rate, rate_);
        if (ma_data_converter_init(&cfg, nullptr, &converter_) != MA_SUCCESS) return false;
        priming_ = ma_data_converter_get_output_latency(&converter_);
        initialized_ = true;
        return true;
    }

public:
    PcmDecoder(std::unique_ptr<Source> source, int rate, int channels, ma_format format)
        : source_(std::move(source)), pcm_(block_frames * 8), rate_(rate), channels_(channels), format_(format) {}
    ~PcmDecoder() override { reset(); }

    bool push(const uint8_t* data, int size) override {
        if (size < 0 || size > 8191 || (size && !data) || queued_ || eof_) return false;
        return source_->push({data, size_t(size)}, size == 0);
    }
    uint32_t duration_ms() const override { return source_->duration; }
    bool seek(uint32_t ms) override {
        if (!source_->seek(ms)) return false;
        reset();
        return true;
    }

    int read(uint8_t* dst, int frames) override {
        if (!dst || frames <= 0) return -1;
        for (;;) {
            if (!queued_) {
                if (eof_) return 0;
                int n = source_->pull(pcm_.data(), block_frames);
                if (n < 0) return n;
                if (!n) {
                    eof_ = true;
                    if (!initialized_ || balance_ <= 0) return 0;
                    // Feed silence only until the last real sample emerges.
                    n = int(ma_data_converter_get_input_latency(&converter_)) + 1;
                    if (n > block_frames) return -1;
                    std::fill_n(pcm_.data(), n * source_->channels, 0.0f);
                } else {
                    balance_ += int64_t(n) * rate_;
                }
                if (!initialized_ && !init()) return -1;
                queued_ = n;
                offset_ = 0;
            }
            ma_uint64 consumed = queued_, produced = frames;
            if (eof_) {
                int64_t left = (balance_ + source_->rate / 2) / source_->rate;
                if (left <= 0) return 0;
                produced = std::min<ma_uint64>(produced, priming_ + left);
            }
            if (ma_data_converter_process_pcm_frames(&converter_, pcm_.data() + offset_ * source_->channels,
                    &consumed, dst, &produced) != MA_SUCCESS || (!consumed && !produced)) return -1;
            offset_ += int(consumed);
            queued_ -= int(consumed);
            if (priming_) {
                auto skip = std::min(priming_, produced);
                priming_ -= skip;
                produced -= skip;
                size_t stride = channels_ * ma_get_bytes_per_sample(format_);
                if (produced) std::memmove(dst, dst + skip * stride, produced * stride);
            }
            balance_ -= int64_t(produced) * source_->rate;
            if (produced) return int(produced);
        }
    }
};

std::unique_ptr<Decoder> convert(std::unique_ptr<Source> src, int rate, int channels, Format fmt) {
    if (!src || rate < 1000 || rate > 768000 || channels < 1 || channels > 8) return {};
    ma_format type;
    switch (fmt) {
        case Format::U8: type = ma_format_u8; break;
        case Format::S16: type = ma_format_s16; break;
        case Format::S32: type = ma_format_s32; break;
        case Format::Float: type = ma_format_f32; break;
        default: return {};
    }
    return std::make_unique<PcmDecoder>(std::move(src), rate, channels, type);
}
} // namespace

std::unique_ptr<Decoder> Decoder::open(int fd, int64_t start, int64_t length, int rate,
                                       int channels, Format fmt) {
    if (fd < 0 || start < 0 || length < 4 || start > INT64_MAX - length) return {};
    Slice file{fd, start, length};
    std::array<uint8_t, 16> prefix{};
    auto n = file.read_at(0, prefix.data(), prefix.size());
    if (n < 4) return {};
    std::unique_ptr<Source> src;
    if (!memcmp(prefix.data(), "OggS", 4)) src = open_ogg(file);
    else if (!memcmp(prefix.data(), "\x1a\x45\xdf\xa3", 4)) src = open_webm(file);
    else if (prefix[0] == 0xff && (prefix[1] & 0xf6) == 0xf0) src = open_adts(file);
    else src = open_platform(file, Bytes(prefix).first(size_t(n)));
    return convert(std::move(src), rate, channels, fmt);
}

std::unique_ptr<Decoder> Decoder::adts(int rate, int channels, Format fmt) {
    return convert(open_adts({-1, 0, 0}), rate, channels, fmt);
}
} // namespace artlet::audio
#else
namespace artlet::audio {
std::unique_ptr<Decoder> Decoder::open(int, int64_t, int64_t, int, int, Format) { return {}; }
std::unique_ptr<Decoder> Decoder::adts(int, int, Format) { return {}; }
} // namespace artlet::audio
#endif
