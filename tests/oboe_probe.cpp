// Optional smoke test against a real Oboe static library.
#include <oboe/Oboe.h>
#include <atomic>
#include <cstring>
#include <unistd.h>

namespace {
class Callback final : public oboe::AudioStreamDataCallback {
public:
    std::atomic<int> calls{0};
    oboe::DataCallbackResult onAudioReady(oboe::AudioStream* stream, void* data,
                                          int32_t frames) override {
        if (stream->getDirection() == oboe::Direction::Output)
            std::memset(data, 0, frames * stream->getBytesPerFrame());
        ++calls;
        return oboe::DataCallbackResult::Continue;
    }
};
} // namespace

static const char* exercise(oboe::AudioApi api, oboe::Direction direction) {
    Callback callback;
    oboe::AudioStreamBuilder builder;
    builder.setAudioApi(api)
            ->setDirection(direction)
            ->setSharingMode(oboe::SharingMode::Shared)
            ->setPerformanceMode(oboe::PerformanceMode::LowLatency)
            ->setFormat(oboe::AudioFormat::Float)
            ->setChannelCount(direction == oboe::Direction::Input ? 1 : 2)
            ->setDataCallback(&callback);
    std::shared_ptr<oboe::AudioStream> stream;
    if (builder.openStream(stream) != oboe::Result::OK) return "Oboe open";
    const char* error = nullptr;
    if (stream->getAudioApi() != api) error = "Oboe fallback";
    else if (stream->start() != oboe::Result::OK) error = "Oboe start";
    else {
        for (int i = 0; i < 1000 && callback.calls < 6; ++i) usleep(1000);
        if (callback.calls < 6) error = "Oboe callbacks";
        if (stream->stop() != oboe::Result::OK) error = "Oboe stop";
    }
    if (stream->close() != oboe::Result::OK) error = "Oboe close";
    return error;
}

extern "C" const char* oboe_probe() {
#ifdef OBOE_OPENSL
    constexpr auto api = oboe::AudioApi::OpenSLES;
#else
    constexpr auto api = oboe::AudioApi::AAudio;
#endif
    if (auto* issue = exercise(api, oboe::Direction::Output)) return issue;
    return exercise(api, oboe::Direction::Input);
}
