#if defined(__linux__) && defined(ARTLET_ENABLE_SDL)

#include "graphics/host_vsync_source.hpp"

#include <SDL3/SDL.h>
#include <drm/drm.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

#include "platform/pal.hpp"

namespace artlet::gfx {
namespace {

constexpr int64_t kNsPerSec = 1'000'000'000LL;
constexpr int64_t kNsPerUsec = 1'000LL;
constexpr int64_t kMinPresentPhaseIntervalNs = 250'000'000LL;  // 250ms phase-lock cadence

void query_window_refresh_rate(SDL_Window* window,
                               uint32_t* out_num,
                               uint32_t* out_den,
                               uint64_t* out_display_id) {
    uint32_t num = 60;
    uint32_t den = 1;
    SDL_DisplayID disp = window ? SDL_GetDisplayForWindow(window) : 0;
    if (disp == 0) disp = SDL_GetPrimaryDisplay();
    const SDL_DisplayMode* mode = disp != 0 ? SDL_GetCurrentDisplayMode(disp) : nullptr;
    if (mode) {
        if (mode->refresh_rate_numerator > 0 && mode->refresh_rate_denominator > 0) {
            num = static_cast<uint32_t>(mode->refresh_rate_numerator);
            den = static_cast<uint32_t>(mode->refresh_rate_denominator);
        } else if (mode->refresh_rate >= 15.0f && mode->refresh_rate <= 360.0f) {
            const float rounded = std::round(mode->refresh_rate);
            if (std::fabs(mode->refresh_rate - rounded) < 0.05f) {
                num = static_cast<uint32_t>(rounded);
                den = 1;
            } else {
                num = static_cast<uint32_t>(std::lround(mode->refresh_rate * 1000.0));
                den = 1000;
            }
        }
    }
    if (out_num) *out_num = num;
    if (out_den) *out_den = den;
    if (out_display_id) *out_display_id = static_cast<uint64_t>(disp);
}

int open_working_drm_vblank_fd(std::string* out_card_name) {
    const char* disabled = std::getenv("ARTLET_DISABLE_DRM_VBLANK");
    if (disabled && std::strcmp(disabled, "1") == 0) {
        return -1;
    }
    for (int i = 0; i < 4; ++i) {
        char path[32];
        std::snprintf(path, sizeof(path), "/dev/dri/card%d", i);
        int fd = ::open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;

        drm_wait_vblank vbl{};
        vbl.request.type = _DRM_VBLANK_RELATIVE;
        vbl.request.sequence = 1;
        int rc = -1;
        do {
            rc = ::ioctl(fd, DRM_IOCTL_WAIT_VBLANK, &vbl);
        } while (rc < 0 && errno == EINTR);
        if (rc == 0) {
            if (out_card_name) *out_card_name = path;
            return fd;
        }
        ::close(fd);
    }
    return -1;
}

class LinuxDisplayVsyncSource final : public IVsyncSource {
public:
    explicit LinuxDisplayVsyncSource(SDL_Window* window) : window_(window) {
        uint32_t num = 60, den = 1;
        uint64_t disp = 0;
        query_window_refresh_rate(window, &num, &den, &disp);
        refresh_num_.store(num, std::memory_order_relaxed);
        refresh_den_.store(den, std::memory_order_relaxed);
        display_id_.store(disp, std::memory_order_relaxed);
    }

    ~LinuxDisplayVsyncSource() override { stop(); }

    VsyncSourceKind kind() const override { return VsyncSourceKind::HostDisplay; }

    std::string name() const override {
        std::lock_guard<std::mutex> lock(meta_mu_);
        return name_;
    }

    bool start() override {
        bool expected = false;
        if (!running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            return true;
        }

        std::string card;
        const int fd = open_working_drm_vblank_fd(&card);
        drm_fd_.store(fd, std::memory_order_release);
        if (fd >= 0) {
            {
                std::lock_guard<std::mutex> lock(meta_mu_);
                name_ = "linux-drm-vblank(" + card + ")";
            }
            worker_ = std::thread([this]() { drm_loop(); });
        } else {
            std::lock_guard<std::mutex> lock(meta_mu_);
            name_ = "linux-present-phaselock";
        }
        return true;
    }

    void stop() override {
        if (!running_.exchange(false, std::memory_order_acq_rel)) {
            return;
        }
        if (worker_.joinable()) {
            worker_.join();
        }
        const int fd = drm_fd_.exchange(-1, std::memory_order_acq_rel);
        if (fd >= 0) {
            ::close(fd);
        }
    }

    void on_window_changed(SDL_Window* window) override {
        window_ = window;
        uint32_t num = 60, den = 1;
        uint64_t disp = 0;
        query_window_refresh_rate(window, &num, &den, &disp);
        refresh_num_.store(num, std::memory_order_relaxed);
        refresh_den_.store(den, std::memory_order_relaxed);
        display_id_.store(disp, std::memory_order_relaxed);
        generation_.fetch_add(1, std::memory_order_relaxed);
    }

    void on_present_completed(int64_t present_done_ns,
                              uint32_t refresh_num,
                              uint32_t refresh_den) override {
        if (!running_.load(std::memory_order_acquire) ||
            drm_fd_.load(std::memory_order_acquire) >= 0 || present_done_ns <= 0) {
            return;
        }
        const uint32_t prev_num = refresh_num_.load(std::memory_order_relaxed);
        const uint32_t prev_den = refresh_den_.load(std::memory_order_relaxed);
        const bool rate_changed =
            (refresh_num > 0 && refresh_den > 0) && (refresh_num != prev_num || refresh_den != prev_den);
        if (rate_changed) {
            refresh_num_.store(refresh_num, std::memory_order_relaxed);
            refresh_den_.store(refresh_den, std::memory_order_relaxed);
            generation_.fetch_add(1, std::memory_order_relaxed);
        }
        const int64_t last_ns = last_present_phase_ns_.load(std::memory_order_relaxed);
        if (!rate_changed && last_ns > 0 && (present_done_ns - last_ns) < kMinPresentPhaseIntervalNs) {
            return;
        }
        last_present_phase_ns_.store(present_done_ns, std::memory_order_relaxed);

        DisplayTimingSample sample;
        sample.kind = TimingSampleKind::Presented;
        sample.timestamp_ns = present_done_ns;
        sample.refresh_num = refresh_num > 0 ? refresh_num : prev_num;
        sample.refresh_den = refresh_den > 0 ? refresh_den : prev_den;
        sample.display_id = display_id_.load(std::memory_order_relaxed);
        sample.generation = generation_.load(std::memory_order_relaxed);
        HostVsyncEngine::instance().signal_external_display_pulse(sample);
    }

private:
    void drm_loop() {
        int64_t last_pulse_ns = 0;
        int consecutive_errors = 0;
        while (running_.load(std::memory_order_acquire)) {
            const int fd = drm_fd_.load(std::memory_order_acquire);
            if (fd < 0) break;
            drm_wait_vblank vbl{};
            vbl.request.type = _DRM_VBLANK_RELATIVE;
            vbl.request.sequence = 1;
            const int rc = ::ioctl(fd, DRM_IOCTL_WAIT_VBLANK, &vbl);
            if (!running_.load(std::memory_order_acquire)) break;
            if (rc != 0) {
                if (errno == EINTR) continue;
                if (++consecutive_errors >= 5) {
                    // Display went to DPMS off or KMS dropped; fall back cleanly to present phase-lock.
                    const int old_fd = drm_fd_.exchange(-1, std::memory_order_acq_rel);
                    if (old_fd >= 0) ::close(old_fd);
                    std::lock_guard<std::mutex> lock(meta_mu_);
                    name_ = "linux-present-phaselock";
                    break;
                }
                continue;
            }
            consecutive_errors = 0;

            const int64_t now_mono = pal::host_monotonic_ns();
            int64_t ts_ns = static_cast<int64_t>(vbl.reply.tval_sec) * kNsPerSec +
                            static_cast<int64_t>(vbl.reply.tval_usec) * kNsPerUsec;
            // Guard against older drivers returning CLOCK_REALTIME instead of CLOCK_MONOTONIC.
            if (ts_ns <= 0 || std::llabs(now_mono - ts_ns) > 500'000'000LL) {
                ts_ns = now_mono;
            }
            if (last_pulse_ns > 0 && ts_ns <= last_pulse_ns) {
                continue;
            }
            last_pulse_ns = ts_ns;

            DisplayTimingSample sample;
            sample.kind = TimingSampleKind::Presented;
            sample.timestamp_ns = ts_ns;
            sample.refresh_num = refresh_num_.load(std::memory_order_relaxed);
            sample.refresh_den = refresh_den_.load(std::memory_order_relaxed);
            sample.display_id = display_id_.load(std::memory_order_relaxed);
            sample.generation = generation_.load(std::memory_order_relaxed);
            HostVsyncEngine::instance().signal_external_display_pulse(sample);
        }
    }

    SDL_Window* window_ = nullptr;
    std::atomic<int> drm_fd_{-1};
    std::atomic<bool> running_{false};
    std::atomic<uint32_t> refresh_num_{60};
    std::atomic<uint32_t> refresh_den_{1};
    std::atomic<uint64_t> display_id_{0};
    std::atomic<uint64_t> generation_{1};
    std::atomic<int64_t> last_present_phase_ns_{0};
    mutable std::mutex meta_mu_;
    std::string name_ = "linux-present-phaselock";
    std::thread worker_;
};

}  // namespace

std::unique_ptr<IVsyncSource> create_linux_display_vsync_source(SDL_Window* window) {
    return std::make_unique<LinuxDisplayVsyncSource>(window);
}

}  // namespace artlet::gfx

#endif  // defined(__linux__) && defined(ARTLET_ENABLE_SDL)
