#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>

#include <cstring>
#include "graphics/shared_frame.hpp"

namespace artlet::gfx {

MetalFrame::MetalFrame(void* texture, void* ready) : texture_(texture), ready_(ready) {
    CFRetain(texture_);
    if (ready_) CFRetain(ready_);
    IOSurfaceIncrementUseCount([(__bridge id<MTLTexture>)texture_ iosurface]);
}

MetalFrame::~MetalFrame() {
    IOSurfaceDecrementUseCount([(__bridge id<MTLTexture>)texture_ iosurface]);
    if (ready_) CFRelease(ready_);
    CFRelease(texture_);
}

uint32_t MetalFrame::width() const { return [(__bridge id<MTLTexture>)texture_ width]; }
uint32_t MetalFrame::height() const { return [(__bridge id<MTLTexture>)texture_ height]; }

bool MetalFrame::wait_until_ready(const std::atomic_bool* cancel) const {
    if (!ready_) return true;
    id<MTLSharedEvent> event = (__bridge id<MTLSharedEvent>)ready_;
    if (cancel) {
        // Only the diagnostic worker needs cancellable waits. Keep snapshots
        // independent of a cancelled sample and its shutdown deadline.
        for (int remaining = 5000; remaining > 0 && !cancel->load(); remaining -= 10) {
            if ([event waitUntilSignaledValue:1 timeoutMS:10]) return true;
        }
        return false;
    }
    return [event waitUntilSignaledValue:1 timeoutMS:5000];
}

const uint8_t* MetalFrame::pixels() const {
    // Only inspection, stable-idle checks or a non-Metal SDL driver need
    // a contiguous CPU image. The presentation path never calls this.
    std::call_once(read_once_, [this] {
        @autoreleasepool {
            if (!wait_until_ready()) return;
            IOSurfaceRef surface = [(__bridge id<MTLTexture>)texture_ iosurface];
            const size_t row = size_t(width()) * 4;
            const size_t stride = IOSurfaceGetBytesPerRow(surface);
            const auto rows = height();
            if (stride < row || IOSurfaceLock(surface, kIOSurfaceLockReadOnly, nullptr) != 0) return;
            const uint8_t* src = static_cast<const uint8_t*>(IOSurfaceGetBaseAddress(surface));
            if (src) {
                snapshot_.resize(row * rows);
                for (uint32_t y = 0; y < rows; ++y) {
                    std::memcpy(snapshot_.data() + y * row, src + y * stride, row);
                }
            }
            IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, nullptr);
        }
    });
    return snapshot_.empty() ? nullptr : snapshot_.data();
}
}  // namespace artlet::gfx
