#include "graphics/hardware_buffer.hpp"

#import <Metal/Metal.h>

namespace artlet::gfx::ahb {

// ANGLE's Metal backend can import a native texture without relying on
// EGL_KHR_gl_texture_2D_image. The EGLImage retains the texture.
void* create_metal_image(void* display, void* (*create)(void*, void*, uint32_t, void*, const int32_t*),
                         int width, int height, const void* pixels) {
    @autoreleasepool {
        static id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                      width:width
                                                                     height:height
                                                                  mipmapped:NO];
        desc.storageMode = MTLStorageModeShared;
        desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> texture = [device newTextureWithDescriptor:desc];
        if (!texture) return nullptr;
        if (pixels) {
            [texture replaceRegion:MTLRegionMake2D(0, 0, width, height) mipmapLevel:0
                         withBytes:pixels bytesPerRow:static_cast<NSUInteger>(width) * 4];
        }
        constexpr uint32_t kMetalTextureAngle = 0x34a7;
        return create(display, nullptr, kMetalTextureAngle, (__bridge void*)texture, nullptr);
    }
}

}  // namespace artlet::gfx::ahb
