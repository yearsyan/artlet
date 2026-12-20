#pragma once

#include "audio/pcm.hpp"
#include "guest/libdl.hpp"
#include "guest/ndk/ndk_apis.hpp"

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace artlet::guest::aaudio {

// The hosted library cannot include Bionic headers. Values are the LP64
// AAudio ABI and are checked by tests compiled against the real NDK.
enum Result : int32_t {
    Ok = 0, Disconnected = -899, IllegalArgument = -898, Internal = -896,
    InvalidState = -895, InvalidHandle = -892, Unimplemented = -890,
    Unavailable = -889, NoFreeHandles = -888, NoMemory = -887, Null = -886,
    Timeout = -885, WouldBlock = -884, InvalidFormat = -883,
    OutOfRange = -882, NoService = -881, InvalidRate = -880
};
enum State : int32_t {
    Uninitialized, Unknown, Open, Starting, Started, Pausing, Paused, Flushing,
    Flushed, Stopping, Stopped, Closing, Closed, Lost
};
enum Format : int32_t { Unspecified, I16, Float, Packed24, I32 };
enum Direction : int32_t { Output, Input };
constexpr int32_t Shared = 1;
constexpr int32_t MaxFrames = 1 << 20;

struct Builder {
    AAudioDataInvoke invoke_data = nullptr;
    AAudioErrorInvoke invoke_error = nullptr;
    uintptr_t data_callback = 0, data_user = 0;
    uintptr_t error_callback = 0, error_user = 0;
    int32_t device_id = 0;
    int32_t sample_rate = 0;
    int32_t channel_count = 0;
    uint32_t channel_mask = 0;
    int32_t format = Unspecified;
    int32_t sharing_mode = Shared;
    int32_t direction = Output;
    int32_t capacity = 0;
    int32_t performance = 10; // NONE
    int32_t callback_frames = 0;
    int32_t usage = 1;
    int32_t content_type = 2;
    int32_t input_preset = 6;
    int32_t session = -1;
    int32_t capture_policy = 1;
    int32_t spatialization = 1; // AUTO
    bool spatialized = false;
    bool privacy = false, privacy_set = false;
    std::string package, attribution;

    int32_t validate() const;
};

struct Stream {
    explicit Stream(const Builder& b) : config(b) {}
    int32_t initialize();
    int32_t request(State target);
    int32_t release();
    int32_t wait(int32_t current, int32_t* next, int64_t timeout_ns);
    int32_t transfer(bool reading, void* buffer, int32_t count, int64_t timeout_ns);
    int32_t set_size(int32_t frames);
    int32_t size();
    int32_t state();
    int32_t xruns();
    int64_t frames(bool written);
    int32_t timestamp(int32_t clock, int64_t* position, int64_t* time_ns);

    // Immutable after the stream is opened.
    Builder config;
    audio::DeviceSpec hardware{};
    int32_t burst = 0;
    int32_t capacity = 0;

private:
    using Clock = std::chrono::steady_clock;
    using Time = Clock::time_point;
    using Lock = std::unique_lock<std::mutex>;
    static Time deadline(int64_t ns);
    void run();
    void set_state(State state);
    void enable(bool enabled);
    void refresh(Time now);
    int32_t queued() const;
    int32_t move_frames(bool reading, uint8_t* buffer, int32_t count);
    void wait_until(Lock& lock, Time until);
    bool on_worker() const;

    std::mutex mu_;
    std::condition_variable cv_;
    State state_ = Open;
    int32_t size_ = 0, xruns_ = 0;
    int32_t frame_bytes_ = 0, host_frame_bytes_ = 0;
    int64_t written_ = 0, read_ = 0, dropped_ = 0;
    int64_t fraction_ = 0;
    Time updated_{}, next_callback_{};
    bool starving_ = false, error_sent_ = false;
    uint64_t generation_ = 0;
    unsigned waiting_ = 0;
    std::thread worker_;
    std::thread::id worker_id_;
    dl::Lease data_lease_, error_lease_;
    std::unique_ptr<audio::Output> output_;
    std::unique_ptr<audio::Input> input_;
    std::vector<uint8_t> callback_buffer_;
    std::vector<uint8_t> conversion_;
};

}  // namespace artlet::guest::aaudio
