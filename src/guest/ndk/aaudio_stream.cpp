#include "guest/ndk/aaudio_stream.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

namespace artlet::guest::aaudio {
namespace {
using namespace std::chrono_literals;
using Ns = std::chrono::nanoseconds;
constexpr int64_t Second = 1000000000;
constexpr int Chunk = 4096;
std::atomic<int32_t> next_session{1000};

bool valid_channel_mask(uint32_t mask, bool input) {
    // Public positional masks from NDK API 35. Index masks are private.
    switch (mask) {
        case 0: case 1: case 3: case 0x3f:
        case 0xc0003: case 0xc000b: case 0xc0007: case 0xc000f:
            return true;
        case 0x104: return input; // FRONT_BACK
        case 0xb: case 0x7: case 0x103: case 0xf: case 0x33: case 0x603:
        case 0x107: case 0x37: case 0x60f: case 0x13f: case 0x63f: case 0xc003f:
        case 0x2d03f: case 0xc063f: case 0x2d63f: case 0x302d63f: case 0x30ed63f:
            return !input;
        default: return false;
    }
}

} // namespace

int32_t Builder::validate() const {
    if (direction != Output && direction != Input) return IllegalArgument;
    if (sharing_mode != 0 && sharing_mode != Shared) return IllegalArgument;
    if (sample_rate && (sample_rate < 8000 || sample_rate > 192000)) return InvalidRate;
    if (channel_count < 0 || channel_count > 24 || device_id < 0 ||
        capacity < 0 || capacity > MaxFrames ||
        callback_frames < 0 || callback_frames > MaxFrames) return OutOfRange;
    if (!valid_channel_mask(channel_mask, direction == Input)) return IllegalArgument;
    if (format < Unspecified || format > I32) return InvalidFormat;
    if (performance < 10 || performance > 12 ||
        spatialization < 0 || spatialization > 2 ||
        capture_policy < 0 || capture_policy > 3 ||
        content_type < 0 || content_type > 4) return IllegalArgument;
    if (!((usage >= 0 && usage <= 6) || (usage >= 10 && usage <= 14) ||
          usage == 16 || (usage >= 1000 && usage <= 1003))) return IllegalArgument;
    switch (input_preset) {
        case 0: case 1: case 5: case 6: case 7: case 9: case 10: break;
        case 1997: case 1999: return Unavailable; // system echo reference and hotword
        default: return IllegalArgument;
    }
    return Ok;
}

int32_t Stream::initialize() {
    auto& c = config;
    const bool input = c.direction == Input;
    if (!c.sample_rate) c.sample_rate = 48000;
    if (!c.channel_count) c.channel_count = input ? 1 : 2;
    if (!c.format) c.format = Float;
    if (!c.usage) c.usage = 1;
    if (!c.capture_policy) c.capture_policy = 1;
    if (!c.spatialization) c.spatialization = 1;
    if (!c.content_type) c.content_type = 2;
    if (!c.input_preset) c.input_preset = 6;
    if (!c.privacy_set) c.privacy = input && (c.input_preset == 5 || c.input_preset == 7);
    if (c.session == 0) c.session = next_session.fetch_add(1);
    c.sharing_mode = Shared;
    c.device_id = input ? 2 : 1;

    auto fmt = c.format == Float ? audio::Format::Float :
               c.format == I16 ? audio::Format::S16 : audio::Format::S32;
    frame_bytes_ = (c.format == I16 ? 2 : c.format == Packed24 ? 3 : 4) * c.channel_count;
    host_frame_bytes_ = (c.format == I16 ? 2 : 4) * c.channel_count;
    if (input && audio::input_factory) {
        input_ = audio::open_input(c.sample_rate, c.channel_count, fmt);
        if (!input_) return Unavailable;
        hardware = input_->device();
    } else if (!input && audio::factory) {
        output_ = audio::open(c.sample_rate, c.channel_count, fmt);
        if (!output_) return Unavailable;
        output_->set_stream_type(audio::stream_for_usage(c.usage));
        hardware = output_->device();
    } else {
        // Only the explicitly device-less backend uses a synthetic clock.
        hardware = {48000, input ? 1 : 2, audio::Format::Float, c.performance == 12 ? 192 : 480};
    }
    if (hardware.rate <= 0 || hardware.channels <= 0 || hardware.burst_frames <= 0)
        return Unavailable;
    burst = std::clamp<int64_t>((int64_t(hardware.burst_frames) * c.sample_rate +
                                hardware.rate - 1) / hardware.rate, 1, MaxFrames / 4);
    const int32_t callback = c.data_callback ? (c.callback_frames ? c.callback_frames : burst) : 0;
    size_ = std::min(MaxFrames, 2 * std::max(burst, callback));
    capacity = std::max(c.capacity ? c.capacity : 4 * burst, size_);
    if (c.data_callback) {
        // Real Android AAudio backs callbacks with a larger FIFO; reserve
        // capacity headroom beyond a single burst so a transient ring-buffer
        // overrun in guest audio callbacks (e.g. Wwise CAkRingBuffer::Read
        // under cold-block translation) cannot corrupt adjacent host heap.
        const int32_t headroom = std::min<int32_t>(
            MaxFrames, std::max<int32_t>(callback, std::min<int32_t>(capacity, 16384) + 4096));
        callback_buffer_.resize(size_t(headroom) * frame_bytes_);
        data_lease_ = dl::retain(c.data_callback);
    }
    if (c.error_callback) error_lease_ = dl::retain(c.error_callback);
    if (c.format == Packed24 || input_)
        conversion_.resize(size_t(Chunk) * host_frame_bytes_);
    if (std::getenv("ARTLET_TRACE_AUDIO")) {
        std::fprintf(stderr, "[Artlet][AAudio] %s backend=%s rate=%d channels=%d format=%d "
                     "burst=%d capacity=%d callback=%d\n", input ? "input" : "output",
                     input_ || output_ ? "device" : "clock", c.sample_rate, c.channel_count,
                     c.format, burst, capacity, callback);
    }
    worker_ = std::thread([this] { run(); });
    return Ok;
}

Stream::Time Stream::deadline(int64_t ns) {
    auto now = Clock::now();
    return ns >= std::chrono::duration_cast<Ns>(Time::max() - now).count()
            ? Time::max() : now + Ns(std::max<int64_t>(ns, 0));
}

bool Stream::on_worker() const { return worker_id_ == std::this_thread::get_id(); }

void Stream::set_state(State state) {
    if (state == Stopping && output_ && !output_->drain()) state = Lost;
    state_ = state;
    ++generation_;
    cv_.notify_all();
}

void Stream::enable(bool enabled) {
    if (output_) output_->play(enabled);
    if (input_) input_->record(enabled);
}

int32_t Stream::queued() const {
    return int32_t(std::clamp<int64_t>(written_ - read_ - dropped_, 0, INT32_MAX));
}

// Both counters stay monotonic. For playback the device consumes frames,
// for recording it produces them. SDL reports bytes in the stream's client
// format, even when resampling to/from a different device format.
void Stream::refresh(Time now) {
    if (state_ == Closed || state_ == Closing || state_ == Lost) return;
    if ((output_ && !output_->connected()) || (input_ && !input_->connected())) {
        set_state(Lost);
        return;
    }
    if (state_ != Started && state_ != Stopping) return;
    const auto elapsed = std::chrono::duration_cast<Ns>(now - updated_).count();
    const int64_t scaled = elapsed % Second * config.sample_rate + fraction_;
    const int64_t ticks = elapsed / Second * config.sample_rate + scaled / Second;
    fraction_ = scaled % Second;
    updated_ = now;
    const auto before = queued();
    bool xrun = false;
    if (config.direction == Output) {
        if (output_) {
            const int bytes = output_->queued();
            if (bytes < 0) { set_state(Lost); return; }
            read_ = std::max(read_, written_ - bytes / host_frame_bytes_);
        } else {
            read_ += std::min<int64_t>(ticks, before);
        }
        xrun = state_ == Started && ticks > before && queued() == 0;
        if (state_ == Stopping && queued() == 0) {
            enable(false);
            set_state(Stopped);
        }
    } else {
        if (input_) {
            const int bytes = input_->available();
            if (bytes < 0) { set_state(Lost); return; }
            written_ = std::max(written_, read_ + dropped_ + bytes / host_frame_bytes_);
        } else {
            written_ += ticks;
        }
        // Bound recording latency without reporting discarded frames as reads.
        if (written_ - read_ - dropped_ > size_) {
            xrun = true;
            if (!input_) dropped_ = written_ - read_ - size_;
            while (queued() > size_) {
                const int amount = std::min(queued() - size_, Chunk);
                int got = input_->read(conversion_.data(), amount * host_frame_bytes_);
                if (got < 0) { set_state(Lost); return; }
                if (got < host_frame_bytes_) break;
                dropped_ += got / host_frame_bytes_;
            }
        }
    }
    if (xrun && !starving_ && xruns_ < INT32_MAX) ++xruns_;
    if (ticks || queued() != before) starving_ = xrun;
}

// Called with mu_ held. Conversion storage is preallocated at open, and
// byte counts sent to SDL are bounded independently of the caller's count.
int32_t Stream::move_frames(bool reading, uint8_t* buffer, int32_t count) {
    const bool packed = config.format == Packed24;
    int32_t total = 0;
    while (total < count) {
        const auto n = std::min(count - total, Chunk);
        auto* ptr = buffer + size_t(total) * frame_bytes_;
        auto* host = packed ? conversion_.data() : ptr;
        if (reading) {
            int bytes = n * host_frame_bytes_;
            if (input_) bytes = input_->read(host, bytes);
            else std::memset(host, 0, bytes);
            if (bytes < 0) { set_state(Lost); break; }
            const auto got = bytes / host_frame_bytes_;
            if (packed) audio::pack24(ptr, host, size_t(got) * config.channel_count);
            read_ += got;
            total += got;
            if (got < n) break;
        } else {
            if (packed) audio::unpack24(host, ptr, size_t(n) * config.channel_count);
            if (output_ && !output_->put(host, n * host_frame_bytes_)) {
                set_state(Lost);
                break;
            }
            written_ += n;
            total += n;
        }
    }
    if (total) starving_ = false;
    return total;
}

void Stream::run() {
    Lock lock(mu_);
    worker_id_ = std::this_thread::get_id();
    const bool input = config.direction == Input;
    const auto frames = config.callback_frames ? config.callback_frames : burst;
    const Ns period(Second * frames / config.sample_rate);
    const Ns poll = std::clamp(Ns(Second * burst / config.sample_rate / 2), Ns(1ms), Ns(10ms));
    for (;;) {
        if (state_ == Closing) return;
        auto now = Clock::now();
        refresh(now);
        if (state_ == Lost && !error_sent_ && config.error_callback) {
            error_sent_ = true;
            lock.unlock();
            config.invoke_error(config.error_callback, uintptr_t(this), config.error_user, Disconnected);
            lock.lock();
            continue;
        }
        if (state_ != Started && state_ != Stopping) {
            cv_.wait(lock);
            continue;
        }
        if (state_ != Started || !config.data_callback) {
            // Synchronous playback only needs a worker during draining or
            // to report disconnects. Writers also refresh the device queue.
            if (state_ == Started && !input && !config.error_callback) cv_.wait(lock);
            else cv_.wait_until(lock, now + poll);
            continue;
        }
        // SDL consumes whole bursts. Fill available space ahead of playback,
        // even if the app requests a callback smaller than a device burst.
        // Only the device-less backend needs a software callback clock.
        const bool ready = input ? queued() >= frames : size_ - queued() >= frames;
        const bool timed = !input_ && !output_ && now < next_callback_;
        if (!ready || timed) {
            auto wake = now + poll;
            if (timed) wake = std::min(wake, next_callback_);
            cv_.wait_until(lock, wake);
            continue;
        }
        auto* data = callback_buffer_.data();
        if (input) {
            if (move_frames(true, data, frames) != frames) {
                if (state_ != Lost) cv_.wait_until(lock, now + poll);
                continue;
            }
        } else {
            std::memset(data, 0, size_t(frames) * frame_bytes_);
        }
        if (!input_ && !output_) next_callback_ = std::max(next_callback_ + period, now);
        const auto generation = generation_;
        lock.unlock();
        const auto action = config.invoke_data(config.data_callback, uintptr_t(this),
                                               config.data_user, uintptr_t(data), frames);
        lock.lock();
        if (generation != generation_) continue;
        refresh(Clock::now());
        if (state_ != Started) continue;
        if (!input) move_frames(false, data, frames);
        if (action && state_ == Started) {
            if (!input && queued()) set_state(Stopping);
            else {
                enable(false);
                set_state(Stopped);
            }
        }
    }
}

int32_t Stream::request(State target) {
    Lock lock(mu_);
    if (on_worker() || state_ == Closed || state_ == Closing) return InvalidState;
    const auto now = Clock::now();
    refresh(now);
    if (state_ == Lost) return Disconnected;
    const bool input = config.direction == Input;
    if (input && (target == Paused || target == Flushed)) return Unimplemented;
    switch (target) {
        case Started:
            if (state_ == Started) return InvalidState;
            updated_ = now;
            fraction_ = 0;
            starving_ = false;
            next_callback_ = now;
            enable(true);
            break;
        case Paused:
            if (state_ != Started) return InvalidState;
            enable(false);
            break;
        case Flushed:
            if (state_ != Open && state_ != Paused && state_ != Stopped && state_ != Flushed)
                return InvalidState;
            if (output_) output_->clear();
            read_ = written_;
            break;
        case Stopped:
            if (state_ == Stopped || state_ == Stopping) return Ok;
            if (!input && state_ == Started && queued()) {
                set_state(Stopping);
                return Ok;
            }
            enable(false);
            if (input_) input_->clear();
            if (output_) output_->clear();
            if (input) dropped_ = written_ - read_;
            else read_ = written_;
            break;
        default: return InvalidState;
    }
    set_state(target);
    refresh(Clock::now());
    return state_ == Lost ? Disconnected : Ok;
}

int32_t Stream::release() {
    Lock lock(mu_);
    if (state_ == Closed) return Ok;
    if (on_worker() || state_ == Closing) return InvalidState;
    set_state(Closing);
    enable(false);
    lock.unlock();
    if (worker_.joinable()) worker_.join();
    lock.lock();
    cv_.wait(lock, [&] { return !waiting_; });
    output_.reset();
    input_.reset();
    lock.unlock();
    // Dropping the last lease can invoke ELF finalizers, including ones
    // that call back into libaaudio. Never hold mu_ across that boundary.
    data_lease_.reset();
    error_lease_.reset();
    lock.lock();
    set_state(Closed);
    return Ok;
}

void Stream::wait_until(Lock& lock, Time until) {
    ++waiting_;
    cv_.wait_until(lock, until);
    if (!--waiting_ && state_ == Closing) cv_.notify_all();
}

int32_t Stream::wait(int32_t current, int32_t* next, int64_t timeout_ns) {
    if (!next) return Null;
    Lock lock(mu_);
    const auto end = deadline(timeout_ns);
    while (state_ == current && state_ != Closing && state_ != Closed && state_ != Lost && !on_worker() &&
           Clock::now() < end) wait_until(lock, end);
    *next = state_;
    return current == state_ ? Timeout : Ok;
}

int32_t Stream::transfer(bool reading, void* buffer, int32_t count, int64_t timeout_ns) {
    if (!buffer) return Null;
    if (count < 0 || timeout_ns < 0) return IllegalArgument;
    if (!count) return 0;
    if (count > INT32_MAX / frame_bytes_) return OutOfRange;
    const auto end = deadline(timeout_ns);
    Lock lock(mu_);
    if (reading != (config.direction == Input) || on_worker() ||
        (config.data_callback && state_ == Started)) return InvalidState;
    int32_t total = 0;
    while (total < count) {
        auto now = Clock::now();
        refresh(now);
        if (state_ == Lost) return total ? total : Disconnected;
        if (state_ == Closed || state_ == Closing || state_ == Stopping)
            return total ? total : InvalidState;
        const int available = reading ? queued() : size_ - queued();
        if (available > 0) {
            auto* data = static_cast<uint8_t*>(buffer) + size_t(total) * frame_bytes_;
            const int moved = move_frames(reading, data, std::min(available, count - total));
            total += moved;
            if (state_ == Lost) return total ? total : Disconnected;
            if (total == count) break;
        }
        if (now >= end || state_ != Started) break;
        wait_until(lock, std::min(end, now + 1ms));
    }
    return total;
}

int32_t Stream::set_size(int32_t frames) {
    Lock lock(mu_);
    if (frames < 0) return OutOfRange;
    if (state_ == Closed || state_ == Closing) return InvalidState;
    if (state_ == Lost) return Disconnected;
    const int minimum = std::max(burst, config.data_callback ? config.callback_frames : 0);
    size_ = std::clamp(frames, minimum, capacity);
    cv_.notify_all();
    return size_;
}

int32_t Stream::size() { Lock lock(mu_); return size_; }
int32_t Stream::state() { Lock lock(mu_); refresh(Clock::now()); return state_; }
int32_t Stream::xruns() { Lock lock(mu_); refresh(Clock::now()); return xruns_; }

int64_t Stream::frames(bool written) {
    Lock lock(mu_);
    refresh(Clock::now());
    return written ? written_ : read_;
}

int32_t Stream::timestamp(int32_t clock, int64_t* position, int64_t* time_ns) {
    if (!position || !time_ns) return Null;
    // Android uses IDs 1 and 7. Mirror the Rewriter clock_gettime mapping
    // on Darwin, where the host IDs differ from the guest's.
    if (clock != 1 && clock != 7) return IllegalArgument;
    clockid_t id = CLOCK_MONOTONIC;
#if defined(__linux__)
    if (clock == 7) id = CLOCK_BOOTTIME;
#endif
    Lock lock(mu_);
    refresh(Clock::now());
    if (state_ == Lost) return Disconnected;
    if (state_ != Started) return InvalidState;
    timespec ts{};
    if (clock_gettime(id, &ts)) return Internal;
    *position = config.direction == Input ? written_ : read_;
    *time_ns = int64_t(ts.tv_sec) * Second + ts.tv_nsec;
    return Ok;
}

}  // namespace artlet::guest::aaudio
