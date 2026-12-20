#if defined(__APPLE__) && defined(ARTLET_ENABLE_SDL)

#include "graphics/host_vsync_source.hpp"

#include <SDL3/SDL.h>

#import <Cocoa/Cocoa.h>
#import <CoreVideo/CoreVideo.h>
#import <QuartzCore/QuartzCore.h>
#include <mach/mach_time.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <memory>

#include "platform/pal.hpp"

namespace {

int64_t calibrate_ca_media_to_monotonic_offset_ns() {
    int64_t best_span = INT64_MAX;
    int64_t best_offset = 0;
    for (int i = 0; i < 5; ++i) {
        const int64_t a = artlet::pal::host_monotonic_ns();
        const double media_s = CACurrentMediaTime();
        const int64_t b = artlet::pal::host_monotonic_ns();
        const int64_t span = b - a;
        if (span >= 0 && span < best_span) {
            best_span = span;
            const int64_t mid = a + (span / 2);
            const int64_t media_ns = static_cast<int64_t>(std::llround(media_s * 1e9));
            best_offset = mid - media_ns;
        }
    }
    return best_offset;
}

int64_t mach_ticks_to_ns(uint64_t ticks, const mach_timebase_info_data_t& tb) {
    if (tb.denom == 0) return 0;
    __extension__ using UInt128 = unsigned __int128;
    const UInt128 ns = (static_cast<UInt128>(ticks) * static_cast<UInt128>(tb.numer)) /
                       static_cast<UInt128>(tb.denom);
    return static_cast<int64_t>(ns);
}

int64_t calibrate_mach_to_monotonic_offset_ns(const mach_timebase_info_data_t& tb) {
    int64_t best_span = INT64_MAX;
    int64_t best_offset = 0;
    for (int i = 0; i < 5; ++i) {
        const int64_t a = artlet::pal::host_monotonic_ns();
        const uint64_t mt = mach_absolute_time();
        const int64_t b = artlet::pal::host_monotonic_ns();
        const int64_t span = b - a;
        if (span >= 0 && span < best_span) {
            best_span = span;
            const int64_t mid = a + (span / 2);
            best_offset = mid - mach_ticks_to_ns(mt, tb);
        }
    }
    return best_offset;
}

void rate_from_seconds(double duration_s, uint32_t* out_num, uint32_t* out_den) {
    if (!std::isfinite(duration_s) || duration_s <= 0.001 || duration_s >= 0.1) {
        *out_num = 60;
        *out_den = 1;
        return;
    }
    const double hz = 1.0 / duration_s;
    const double rounded = std::round(hz);
    if (std::abs(hz - rounded) < 0.05 && rounded >= 15.0 && rounded <= 360.0) {
        *out_num = static_cast<uint32_t>(rounded);
        *out_den = 1;
    } else {
        *out_num = static_cast<uint32_t>(std::llround(hz * 1000.0));
        *out_den = 1000;
    }
}

CGDirectDisplayID cg_display_id_for_sdl_window(SDL_Window* window) {
    if (!window) return kCGNullDirectDisplay;
    @autoreleasepool {
        SDL_PropertiesID props = SDL_GetWindowProperties(window);
        void* raw_nswin = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, nullptr);
        if (!raw_nswin) return kCGNullDirectDisplay;
        NSWindow* ns_window = (__bridge NSWindow*)raw_nswin;
        NSScreen* screen = [ns_window screen];
        if (!screen) return kCGNullDirectDisplay;
        NSDictionary* desc = [screen deviceDescription];
        NSNumber* num = desc[@"NSScreenNumber"];
        if (!num) return kCGNullDirectDisplay;
        return static_cast<CGDirectDisplayID>([num unsignedIntValue]);
    }
}

struct CvCallbackContext {
    std::atomic<bool> active{true};
    uint64_t display_id = 0;
    uint64_t generation = 0;
    mach_timebase_info_data_t timebase{1, 1};
    std::atomic<int64_t> clock_offset_ns{0};
    std::atomic<uint64_t> tick_count{0};
};

}  // namespace

@interface ArtletDisplayLinkTarget : NSObject
@property(nonatomic, assign) uint64_t displayId;
@property(nonatomic, assign) uint64_t generation;
@property(nonatomic, assign) int64_t clockOffsetNs;
@property(nonatomic, assign) uint64_t tickCount;
- (void)onDisplayLink:(CADisplayLink*)link;
@end

@implementation ArtletDisplayLinkTarget
- (void)onDisplayLink:(CADisplayLink*)link {
    if (!link) return;
    if ((self.tickCount++ % 300) == 0) {
        self.clockOffsetNs = calibrate_ca_media_to_monotonic_offset_ns();
    }
    const double target_s = link.targetTimestamp;
    const double dur_s = (link.targetTimestamp > link.timestamp)
                             ? (link.targetTimestamp - link.timestamp)
                             : link.duration;
    uint32_t num = 60;
    uint32_t den = 1;
    rate_from_seconds(dur_s, &num, &den);

    artlet::gfx::DisplayTimingSample sample;
    sample.timestamp_ns = static_cast<int64_t>(std::llround(target_s * 1e9)) + self.clockOffsetNs;
    sample.refresh_num = num;
    sample.refresh_den = den;
    sample.display_id = self.displayId;
    sample.generation = self.generation;
    sample.kind = artlet::gfx::TimingSampleKind::Predicted;
    artlet::gfx::HostVsyncEngine::instance().signal_external_display_pulse(sample);
}
@end

namespace artlet::gfx {

namespace {

class DarwinDisplayLinkSource final : public IVsyncSource {
public:
    explicit DarwinDisplayLinkSource(SDL_Window* window) : window_(window) {}

    ~DarwinDisplayLinkSource() override {
        stop();
    }

    VsyncSourceKind kind() const override { return VsyncSourceKind::HostDisplay; }

    std::string name() const override {
        if (@available(macOS 14.0, *)) {
            return "macos_nsview_displaylink";
        }
        return "macos_cvdisplaylink";
    }

    bool start() override {
        stop();
        if (!window_) return false;
        ++generation_;
        if (@available(macOS 14.0, *)) {
            return start_nsview_display_link();
        }
        return start_cv_display_link();
    }

    void stop() override {
        if (@available(macOS 14.0, *)) {
            if (ca_link_) {
                [ca_link_ invalidate];
                ca_link_ = nil;
            }
            ca_target_ = nil;
        }
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        if (cv_ctx_) {
            cv_ctx_->active.store(false, std::memory_order_release);
        }
        if (cv_link_) {
            const CVReturn stop_rc = CVDisplayLinkStop(cv_link_);
            CVDisplayLinkRelease(cv_link_);
            cv_link_ = nullptr;
            if (stop_rc == kCVReturnSuccess && cv_ctx_) {
                delete cv_ctx_;
                cv_ctx_ = nullptr;
            } else {
                // If stop failed, keep the tiny deactivated context alive rather than risking UAF.
                cv_ctx_ = nullptr;
            }
        } else if (cv_ctx_) {
            delete cv_ctx_;
            cv_ctx_ = nullptr;
        }
#pragma clang diagnostic pop
    }

    void on_window_changed(SDL_Window* window) override {
        window_ = window;
        start();
    }

private:
    bool start_nsview_display_link() {
        if (@available(macOS 14.0, *)) {
            @autoreleasepool {
                SDL_PropertiesID props = SDL_GetWindowProperties(window_);
                void* raw_nswin = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, nullptr);
                if (!raw_nswin) return false;
                NSWindow* ns_window = (__bridge NSWindow*)raw_nswin;
                NSView* content_view = [ns_window contentView];
                if (!content_view) return false;

                ArtletDisplayLinkTarget* target = [[ArtletDisplayLinkTarget alloc] init];
                target.displayId = static_cast<uint64_t>(SDL_GetDisplayForWindow(window_));
                target.generation = generation_;
                target.clockOffsetNs = calibrate_ca_media_to_monotonic_offset_ns();
                target.tickCount = 0;

                CADisplayLink* link = [content_view displayLinkWithTarget:target
                                                                 selector:@selector(onDisplayLink:)];
                if (!link) return false;
                [link addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSRunLoopCommonModes];
                ca_target_ = target;
                ca_link_ = link;
                return true;
            }
        }
        return false;
    }

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    static CVReturn cv_callback(CVDisplayLinkRef /*link*/,
                                const CVTimeStamp* /*in_now*/,
                                const CVTimeStamp* in_output_time,
                                CVOptionFlags /*flags_in*/,
                                CVOptionFlags* /*flags_out*/,
                                void* ctx_ptr) {
        auto* ctx = static_cast<CvCallbackContext*>(ctx_ptr);
        if (!ctx || !ctx->active.load(std::memory_order_acquire) || !in_output_time) {
            return kCVReturnSuccess;
        }
        if ((ctx->tick_count.fetch_add(1, std::memory_order_relaxed) % 300) == 0) {
            ctx->clock_offset_ns.store(
                calibrate_mach_to_monotonic_offset_ns(ctx->timebase), std::memory_order_relaxed);
        }
        const double dur_s = (in_output_time->videoTimeScale > 0)
                                 ? static_cast<double>(in_output_time->videoRefreshPeriod) /
                                       static_cast<double>(in_output_time->videoTimeScale)
                                 : (1.0 / 60.0);
        uint32_t num = 60;
        uint32_t den = 1;
        rate_from_seconds(dur_s, &num, &den);

        int64_t target_ns = 0;
        if ((in_output_time->flags & kCVTimeStampHostTimeValid) != 0 && in_output_time->hostTime > 0) {
            target_ns = mach_ticks_to_ns(in_output_time->hostTime, ctx->timebase) +
                        ctx->clock_offset_ns.load(std::memory_order_relaxed);
        } else {
            target_ns = pal::host_monotonic_ns() + static_cast<int64_t>(std::llround(dur_s * 1e9));
        }

        DisplayTimingSample sample;
        sample.timestamp_ns = target_ns;
        sample.refresh_num = num;
        sample.refresh_den = den;
        sample.display_id = ctx->display_id;
        sample.generation = ctx->generation;
        sample.kind = TimingSampleKind::Predicted;
        HostVsyncEngine::instance().signal_external_display_pulse(sample);
        return kCVReturnSuccess;
    }

    bool start_cv_display_link() {
        const CGDirectDisplayID cg_disp = cg_display_id_for_sdl_window(window_);
        CVReturn cr = kCVReturnError;
        if (cg_disp != kCGNullDirectDisplay) {
            cr = CVDisplayLinkCreateWithCGDisplay(cg_disp, &cv_link_);
        }
        if (cr != kCVReturnSuccess || !cv_link_) {
            cv_link_ = nullptr;
            cr = CVDisplayLinkCreateWithActiveCGDisplays(&cv_link_);
        }
        if (cr != kCVReturnSuccess || !cv_link_) {
            cv_link_ = nullptr;
            return false;
        }
        auto* ctx = new CvCallbackContext();
        ctx->display_id = cg_disp != kCGNullDirectDisplay
                              ? static_cast<uint64_t>(cg_disp)
                              : static_cast<uint64_t>(SDL_GetDisplayForWindow(window_));
        ctx->generation = generation_;
        mach_timebase_info(&ctx->timebase);
        ctx->clock_offset_ns.store(
            calibrate_mach_to_monotonic_offset_ns(ctx->timebase), std::memory_order_relaxed);
        cv_ctx_ = ctx;

        if (CVDisplayLinkSetOutputCallback(cv_link_, &DarwinDisplayLinkSource::cv_callback, ctx) !=
            kCVReturnSuccess) {
            CVDisplayLinkRelease(cv_link_);
            cv_link_ = nullptr;
            delete cv_ctx_;
            cv_ctx_ = nullptr;
            return false;
        }
        if (CVDisplayLinkStart(cv_link_) != kCVReturnSuccess) {
            CVDisplayLinkRelease(cv_link_);
            cv_link_ = nullptr;
            delete cv_ctx_;
            cv_ctx_ = nullptr;
            return false;
        }
        return true;
    }
#pragma clang diagnostic pop

    SDL_Window* window_ = nullptr;
    uint64_t generation_ = 0;
    CADisplayLink* ca_link_ = nil;
    ArtletDisplayLinkTarget* ca_target_ = nil;
    CVDisplayLinkRef cv_link_ = nullptr;
    CvCallbackContext* cv_ctx_ = nullptr;
};

}  // namespace

std::unique_ptr<IVsyncSource> create_darwin_display_link_source(SDL_Window* window) {
    return std::make_unique<DarwinDisplayLinkSource>(window);
}

}  // namespace artlet::gfx

#endif  // defined(__APPLE__) && defined(ARTLET_ENABLE_SDL)
