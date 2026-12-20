#include "media/audio_source.hpp"

#include <algorithm>
#include <cstdio>

namespace artlet::audio {
namespace {
struct Header {
    uint8_t config[2];
    int rate, channels, length, prefix;

    bool parse(Bytes b) {
        if (b.size() < 7 || b[0] != 0xff || (b[1] & 0xf6) != 0xf0 || (b[6] & 3)) return false;
        static constexpr int rates[] = {96000, 88200, 64000, 48000, 44100, 32000, 24000,
                                        22050, 16000, 12000, 11025, 8000, 7350};
        unsigned index = (b[2] >> 2) & 15;
        if (index >= std::size(rates)) return false;
        rate = rates[index];
        unsigned layout = ((b[2] & 1) << 2) | (b[3] >> 6);
        channels = layout == 7 ? 8 : int(layout);
        prefix = (b[1] & 1) ? 7 : 9;
        length = ((b[3] & 3) << 11) | (b[4] << 3) | (b[5] >> 5);
        // Convert the ADTS header to an MPEG-4 AudioSpecificConfig. Both file
        // and queue decoders consume exactly one raw AAC access unit.
        config[0] = (((b[2] >> 6) + 1) << 3) | (index >> 1);
        config[1] = ((index & 1) << 7) | (layout << 3);
        return channels && length > prefix;
    }
};

class Adts final : public Source {
    BufferedSlice file_;
    std::unique_ptr<Aac> decoder_;
    Header format_{};
    std::vector<float> pending_;
    std::vector<uint8_t> packet_;
    std::vector<int64_t> checkpoints_;
    int64_t discard_ = 0;
    bool ended_ = false;

    bool header(int64_t pos, Header& h) {
        uint8_t b[7];
        return file_.copy(pos, b, sizeof(b)) && h.parse(b) && h.length <= file_.size - pos;
    }
    bool same(const Header& h) const {
        return !memcmp(h.config, format_.config, 2);
    }
    bool decode(const Header& h, Bytes packet) {
        if (!decoder_) {
            format_ = h;
            decoder_ = make_aac(h.config, h.rate, h.channels);
        }
        if (!decoder_ || !same(h) || !decoder_->decode(packet, pending_)) return false;
        if (rate && (rate != decoder_->rate || channels != decoder_->channels)) return false;
        rate = decoder_->rate;
        channels = decoder_->channels;
        return true;
    }

public:
    explicit Adts(Slice f) : file_(f) {}
    bool init() {
        if (file_.fd < 0) return true;
        if (!header(0, format_)) return false;
        // Keep a sparse index, never a decoded copy of the recording.
        int64_t units = 0;
        for (int64_t pos = 0; pos < file_.size;) {
            Header h;
            if (!header(pos, h) || !same(h)) return false;
            if (units % 64 == 0) checkpoints_.push_back(pos);
            if (units >= int64_t(UINT32_MAX) * format_.rate / 1024000) return false;
            ++units;
            pos += h.length;
        }
        int64_t ms = units * 1024000 / format_.rate;
        if (ms < UINT32_MAX) duration = uint32_t(ms);
        return true;
    }

    bool push(Bytes b, bool eos) override {
        if (file_.fd >= 0 || ended_ || !pending_.empty()) return false;
        if (eos) {
            ended_ = true;
            return true;
        }
        Header h;
        return h.parse(b) && b.size() == size_t(h.length) && decode(h, b.subspan(h.prefix));
    }

    bool seek(uint32_t ms) override {
        if (file_.fd < 0) return false;
        auto sample = int64_t(ms) * format_.rate / 1000;
        // Preroll one frame for AAC overlap at checkpoint boundaries.
        size_t point = size_t(std::max<int64_t>(0, sample - 1024) / (64 * 1024));
        if (point >= checkpoints_.size() || !file_.seek(checkpoints_[point], SEEK_SET)) return false;
        decoder_.reset();
        pending_.clear();
        discard_ = sample - int64_t(point) * 64 * 1024;
        return true;
    }

    int pull(float* dst, int capacity) override {
        for (;;) {
            if (pending_.empty()) {
                if (ended_) return 0;
                if (file_.fd < 0) return Decoder::NeedInput;
                if (file_.pos == file_.size) return 0;
                Header h;
                if (!header(file_.pos, h)) return -1;
                packet_.resize(h.length - h.prefix);
                if (!file_.copy(file_.pos + h.prefix, packet_.data(), packet_.size()) ||
                    !decode(h, packet_)) return -1;
                file_.pos += h.length;
                if (pending_.empty()) continue;
            }
            int frames = int(pending_.size()) / channels;
            int skip = int(std::min<int64_t>(discard_, frames));
            discard_ -= skip;
            if (frames - skip > capacity) return -1;
            std::copy(pending_.begin() + skip * channels, pending_.end(), dst);
            pending_.clear();
            if (frames > skip) return frames - skip;
        }
    }
};
} // namespace

std::unique_ptr<Source> open_adts(Slice file) {
    auto d = std::make_unique<Adts>(file);
    if (!d->init()) return {};
    return d;
}
} // namespace artlet::audio
