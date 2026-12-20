#include "media/audio_source.hpp"

#include <nestegg/nestegg.h>
#include <opusfile.h>
#include <vorbis/vorbisfile.h>
#include <algorithm>
#include <cstdio>

namespace artlet::audio {
namespace {

int seek_file(void* opaque, int64_t offset, int whence) {
    return static_cast<Slice*>(opaque)->seek(offset, whence) ? 0 : -1;
}

class Vorbis final : public Source {
    OggVorbis_File stream_{};
    Slice file_;
    bool ready_ = false;
public:
    explicit Vorbis(Slice f) : file_(f) {}
    ~Vorbis() override { if (ready_) ov_clear(&stream_); }
    bool init() {
        ov_callbacks io{};
        io.read_func = [](void* dst, size_t size, size_t count, void* ctx) -> size_t {
            if (!size || count > SIZE_MAX / size) return 0;
            int64_t bytes = static_cast<Slice*>(ctx)->read(dst, count * size);
            return bytes > 0 ? size_t(bytes) / size : 0;
        };
        io.tell_func = [](void* ctx) -> long { return static_cast<Slice*>(ctx)->pos; };
        io.seek_func = [](void* ctx, ogg_int64_t n, int whence) { return seek_file(ctx, n, whence); };
        if (ov_open_callbacks(&file_, &stream_, nullptr, 0, io)) return false;
        ready_ = true;
        auto* info = ov_info(&stream_, 0);
        if (!info || info->channels < 1 || info->channels > 8 ||
            info->rate < 1000 || info->rate > 768000) return false;
        channels = info->channels;
        rate = int(info->rate);
        set_frames(ov_pcm_total(&stream_, -1));
        return true;
    }
    int pull(float* dst, int capacity) override {
        float** planes = nullptr;
        int section = 0;
        long n = ov_read_float(&stream_, &planes, capacity, &section);
        if (n <= 0) return n == 0 ? 0 : -1;
        auto* info = ov_info(&stream_, section);
        if (!info || info->channels != channels || info->rate != rate) return -1;
        for (int i = 0; i < n; ++i)
            for (int ch = 0; ch < channels; ++ch) *dst++ = planes[ch][i];
        return int(n);
    }
    bool seek(uint32_t ms) override {
        return ov_pcm_seek(&stream_, int64_t(ms) * rate / 1000) == 0;
    }
};

class OggOpus final : public Source {
    Slice file_;
    OggOpusFile* stream_ = nullptr;
public:
    explicit OggOpus(Slice f) : file_(f) {}
    ~OggOpus() override { if (stream_) op_free(stream_); }
    bool init() {
        OpusFileCallbacks io{};
        io.read = [](void* ctx, unsigned char* dst, int n) -> int {
            return n < 0 ? -1 : int(static_cast<Slice*>(ctx)->read(dst, n));
        };
        io.seek = [](void* ctx, opus_int64 n, int whence) { return seek_file(ctx, n, whence); };
        io.tell = [](void* ctx) -> opus_int64 { return static_cast<Slice*>(ctx)->pos; };
        stream_ = op_open_callbacks(&file_, &io, nullptr, 0, nullptr);
        if (!stream_) return false;
        rate = 48000;
        channels = 2;
        set_frames(op_pcm_total(stream_, -1));
        return true;
    }
    int pull(float* dst, int capacity) override {
        int n = op_read_float_stereo(stream_, dst, capacity * 2);
        return n < 0 ? -1 : n;
    }
    bool seek(uint32_t ms) override { return !op_pcm_seek(stream_, int64_t(ms) * 48); }
};

class WebmOpus final : public Source {
    Slice file_;
    nestegg* container_ = nullptr;
    OpusDecoder* decoder_ = nullptr;
    unsigned track_ = 0, index_ = 0, count_ = 0;
    nestegg_packet* packet_ = nullptr;
    uint64_t delay_ = 0, discard_ = 0, preroll_ = 0;
    bool seeking_ = false;

    void clear_packet() {
        if (packet_) nestegg_free_packet(packet_);
        packet_ = nullptr;
        count_ = index_ = 0;
    }

    int next_packet() {
        for (;;) {
            clear_packet();
            int rc = nestegg_read_packet(container_, &packet_);
            if (rc <= 0) return rc;
            unsigned track;
            if (nestegg_packet_track(packet_, &track)) return -1;
            if (track != track_) continue;
            if (nestegg_packet_count(packet_, &count_) || !count_) return -1;
            if (seeking_) {
                uint64_t ns;
                if (nestegg_packet_tstamp(packet_, &ns)) return -1;
                uint64_t frame = ns / 1000 * 48 / 1000;
                discard_ = discard_ > frame ? discard_ - frame : 0;
                seeking_ = false;
            }
            return 1;
        }
    }
public:
    explicit WebmOpus(Slice f) : file_(f) {}
    ~WebmOpus() override {
        clear_packet();
        if (decoder_) opus_decoder_destroy(decoder_);
        if (container_) nestegg_destroy(container_);
    }
    bool init() {
        nestegg_io io{};
        io.userdata = &file_;
        io.read = [](void* dst, size_t n, void* ctx) { return static_cast<Slice*>(ctx)->read(dst, n); };
        io.seek = [](int64_t n, int whence, void* ctx) { return seek_file(ctx, n, whence); };
        io.tell = [](void* ctx) { return static_cast<Slice*>(ctx)->pos; };
        if (nestegg_init(&container_, io, nullptr, file_.size)) return false;
        unsigned tracks;
        if (nestegg_track_count(container_, &tracks) || tracks > 64) return false;
        for (; track_ < tracks; ++track_)
            if (nestegg_track_codec_id(container_, track_) == NESTEGG_CODEC_OPUS) break;
        nestegg_audio_params params{};
        if (track_ == tracks || nestegg_track_audio_params(container_, track_, &params) ||
            !params.channels || params.channels > 2) return false;
        channels = int(params.channels);
        rate = 48000;
        decoder_ = opus_decoder_create(rate, channels, nullptr);
        if (!decoder_) return false;
        uint64_t ns;
        if (!nestegg_duration(container_, &ns) && ns / 1000000 < UINT32_MAX)
            duration = uint32_t(ns / 1000000);
        delay_ = discard_ = params.codec_delay / 1000 * 48 / 1000;
        preroll_ = std::max<uint64_t>(params.seek_preroll, 80000000);
        return true;
    }

    bool seek(uint32_t ms) override {
        clear_packet();
        uint64_t target = uint64_t(ms) * 1000000;
        if (nestegg_track_seek(container_, track_, target > preroll_ ? target - preroll_ : 0))
            return false;
        if (opus_decoder_ctl(decoder_, OPUS_RESET_STATE)) return false;
        discard_ = uint64_t(ms) * 48 + delay_;
        seeking_ = true;
        return true;
    }

    int pull(float* dst, int capacity) override {
        for (;;) {
            if (index_ == count_) {
                int rc = next_packet();
                if (rc <= 0) return rc;
            }
            unsigned char* data;
            size_t bytes;
            if (nestegg_packet_data(packet_, index_++, &data, &bytes) || !bytes || bytes > 65536)
                return -1;
            int n = opus_decode_float(decoder_, data, int(bytes), dst, capacity, 0);
            if (n < 0) return -1;
            int64_t pad = 0;
            if (index_ == count_ && !nestegg_packet_discard_padding(packet_, &pad) && pad > 0)
                n -= int(std::min<int64_t>(n, pad / 1000 * 48 / 1000));
            int skip = int(std::min<uint64_t>(discard_, n));
            discard_ -= skip;
            if (skip == n) continue;
            if (skip) memmove(dst, dst + skip * channels, (n - skip) * channels * sizeof(float));
            return n - skip;
        }
    }
};
} // namespace

std::unique_ptr<Source> open_ogg(Slice file) {
    auto opus = std::make_unique<OggOpus>(file);
    if (opus->init()) return opus;
    auto vorbis = std::make_unique<Vorbis>(file);
    if (!vorbis->init()) return {};
    return vorbis;
}

std::unique_ptr<Source> open_webm(Slice file) {
    auto stream = std::make_unique<WebmOpus>(file);
    if (!stream->init()) return {};
    return stream;
}
} // namespace artlet::audio
