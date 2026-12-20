// Exercise the public decoder API with no Android runtime, SDL or media tools.
#include "media/audio_decoder.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <unistd.h>

namespace {
using artlet::audio::Decoder;
using artlet::audio::Format;
#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "line %d: %s\n", __LINE__, #expr); std::abort(); \
} } while (0)

// A 200 ms, 48 kHz mono WAV surrounded by unrelated bytes in an APK-like slice.
constexpr int prefix = 37;
constexpr int frames = 9600;
constexpr int length = 44 + frames * 2;
int write_clip(FILE* file) {
    std::array<uint8_t, prefix + length + 53> storage{};
    uint8_t* p = storage.data() + prefix;
    auto word = [](uint8_t* dst, unsigned value) {
        for (int i = 0; i < 4; ++i) dst[i] = uint8_t(value >> (i * 8));
    };
    std::memcpy(p, "RIFF", 4);
    word(p + 4, length - 8);
    std::memcpy(p + 8, "WAVEfmt ", 8);
    word(p + 16, 16);
    p[20] = p[22] = 1;
    word(p + 24, 48000);
    word(p + 28, 96000);
    p[32] = 2;
    p[34] = 16;
    std::memcpy(p + 36, "data", 4);
    word(p + 40, length - 44);
    for (int i = 0; i < frames; ++i) p[45 + i * 2] = i < frames / 2 ? 32 : 224;
    CHECK(fwrite(storage.data(), 1, storage.size(), file) == storage.size());
    CHECK(fflush(file) == 0);
    int fd = fileno(file);
    CHECK(lseek(fd, 13, SEEK_SET) == 13);
    return fd;
}

void read_clip(int fd, int rate, int chunk) {
    auto decoder = Decoder::open(fd, prefix, length, rate, 2, Format::S16);
    CHECK(decoder && decoder->duration_ms() == 200);
    std::array<int16_t, 701 * 2> samples{};
    for (int ms : {0, 100, 0}) {
        CHECK(decoder->seek(ms));
        int total = 0;
        for (;;) {
            int n = decoder->read(reinterpret_cast<uint8_t*>(samples.data()), chunk);
            CHECK(n >= 0 && n <= chunk);
            if (!n) break;
            for (int i = 0; i < n; ++i) {
                CHECK(samples[2 * i] == samples[2 * i + 1]);
                if (total + i == rate / 20)
                    CHECK(ms ? samples[2 * i] < -6000 : samples[2 * i] > 6000);
            }
            total += n;
            CHECK(total <= rate / 5);
        }
        CHECK(total == rate * (200 - ms) / 1000);
        CHECK(lseek(fd, 0, SEEK_CUR) == 13);
    }
}
} // namespace

int main() {
    FILE* file = tmpfile();
    CHECK(file);
    int fd = write_clip(file);
    for (int rate : {8000, 24000, 44100, 48000, 96000}) {
        for (int chunk : {1, 701}) read_clip(fd, rate, chunk);
    }
    CHECK(!Decoder::open(fd, INT64_MAX, length, 48000, 1, Format::Float));
    CHECK(!Decoder::open(fd, prefix, 3, 48000, 1, Format::Float));
    fclose(file);

    auto stream = Decoder::adts(48000, 2, Format::S16);
    uint8_t frame[] = {0xff, 0xf1, 0x4c, 0x80, 0x01, 0x1f, 0xfc};
    uint8_t pcm[4]{};
    CHECK(stream && stream->read(pcm, 1) == Decoder::NeedInput);
    CHECK(!stream->push(frame, sizeof(frame))); // header declares 8 bytes
    CHECK(stream->push(nullptr, 0));
    CHECK(stream->read(pcm, 1) == 0);
    CHECK(!stream->push(nullptr, 0));
}
