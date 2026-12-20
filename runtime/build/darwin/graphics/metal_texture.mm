#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>

#include "include/MetalTarget.h"

namespace android::uirenderer::artlet {
void* createMetalTexture(int width, int height) {
    @autoreleasepool {
        const size_t row = IOSurfaceAlignProperty(kIOSurfaceBytesPerRow, size_t(width) * 4);
        IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)@{
            (id)kIOSurfaceWidth: @(width), (id)kIOSurfaceHeight: @(height),
            (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfaceBytesPerRow: @(row),
            (id)kIOSurfacePixelFormat: @(0x52474241u)  // RGBA
        });
        if (!surface) return nullptr;
        auto descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                              width:width height:height mipmapped:NO];
        descriptor.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead |
                           MTLTextureUsagePixelFormatView;
        descriptor.storageMode = MTLStorageModeShared;
        id<MTLTexture> texture = [MTLCreateSystemDefaultDevice() newTextureWithDescriptor:descriptor
                                                                         iosurface:surface plane:0];
        CFRelease(surface);
        return (__bridge_retained void*)texture;
    }
}

bool metalTextureBusy(void* texture) {
    return IOSurfaceIsInUse([(__bridge id<MTLTexture>)texture iosurface]);
}

void releaseMetalObject(void* object) {
    if (object) CFRelease(object);
}
}  // namespace android::uirenderer::artlet
