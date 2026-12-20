#include "media/audio_source.hpp"

#include <miniaudio.h>
#include <minimp4.h>
#include <ixheaac_type_def.h>
#include <ixheaacd_aac_config.h>
#include <ixheaacd_apicmd_standards.h>
#include <ixheaacd_memory_standards.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <vector>

extern "C" int32_t ixheaacd_dec_api(void*, int32_t, int32_t, void*);

namespace artlet::audio {
namespace {

// libxaac's caller-owned persistent, scratch and I/O areas must survive until
// the final access unit. Never give the decoder a pointer into guest memory.
class Xaac final : public Aac {
    using Area = std::unique_ptr<void, decltype(&free)>;
    std::vector<Area> areas_;
    uint32_t ready_ = 0;
    void* handle_ = nullptr;
    void* input_ = nullptr;
    void* output_ = nullptr;
    uint32_t capacity_ = 0, output_size_ = 0;
    void* allocate(uint32_t size, uint32_t alignment = 16) {
        if (!size || size > 64u << 20) return nullptr;
        void* p = nullptr;
        if (posix_memalign(&p, std::max<size_t>(alignment, sizeof(void*)), size)) return nullptr;
        areas_.push_back(Area(p, free));
        memset(p, 0, size);
        return p;
    }
    bool call(int cmd, int index, void* data) {
        return ixheaacd_dec_api(handle_, cmd, index, data) == 0;
    }
    bool supply(Bytes bytes) {
        if (bytes.empty() || bytes.size() > capacity_) return false;
        memcpy(input_, bytes.data(), bytes.size());
        uint32_t size = bytes.size();
        return call(IA_API_CMD_SET_INPUT_BYTES, 0, &size);
    }
    bool configure(Bytes bytes) {
        return supply(bytes) && call(IA_API_CMD_INIT, IA_CMD_TYPE_INIT_PROCESS, nullptr) &&
               call(IA_API_CMD_INIT, IA_CMD_TYPE_INIT_DONE_QUERY, &ready_);
    }
    bool info() {
        int bits = 0;
        return call(IA_API_CMD_GET_CONFIG_PARAM, IA_XHEAAC_DEC_CONFIG_PARAM_SAMP_FREQ, &rate) &&
               call(IA_API_CMD_GET_CONFIG_PARAM, IA_XHEAAC_DEC_CONFIG_PARAM_NUM_CHANNELS, &channels) &&
               call(IA_API_CMD_GET_CONFIG_PARAM, IA_XHEAAC_DEC_CONFIG_PARAM_PCM_WDSZ, &bits) &&
               rate >= 1000 && rate <= 768000 && channels >= 1 && channels <= 8 && bits == 16;
    }
public:
    bool init(Bytes config) {
        uint32_t size = 0, raw = 1, count = 0;
        // Most streams are mono or stereo. Limit decoder workspace for
        // those, but allow a program config element or an extended layout.
        uint32_t layout = config.size() >= 2 && (config[0] & 7) != 7
                              ? (config[1] >> 3) & 15 : 0;
        uint32_t max_channels = layout == 1 || layout == 2 ? 2 : 8;
        if (!call(IA_API_CMD_GET_API_SIZE, 0, &size)) return false;
        handle_ = allocate(size);
        if (!handle_ ||
            !call(IA_API_CMD_INIT, IA_CMD_TYPE_INIT_API_PRE_CONFIG_PARAMS, nullptr) ||
            !call(IA_API_CMD_SET_CONFIG_PARAM, IA_XHEAAC_DEC_CONFIG_PARAM_MP4FLAG, &raw) ||
            !call(IA_API_CMD_SET_CONFIG_PARAM, IA_XHEAAC_DEC_CONFIG_PARAM_MAX_CHANNEL, &max_channels) ||
            !call(IA_API_CMD_GET_MEMTABS_SIZE, 0, &size)) return false;
        void* tables = allocate(size);
        if (!tables || !call(IA_API_CMD_SET_MEMTABS_PTR, 0, tables) ||
            !call(IA_API_CMD_INIT, IA_CMD_TYPE_INIT_API_POST_CONFIG_PARAMS, nullptr) ||
            !call(IA_API_CMD_GET_N_MEMTABS, 0, &count) || count > 16) return false;
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t type, alignment;
            if (!call(IA_API_CMD_GET_MEM_INFO_SIZE, i, &size) ||
                !call(IA_API_CMD_GET_MEM_INFO_ALIGNMENT, i, &alignment) ||
                !call(IA_API_CMD_GET_MEM_INFO_TYPE, i, &type)) return false;
            auto* area = allocate(size, alignment);
            if (!area || !call(IA_API_CMD_SET_MEM_PTR, i, area)) return false;
            if (type == IA_MEMTYPE_INPUT) { input_ = area; capacity_ = size; }
            if (type == IA_MEMTYPE_OUTPUT) { output_ = area; output_size_ = size; }
        }
        return input_ && output_ && configure(config);
    }

    bool decode(Bytes packet, std::vector<float>& pcm) override {
        // For AAC-LC libxaac first parses AudioSpecificConfig, then needs
        // the first complete access unit for both setup and decoding.
        if (!ready_ && (!configure(packet) || !ready_)) return false;
        uint32_t bytes = 0;
        if (!supply(packet) || !call(IA_API_CMD_EXECUTE, IA_CMD_TYPE_DO_EXECUTE, nullptr) ||
            !call(IA_API_CMD_GET_OUTPUT_BYTES, 0, &bytes) || !info() ||
            bytes > output_size_ || bytes % (channels * 2)) return false;
        pcm.resize(bytes / 2);
        auto* samples = static_cast<const int16_t*>(output_);
        for (size_t i = 0; i < pcm.size(); ++i) pcm[i] = samples[i] / 32768.0f;
        return true;
    }
};

class Mp4 final : public Source {
    BufferedSlice file_;
    MP4D_demux_t movie_{};
    unsigned track_ = 0, index_ = 0;
    uint64_t discard_ = 0, skip_ticks_ = 0;
    std::unique_ptr<Aac> aac_;
    std::vector<uint8_t> packet_;
    std::vector<float> pcm_;

    bool reset() {
        auto& t = movie_.track[track_];
        aac_.reset();
        aac_ = make_aac({t.dsi, t.dsi_bytes}, 0, 0);
        return bool(aac_);
    }

public:
    explicit Mp4(Slice f) : file_(f) {}
    ~Mp4() override { MP4D_close(&movie_); }
    bool init() {
        auto read = [](int64_t offset, void* data, size_t n, void* opaque) -> int {
            return static_cast<BufferedSlice*>(opaque)->copy(offset, data, n) ? 0 : -1;
        };
        if (!MP4D_open(&movie_, read, &file_, file_.size)) return false;
        for (; track_ < movie_.track_count; ++track_) {
            const auto& t = movie_.track[track_];
            if (t.handler_type != MP4D_HANDLER_TYPE_SOUN || !t.sample_count ||
                !t.timescale || !t.dsi || t.dsi_bytes < 2 || t.dsi_bytes > 4096) continue;
            unsigned type = t.object_type_indication;
            if (type != MP4_OBJECT_TYPE_AUDIO_ISO_IEC_14496_3 &&
                (type < MP4_OBJECT_TYPE_AUDIO_ISO_IEC_13818_7_MAIN_PROFILE ||
                 type > MP4_OBJECT_TYPE_AUDIO_ISO_IEC_13818_7_SSR_PROFILE)) continue;
            if (!reset()) continue;
            uint64_t ticks = uint64_t(t.duration_hi) << 32 | t.duration_lo;
            if (ticks && ticks <= UINT64_MAX / 1000 && ticks * 1000 / t.timescale < UINT32_MAX)
                duration = uint32_t(ticks * 1000 / t.timescale);
            return true;
        }
        return false;
    }

    bool seek(uint32_t ms) override {
        auto& t = movie_.track[track_];
        if (!reset()) return false;
        // Start before the requested timestamp for transform overlap.
        uint64_t target = uint64_t(ms) * t.timescale / 1000;
        unsigned first = 0, last = t.sample_count;
        while (first < last) {
            unsigned mid = first + (last - first) / 2, bytes = 0, dts = 0;
            MP4D_frame_offset(&movie_, track_, mid, &bytes, &dts, nullptr, nullptr, nullptr);
            if (dts < target) first = mid + 1;
            else last = mid;
        }
        index_ = first > 2 ? first - 2 : 0;
        unsigned bytes = 0, dts = 0;
        MP4D_frame_offset(&movie_, track_, index_, &bytes, &dts, nullptr, nullptr, nullptr);
        discard_ = 0;
        skip_ticks_ = target > dts ? target - dts : 0;
        return true;
    }
    int pull(float* dst, int capacity) override {
        while (index_ < movie_.track[track_].sample_count) {
            unsigned n = 0;
            auto pos = MP4D_frame_offset(&movie_, track_, index_++, &n, nullptr, nullptr, nullptr, nullptr);
            if (!n || n > (1u << 20)) return -1;
            packet_.resize(n);
            if (!file_.copy(pos, packet_.data(), n) || !aac_->decode(packet_, pcm_)) return -1;
            if (rate && (channels != aac_->channels || rate != aac_->rate)) return -1;
            rate = aac_->rate;
            channels = aac_->channels;
            if (skip_ticks_) {
                if (skip_ticks_ > UINT64_MAX / rate) return -1;
                discard_ = skip_ticks_ * rate / movie_.track[track_].timescale;
                skip_ticks_ = 0;
            }
            size_t frames = pcm_.size() / channels;
            size_t skip = std::min<size_t>(discard_, frames);
            discard_ -= skip;
            if (frames == skip) continue;
            if (frames - skip > size_t(capacity)) return -1;
            std::copy(pcm_.begin() + skip * channels, pcm_.end(), dst);
            return int(frames - skip);
        }
        return 0;
    }
};

class Simple final : public Source {
    Slice file_;
    ma_decoder decoder_{};
    bool ready_ = false;
public:
    explicit Simple(Slice f) : file_(f) {}
    ~Simple() override { if (ready_) ma_decoder_uninit(&decoder_); }
    bool init() {
        auto read = [](ma_decoder* d, void* data, size_t bytes, size_t* got) {
            auto n = static_cast<Slice*>(d->pUserData)->read(data, bytes);
            *got = n > 0 ? size_t(n) : 0;
            return n < 0 ? MA_IO_ERROR : n ? MA_SUCCESS : MA_AT_END;
        };
        auto seek = [](ma_decoder* d, ma_int64 offset, ma_seek_origin origin) {
            int whence = origin == ma_seek_origin_current ? SEEK_CUR :
                         origin == ma_seek_origin_end ? SEEK_END : SEEK_SET;
            return static_cast<Slice*>(d->pUserData)->seek(offset, whence) ? MA_SUCCESS : MA_BAD_SEEK;
        };
        auto config = ma_decoder_config_init(ma_format_f32, 0, 0);
        if (ma_decoder_init(read, seek, &file_, &config, &decoder_) != MA_SUCCESS) return false;
        ready_ = true;
        rate = decoder_.outputSampleRate;
        channels = decoder_.outputChannels;
        if (rate < 1000 || rate > 768000 || channels < 1 || channels > 8) return false;
        ma_uint64 length = 0;
        if (ma_decoder_get_length_in_pcm_frames(&decoder_, &length) == MA_SUCCESS) set_frames(length);
        return true;
    }
    int pull(float* dst, int capacity) override {
        ma_uint64 got = 0;
        auto rc = ma_decoder_read_pcm_frames(&decoder_, dst, capacity, &got);
        return rc == MA_SUCCESS || rc == MA_AT_END ? int(got) : -1;
    }
    bool seek(uint32_t ms) override {
        return ma_decoder_seek_to_pcm_frame(&decoder_, uint64_t(ms) * rate / 1000) == MA_SUCCESS;
    }
};
} // namespace

std::unique_ptr<Aac> make_aac(Bytes config, int, int) {
    auto codec = std::make_unique<Xaac>();
    if (!codec->init(config)) return {};
    return codec;
}

std::unique_ptr<Source> open_platform(Slice file, Bytes prefix) {
    if (prefix.size() >= 8 && !memcmp(prefix.data() + 4, "ftyp", 4)) {
        auto mp4 = std::make_unique<Mp4>(file);
        if (!mp4->init()) return {};
        return mp4;
    }
    auto decoder = std::make_unique<Simple>(file);
    if (!decoder->init()) return {};
    return decoder;
}
} // namespace artlet::audio
