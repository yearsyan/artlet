#include "media/audio_source.hpp"

#include <AudioToolbox/AudioToolbox.h>

namespace artlet::audio {
namespace {

AudioStreamBasicDescription floats(int rate, int channels) {
    AudioStreamBasicDescription out{};
    out.mSampleRate = rate;
    out.mFormatID = kAudioFormatLinearPCM;
    out.mFormatFlags = kAudioFormatFlagsNativeFloatPacked;
    out.mChannelsPerFrame = channels;
    out.mBitsPerChannel = 32;
    out.mFramesPerPacket = 1;
    out.mBytesPerPacket = out.mBytesPerFrame = channels * sizeof(float);
    return out;
}

AudioBufferList buffer(float* dst, int samples, int channels) {
    AudioBufferList out{};
    out.mNumberBuffers = 1;
    out.mBuffers[0] = {UInt32(channels), UInt32(samples * sizeof(float)), dst};
    return out;
}

class AppleFile final : public Source {
    Slice file_;
    AudioFileID id_ = nullptr;
    ExtAudioFileRef stream_ = nullptr;
public:
    explicit AppleFile(Slice file) : file_(file) {}
    ~AppleFile() override {
        if (stream_) ExtAudioFileDispose(stream_);
        if (id_) AudioFileClose(id_);
    }
    bool init() {
        auto read = [](void* ctx, SInt64 pos, UInt32 n, void* data, UInt32* got) -> OSStatus {
            auto rc = static_cast<Slice*>(ctx)->read_at(pos, data, n);
            *got = rc < 0 ? 0 : UInt32(rc);
            if (rc < 0) return kAudioFilePositionError;
            return noErr;
        };
        auto size = [](void* ctx) -> SInt64 { return static_cast<Slice*>(ctx)->size; };
        if (AudioFileOpenWithCallbacks(&file_, read, nullptr, size, nullptr, 0, &id_) ||
            ExtAudioFileWrapAudioFileID(id_, false, &stream_)) return false;
        AudioStreamBasicDescription asbd{};
        UInt32 n = sizeof(asbd);
        if (ExtAudioFileGetProperty(stream_, kExtAudioFileProperty_FileDataFormat, &n, &asbd) ||
            !(asbd.mSampleRate >= 1000 && asbd.mSampleRate <= 768000) ||
            asbd.mChannelsPerFrame < 1 || asbd.mChannelsPerFrame > 8) return false;
        rate = int(asbd.mSampleRate);
        channels = asbd.mChannelsPerFrame;
        auto pcm = floats(rate, channels);
        if (ExtAudioFileSetProperty(stream_, kExtAudioFileProperty_ClientDataFormat, sizeof(pcm), &pcm))
            return false;
        SInt64 frames = 0;
        n = sizeof(frames);
        if (!ExtAudioFileGetProperty(stream_, kExtAudioFileProperty_FileLengthFrames, &n, &frames))
            set_frames(frames);
        return true;
    }

    bool seek(uint32_t ms) override { return !ExtAudioFileSeek(stream_, SInt64(ms) * rate / 1000); }

    int pull(float* dst, int capacity) override {
        auto out = buffer(dst, capacity * channels, channels);
        UInt32 count = capacity;
        if (ExtAudioFileRead(stream_, &count, &out)) return -1;
        return int(count);
    }
};

class AppleAac final : public Aac {
    AudioConverterRef converter_ = nullptr;
    std::vector<uint8_t> input_;
    AudioStreamPacketDescription description_{};
    bool supplied_ = false;
    static constexpr OSStatus need_input = 1;

    static OSStatus pull(AudioConverterRef, UInt32* count, AudioBufferList* input,
                         AudioStreamPacketDescription** desc, void* opaque) {
        auto& a = *static_cast<AppleAac*>(opaque);
        if (a.supplied_) {
            *count = 0;
            return need_input; // temporary starvation, not end of stream
        }
        a.supplied_ = true;
        *count = 1;
        input->mNumberBuffers = 1;
        auto n = UInt32(a.input_.size());
        input->mBuffers[0] = {UInt32(a.channels), n, a.input_.data()};
        a.description_ = {0, 1024, n};
        if (desc) *desc = &a.description_;
        return noErr;
    }
public:
    ~AppleAac() override { if (converter_) AudioConverterDispose(converter_); }
    bool init(Bytes config, int hz, int ch) {
        rate = hz;
        channels = ch;
        AudioStreamBasicDescription src{};
        src.mSampleRate = rate;
        src.mFormatID = kAudioFormatMPEG4AAC;
        src.mFormatFlags = config[0] >> 3;
        src.mFramesPerPacket = 1024;
        src.mChannelsPerFrame = channels;
        auto dst = floats(rate, channels);
        // ADTS already describes the stream. A raw AudioSpecificConfig is
        // not a Core Audio decompression cookie.
        return !AudioConverterNew(&src, &dst, &converter_);
    }
    bool decode(Bytes packet, std::vector<float>& pcm) override {
        input_.assign(packet.begin(), packet.end());
        supplied_ = false;
        UInt32 frames = 1024;
        pcm.resize(frames * channels);
        auto out = buffer(pcm.data(), int(pcm.size()), channels);
        auto rc = AudioConverterFillComplexBuffer(converter_, pull, this, &frames, &out, nullptr);
        if ((rc && rc != need_input) || !supplied_ || frames > 1024) return false;
        pcm.resize(frames * channels);
        return true;
    }
};
} // namespace

std::unique_ptr<Source> open_platform(Slice file, Bytes) {
    auto stream = std::make_unique<AppleFile>(file);
    if (!stream->init()) return {};
    return stream;
}

std::unique_ptr<Aac> make_aac(Bytes config, int rate, int channels) {
    auto codec = std::make_unique<AppleAac>();
    if (!codec->init(config, rate, channels)) return {};
    return codec;
}
} // namespace artlet::audio
