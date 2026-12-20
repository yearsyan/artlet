// Deterministic PCM, timeout and device failure tests. No physical sound card.
#include "guest/ndk/aaudio_stream.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {
using namespace std::chrono_literals;
namespace aa = artlet::guest::aaudio;
namespace audio = artlet::audio;
#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "line %d: %s\n", __LINE__, #expr); std::abort(); \
} } while (0)

constexpr audio::DeviceSpec device_spec{48000, 2, audio::Format::S32, 48};
constexpr uint8_t packed[] = {0, 0, 128, 255, 255, 255, 1, 2, 3, 255, 255, 127};
constexpr uint8_t expanded[] = {0, 0, 0, 128, 0, 255, 255, 255, 0, 1, 2, 3, 0, 255, 255, 127};
std::atomic<bool> connected{true};
std::atomic<int> errors{0};

class Sink final : public audio::Output {
    int pending_ = 0;
public:
    audio::DeviceSpec device() const override { return device_spec; }
    bool connected() const override { return ::connected.load(); }
    bool put(const void* data, int bytes) override {
        if (!pending_) {
            CHECK(bytes == sizeof(expanded));
            CHECK(std::memcmp(data, expanded, sizeof(expanded)) == 0);
        }
        pending_ += bytes;
        return true;
    }
    int queued() const override { return pending_; } // stalled hardware
    void clear() override { pending_ = 0; }
    void play(bool) override {}
    void gain(float) override {}
};

class Source final : public audio::Input {
    // Enough for one overflow. Only the last four samples contain our pattern.
    std::array<uint8_t, 52 * 4> samples_{};
    int offset_ = 0;
public:
    Source() {
        std::memcpy(samples_.data() + samples_.size() - sizeof(expanded), expanded, sizeof(expanded));
    }
    audio::DeviceSpec device() const override { return device_spec; }
    bool connected() const override { return true; }
    int available() const override { return int(samples_.size()) - offset_; }
    void clear() override { offset_ = int(samples_.size()); }
    void record(bool) override {}
    int read(void* data, int bytes) override {
        const int n = std::min(bytes, available());
        std::memcpy(data, samples_.data() + offset_, n);
        offset_ += n;
        return n;
    }
};

void playback() {
    audio::factory = [](int rate, int channels, audio::Format format) -> audio::Output* {
        CHECK(rate == 48000 && channels == 1 && format == audio::Format::S32);
        return new Sink;
    };
    aa::Builder builder;
    builder.format = aa::Packed24;
    builder.channel_count = 1;
    builder.error_callback = 1;
    builder.invoke_error = [](uintptr_t, uintptr_t stream, uintptr_t, int32_t error) {
        CHECK(error == aa::Disconnected);
        CHECK(reinterpret_cast<aa::Stream*>(stream)->release() == aa::InvalidState);
        ++errors;
    };
    aa::Stream stream(builder);
    CHECK(stream.initialize() == aa::Ok);
    CHECK(stream.set_size(0) == 48);
    std::array<uint8_t, 48 * 3> buffer{};
    std::memcpy(buffer.data(), packed, sizeof(packed));
    CHECK(stream.transfer(false, buffer.data(), 4, 0) == 4);
    CHECK(stream.request(aa::Started) == aa::Ok);
    const auto start = std::chrono::steady_clock::now();
    CHECK(stream.transfer(false, buffer.data(), 48, 5000000) == 44);
    CHECK(std::chrono::steady_clock::now() - start >= 4ms);
    CHECK(stream.transfer(false, buffer.data(), 1, 0) == 0);
    CHECK(stream.frames(true) == 48 && stream.frames(false) == 0);
    connected = false;
    for (int i = 0; !errors && i < 1000; ++i) std::this_thread::sleep_for(1ms);
    CHECK(errors == 1 && stream.state() == aa::Lost);
    CHECK(stream.transfer(false, buffer.data(), 1, 0) == aa::Disconnected);
    CHECK(stream.release() == aa::Ok && errors == 1);
    audio::factory = nullptr;
}

void capture() {
    aa::Builder builder;
    builder.direction = aa::Input;
    builder.input_preset = 7; // voice communication
    builder.format = aa::Packed24;
    audio::input_factory = [](int, int, audio::Format) -> audio::Input* { return nullptr; };
    CHECK(aa::Stream(builder).initialize() == aa::Unavailable);
    audio::input_factory = [](int, int, audio::Format) -> audio::Input* { return new Source; };
    aa::Stream stream(builder);
    CHECK(stream.initialize() == aa::Ok && stream.set_size(48) == 48);
    CHECK(stream.config.privacy);
    CHECK(stream.request(aa::Started) == aa::Ok);
    CHECK(stream.xruns() == 1 && stream.frames(true) == 52 && stream.frames(false) == 0);
    std::array<uint8_t, 52 * 3> buffer{};
    CHECK(stream.transfer(true, buffer.data(), 52, 0) == 48);
    CHECK(std::memcmp(buffer.data() + 44 * 3, packed, sizeof(packed)) == 0);
    CHECK(stream.request(aa::Stopped) == aa::Ok && stream.frames(false) == 48);
    CHECK(stream.release() == aa::Ok);
    audio::input_factory = nullptr;
}
} // namespace

int main() {
    playback();
    capture();
}
