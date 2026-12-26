#import <Cocoa/Cocoa.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include "graphics/frame_telemetry.hpp"
#include "graphics/metal_presenter.hpp"
#include "graphics/resize_transition.hpp"
#include "platform/pal.hpp"

namespace artlet::gfx {
namespace {

struct BlurUniforms {
    float step_x;
    float step_y;
    float pad0;
    float pad1;
};

struct FrostUniforms {
    float u0;
    float v0;
    float u1;
    float v1;
    float blur_alpha;
    float out_alpha;
    float pad0;
    float pad1;
};

struct AlphaUniforms {
    float alpha;
    float pad0;
    float pad1;
    float pad2;
};

// Fullscreen triangle shaders for normal Metal presentation plus GPU-native
// multi-pass Gaussian blur and luminance-adaptive frosted-glass resize transitions.
constexpr char kShader[] = R"(
#include <metal_stdlib>
using namespace metal;

struct Vertex {
    float4 position [[position]];
    float2 uv;
};

struct BlurUniforms {
    float2 step_uv;
    float2 pad;
};

struct FrostUniforms {
    float4 uv_rect;
    float blur_alpha;
    float out_alpha;
    float2 pad;
};

struct AlphaUniforms {
    float alpha;
    float3 pad;
};

vertex Vertex vertices(uint n [[vertex_id]]) {
    float2 uv = float2((n << 1) & 2, n & 2);
    return {float4(uv * float2(2, -2) + float2(-1, 1), 0, 1), uv};
}

fragment float4 image(Vertex in [[stage_in]], texture2d<float> tex [[texture(0)]]) {
    constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::linear);
    return tex.sample(s, in.uv);
}

fragment float4 image_alpha(Vertex in [[stage_in]],
                            texture2d<float> tex [[texture(0)]],
                            constant AlphaUniforms& u [[buffer(0)]]) {
    constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::linear);
    float4 c = tex.sample(s, in.uv);
    return float4(c.rgb * u.alpha, c.a * u.alpha);
}

fragment float4 blur_pass(Vertex in [[stage_in]],
                          texture2d<float> tex [[texture(0)]],
                          constant BlurUniforms& u [[buffer(0)]]) {
    constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::linear);
    constexpr float w[5] = {0.22702703f, 0.19459459f, 0.12162162f, 0.05405405f, 0.01621622f};
    float3 acc = tex.sample(s, in.uv).rgb * w[0];
    for (int i = 1; i < 5; ++i) {
        float2 d = u.step_uv * float(i);
        acc += (tex.sample(s, in.uv + d).rgb + tex.sample(s, in.uv - d).rgb) * w[i];
    }
    return float4(acc, 1.0f);
}

fragment float4 frosted_overlay(Vertex in [[stage_in]],
                                texture2d<float> blur_tex [[texture(0)]],
                                constant FrostUniforms& u [[buffer(0)]]) {
    constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::linear);
    float2 uv = mix(u.uv_rect.xy, u.uv_rect.zw, in.uv);
    float3 base = blur_tex.sample(s, uv).rgb;

    // Estimate page luminance directly from 4 quadrant samples of the already-blurred snapshot
    // (zero CPU readback), adapting smoothly between dark and light frosted glass.
    float3 q = (blur_tex.sample(s, float2(0.25f, 0.25f)).rgb +
                blur_tex.sample(s, float2(0.75f, 0.25f)).rgb +
                blur_tex.sample(s, float2(0.25f, 0.75f)).rgb +
                blur_tex.sample(s, float2(0.75f, 0.75f)).rgb) * 0.25f;
    float luma = dot(q, float3(0.2126f, 0.7152f, 0.0722f));
    float light_t = smoothstep(0.35f, 0.65f, luma);

    float3 dark_veil = float3(14.0f / 255.0f, 18.0f / 255.0f, 26.0f / 255.0f);
    float3 light_veil = float3(248.0f / 255.0f, 250.0f / 255.0f, 252.0f / 255.0f);
    float3 veil_rgb = mix(dark_veil, light_veil, light_t);
    float veil_alpha = mix(0.22f, 0.14f, light_t) * clamp(u.blur_alpha, 0.0f, 1.0f);

    float3 rgb = mix(base, veil_rgb, veil_alpha);
    float a = clamp(u.out_alpha, 0.0f, 1.0f);
    return float4(rgb * a, a);
}
)";

id<MTLRenderPipelineState> make_pipeline(id<MTLDevice> device,
                                         id<MTLLibrary> library,
                                         NSString* frag_name,
                                         MTLPixelFormat format,
                                         bool blend,
                                         NSError** error) {
    auto desc = [MTLRenderPipelineDescriptor new];
    desc.vertexFunction = [library newFunctionWithName:@"vertices"];
    desc.fragmentFunction = [library newFunctionWithName:frag_name];
    auto color = desc.colorAttachments[0];
    color.pixelFormat = format;
    if (blend) {
        color.blendingEnabled = YES;
        color.sourceRGBBlendFactor = MTLBlendFactorOne;
        color.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        color.sourceAlphaBlendFactor = MTLBlendFactorOne;
        color.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    } else {
        color.blendingEnabled = NO;
    }
    return [device newRenderPipelineStateWithDescriptor:desc error:error];
}

class Presenter final : public MetalPresenter {
public:
    SDL_Renderer* renderer = nullptr;
    CAMetalLayer* layer = nil;
    id<MTLCommandQueue> queue = nil;
    id<MTLRenderPipelineState> pipeline = nil;
    id<MTLRenderPipelineState> opaque_pipeline = nil;
    id<MTLRenderPipelineState> alpha_pipeline = nil;
    id<MTLRenderPipelineState> blur_pipeline = nil;
    id<MTLRenderPipelineState> frost_pipeline = nil;

    id<MTLTexture> snapshot_sharp_tex = nil;
    id<MTLTexture> blur_tex_a = nil;
    id<MTLTexture> blur_tex_b = nil;
    uint32_t snapshot_src_w = 0;
    uint32_t snapshot_src_h = 0;
    uint32_t blur_w = 0;
    uint32_t blur_h = 0;

    id<MTLTexture> overlay_ring[3] = {nil, nil, nil};
    id<MTLTexture> overlay_tex = nil;
    uint32_t overlay_slot = 0;
    uint32_t overlay_w = 0;
    uint32_t overlay_h = 0;
    uint64_t overlay_revision = 0;

    void set_overlay(const DebugOverlayBitmap& overlay) override {
        @autoreleasepool {
            if (!overlay.valid()) {
                overlay_tex = nil;
                overlay_w = 0;
                overlay_h = 0;
                overlay_revision = 0;
                return;
            }
            if (overlay.revision == overlay_revision && overlay_tex &&
                overlay_w == overlay.width && overlay_h == overlay.height) {
                return;
            }
            overlay_slot = (overlay_slot + 1u) % 3u;
            id<MTLTexture> slot_tex = overlay_ring[overlay_slot];
            if (!slot_tex || slot_tex.width != overlay.width || slot_tex.height != overlay.height) {
                auto td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                             width:overlay.width
                                                                            height:overlay.height
                                                                         mipmapped:NO];
                td.storageMode = MTLStorageModeShared;
                td.usage = MTLTextureUsageShaderRead;
                slot_tex = [layer.device newTextureWithDescriptor:td];
                overlay_ring[overlay_slot] = slot_tex;
            }
            if (!slot_tex) return;
            [slot_tex replaceRegion:MTLRegionMake2D(0, 0, overlay.width, overlay.height)
                        mipmapLevel:0
                          withBytes:overlay.rgba
                        bytesPerRow:overlay.width * 4u];
            overlay_tex = slot_tex;
            overlay_w = overlay.width;
            overlay_h = overlay.height;
            overlay_revision = overlay.revision;
        }
    }

    void encode_overlay(id<MTLRenderCommandEncoder> encoder, uint32_t dw, uint32_t dh) {
        if (!overlay_tex || overlay_w == 0 || overlay_h == 0 || dw == 0 || dh == 0) return;
        const double margin = std::clamp(std::floor(std::min(dw, dh) / 48.0), 8.0, 20.0);
        const double max_w = std::max(1.0, static_cast<double>(dw) - 2.0 * margin);
        const double max_h = std::max(1.0, static_cast<double>(dh) - 2.0 * margin);
        double draw_w = static_cast<double>(overlay_w);
        double draw_h = static_cast<double>(overlay_h);
        if (draw_w > max_w || draw_h > max_h) {
            const double fit = std::min(max_w / draw_w, max_h / draw_h);
            draw_w = std::max(1.0, std::floor(draw_w * fit));
            draw_h = std::max(1.0, std::floor(draw_h * fit));
        }
        const MTLViewport vp = {margin, margin, draw_w, draw_h, 0, 1};
        [encoder setViewport:vp];
        [encoder setRenderPipelineState:pipeline];
        [encoder setFragmentTexture:overlay_tex atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }

    id<CAMetalDrawable> next_drawable() {
        auto& telemetry = FrameTelemetry::instance();
        if (!telemetry.enabled()) return [layer nextDrawable];
        const auto start = pal::host_monotonic_ns();
        id<CAMetalDrawable> drawable = [layer nextDrawable];
        telemetry.trace_gap("nextDrawable", start, pal::host_monotonic_ns());
        return drawable;
    }

    bool finalize_and_capture(id<MTLCommandBuffer> commands,
                              id<CAMetalDrawable> drawable,
                              const std::shared_ptr<const MetalFrame>& lease,
                              SDL_Surface** capture) {
        id<MTLBuffer> buffer = nil;
        const auto width = drawable.texture.width;
        const auto height = drawable.texture.height;
        const auto stride = (width * 4 + 255) & ~NSUInteger(255);
        if (capture) {
            if (layer.framebufferOnly) return false;
            buffer = [layer.device newBufferWithLength:stride * height
                                               options:MTLResourceStorageModeShared];
            auto blit = [commands blitCommandEncoder];
            if (!buffer || !blit) return false;
            [blit copyFromTexture:drawable.texture
                         sourceSlice:0
                         sourceLevel:0
                        sourceOrigin:MTLOriginMake(0, 0, 0)
                          sourceSize:MTLSizeMake(width, height, 1)
                            toBuffer:buffer
                   destinationOffset:0
              destinationBytesPerRow:stride
            destinationBytesPerImage:stride * height];
            [blit endEncoding];
        }

        // Metal retains the texture, but our producer also needs the IOSurface
        // use count to stay elevated until this queue has finished sampling it.
        auto retained_lease = lease;
        [commands addCompletedHandler:^(id<MTLCommandBuffer> done) {
            (void)retained_lease;
            if (done.status == MTLCommandBufferStatusError) {
                SDL_LogError(SDL_LOG_CATEGORY_RENDER, "Metal presentation failed: %s",
                             done.error.localizedDescription.UTF8String);
            }
        }];
        [commands presentDrawable:drawable];
        [commands commit];
        if (capture) {
            [commands waitUntilCompleted];
            if (commands.status != MTLCommandBufferStatusCompleted) return false;
            SDL_Surface* surface = SDL_CreateSurface(static_cast<int>(width),
                                                     static_cast<int>(height),
                                                     SDL_PIXELFORMAT_BGRA32);
            if (surface) {
                for (size_t row = 0; row < height; ++row) {
                    std::memcpy(static_cast<uint8_t*>(surface->pixels) + row * surface->pitch,
                                static_cast<uint8_t*>(buffer.contents) + row * stride, width * 4);
                }
            }
            *capture = surface;
        }
        return true;
    }

    bool present(const std::shared_ptr<const MetalFrame>& frame, SDL_Surface** capture) override {
        @autoreleasepool {
            id<MTLTexture> source = (__bridge id<MTLTexture>)frame->texture();
            SDL_FRect area{};
            if (!source || source.device != layer.device ||
                !SDL_GetRenderLogicalPresentationRect(renderer, &area) || area.w <= 0 || area.h <= 0) {
                return false;
            }
            id<CAMetalDrawable> drawable = next_drawable();
            if (!drawable) return false;
            id<MTLCommandBuffer> commands = [queue commandBuffer];
            if (!commands) return false;
            if (frame->ready()) {
                [commands encodeWaitForEvent:(__bridge id<MTLSharedEvent>)frame->ready() value:1];
            }
            auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
            auto color = pass.colorAttachments[0];
            color.texture = drawable.texture;
            color.loadAction = MTLLoadActionClear;
            color.storeAction = MTLStoreActionStore;
            color.clearColor = MTLClearColorMake(12.0 / 255, 16.0 / 255, 24.0 / 255, 1);
            auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
            if (!encoder) return false;
            const MTLViewport viewport = {area.x, area.y, area.w, area.h, 0, 1};
            [encoder setViewport:viewport];
            [encoder setRenderPipelineState:pipeline];
            [encoder setFragmentTexture:source atIndex:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            encode_overlay(encoder,
                           static_cast<uint32_t>(drawable.texture.width),
                           static_cast<uint32_t>(drawable.texture.height));
            [encoder endEncoding];

            return finalize_and_capture(commands, drawable, frame, capture);
        }
    }

    bool capture_resize_snapshot(const std::shared_ptr<const MetalFrame>& frame,
                                 uint32_t* out_src_w,
                                 uint32_t* out_src_h,
                                 uint32_t* out_blur_w,
                                 uint32_t* out_blur_h) override {
        @autoreleasepool {
            if (!frame || !blur_pipeline || !opaque_pipeline || !frost_pipeline) return false;
            id<MTLTexture> source = (__bridge id<MTLTexture>)frame->texture();
            if (!source || source.device != layer.device || source.width == 0 || source.height == 0) {
                return false;
            }

            const uint32_t sw = static_cast<uint32_t>(source.width);
            const uint32_t sh = static_cast<uint32_t>(source.height);
            constexpr uint32_t kMaxBlurDim = 192;
            uint32_t bw = sw;
            uint32_t bh = sh;
            if (sw >= sh && sw > kMaxBlurDim) {
                bw = kMaxBlurDim;
                bh = std::max(16u, static_cast<uint32_t>(std::lround(
                    static_cast<double>(sh) * kMaxBlurDim / static_cast<double>(sw))));
            } else if (sh > sw && sh > kMaxBlurDim) {
                bh = kMaxBlurDim;
                bw = std::max(16u, static_cast<uint32_t>(std::lround(
                    static_cast<double>(sw) * kMaxBlurDim / static_cast<double>(sh))));
            }

            auto make_tex = [&](uint32_t w, uint32_t h, MTLTextureUsage usage) -> id<MTLTexture> {
                auto td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                             width:w
                                                                            height:h
                                                                         mipmapped:NO];
                td.storageMode = MTLStorageModePrivate;
                td.usage = usage;
                return [layer.device newTextureWithDescriptor:td];
            };

            if (!snapshot_sharp_tex || snapshot_sharp_tex.width != sw || snapshot_sharp_tex.height != sh) {
                snapshot_sharp_tex = make_tex(sw, sh, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            }
            if (!blur_tex_a || blur_tex_a.width != bw || blur_tex_a.height != bh) {
                blur_tex_a = make_tex(bw, bh, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
                blur_tex_b = make_tex(bw, bh, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            }
            if (!snapshot_sharp_tex || !blur_tex_a || !blur_tex_b) {
                clear_resize_snapshot();
                return false;
            }

            id<MTLCommandBuffer> commands = [queue commandBuffer];
            if (!commands) return false;
            if (frame->ready()) {
                [commands encodeWaitForEvent:(__bridge id<MTLSharedEvent>)frame->ready() value:1];
            }

            // 1. Copy sharp pre-resize frame on GPU (zero CPU readback).
            if (source.pixelFormat == snapshot_sharp_tex.pixelFormat) {
                auto blit = [commands blitCommandEncoder];
                if (!blit) return false;
                [blit copyFromTexture:source
                          sourceSlice:0
                          sourceLevel:0
                         sourceOrigin:MTLOriginMake(0, 0, 0)
                           sourceSize:MTLSizeMake(sw, sh, 1)
                            toTexture:snapshot_sharp_tex
                     destinationSlice:0
                     destinationLevel:0
                    destinationOrigin:MTLOriginMake(0, 0, 0)];
                [blit endEncoding];
            } else {
                auto sharp_pass = [MTLRenderPassDescriptor renderPassDescriptor];
                sharp_pass.colorAttachments[0].texture = snapshot_sharp_tex;
                sharp_pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
                sharp_pass.colorAttachments[0].storeAction = MTLStoreActionStore;
                auto enc = [commands renderCommandEncoderWithDescriptor:sharp_pass];
                if (!enc) return false;
                [enc setViewport:MTLViewport{0, 0, static_cast<double>(sw), static_cast<double>(sh), 0, 1}];
                [enc setRenderPipelineState:opaque_pipeline];
                [enc setFragmentTexture:source atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding];
            }

            // 2. Downsample source -> blur_tex_a.
            {
                auto ds_pass = [MTLRenderPassDescriptor renderPassDescriptor];
                ds_pass.colorAttachments[0].texture = blur_tex_a;
                ds_pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
                ds_pass.colorAttachments[0].storeAction = MTLStoreActionStore;
                auto enc = [commands renderCommandEncoderWithDescriptor:ds_pass];
                if (!enc) return false;
                [enc setViewport:MTLViewport{0, 0, static_cast<double>(bw), static_cast<double>(bh), 0, 1}];
                [enc setRenderPipelineState:opaque_pipeline];
                [enc setFragmentTexture:source atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding];
            }

            // 3. Two-scale separable 9-tap Gaussian blur (H + V passes at 1.0x and 1.75x texel stride)
            // matching iOS/Android frosted-glass softness while preserving layout silhouettes.
            const float inv_w = 1.0f / static_cast<float>(bw);
            const float inv_h = 1.0f / static_cast<float>(bh);
            const float scales[2] = {1.0f, 1.75f};
            for (float scale : scales) {
                // Horizontal: blur_tex_a -> blur_tex_b
                {
                    auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
                    pass.colorAttachments[0].texture = blur_tex_b;
                    pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
                    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
                    auto enc = [commands renderCommandEncoderWithDescriptor:pass];
                    if (!enc) return false;
                    [enc setViewport:MTLViewport{0, 0, static_cast<double>(bw), static_cast<double>(bh), 0, 1}];
                    [enc setRenderPipelineState:blur_pipeline];
                    [enc setFragmentTexture:blur_tex_a atIndex:0];
                    BlurUniforms u{inv_w * scale, 0.0f, 0.0f, 0.0f};
                    [enc setFragmentBytes:&u length:sizeof(u) atIndex:0];
                    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                    [enc endEncoding];
                }
                // Vertical: blur_tex_b -> blur_tex_a
                {
                    auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
                    pass.colorAttachments[0].texture = blur_tex_a;
                    pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
                    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
                    auto enc = [commands renderCommandEncoderWithDescriptor:pass];
                    if (!enc) return false;
                    [enc setViewport:MTLViewport{0, 0, static_cast<double>(bw), static_cast<double>(bh), 0, 1}];
                    [enc setRenderPipelineState:blur_pipeline];
                    [enc setFragmentTexture:blur_tex_b atIndex:0];
                    BlurUniforms u{0.0f, inv_h * scale, 0.0f, 0.0f};
                    [enc setFragmentBytes:&u length:sizeof(u) atIndex:0];
                    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                    [enc endEncoding];
                }
            }

            auto retained_lease = frame;
            [commands addCompletedHandler:^(id<MTLCommandBuffer> done) {
                (void)retained_lease;
                if (done.status == MTLCommandBufferStatusError) {
                    SDL_LogError(SDL_LOG_CATEGORY_RENDER, "Metal resize blur snapshot failed: %s",
                                 done.error.localizedDescription.UTF8String);
                }
            }];
            [commands commit];

            snapshot_src_w = sw;
            snapshot_src_h = sh;
            blur_w = bw;
            blur_h = bh;
            if (out_src_w) *out_src_w = sw;
            if (out_src_h) *out_src_h = sh;
            if (out_blur_w) *out_blur_w = bw;
            if (out_blur_h) *out_blur_h = bh;
            return true;
        }
    }

    bool has_resize_snapshot() const override {
        return blur_tex_a != nil && blur_w > 0 && blur_h > 0;
    }

    void clear_resize_snapshot() override {
        snapshot_sharp_tex = nil;
        blur_tex_a = nil;
        blur_tex_b = nil;
        snapshot_src_w = 0;
        snapshot_src_h = 0;
        blur_w = 0;
        blur_h = 0;
    }

    bool present_transition(const std::shared_ptr<const MetalFrame>& live_frame,
                            const MetalTransitionParams& params,
                            SDL_Surface** capture) override {
        @autoreleasepool {
            if (!has_resize_snapshot() || !frost_pipeline) return false;
            id<CAMetalDrawable> drawable = next_drawable();
            if (!drawable) return false;
            const uint32_t dw = static_cast<uint32_t>(drawable.texture.width);
            const uint32_t dh = static_cast<uint32_t>(drawable.texture.height);
            if (dw == 0 || dh == 0) return false;

            id<MTLTexture> live_tex = nil;
            std::shared_ptr<const MetalFrame> lease;
            if (params.show_new_frame && live_frame) {
                live_tex = (__bridge id<MTLTexture>)live_frame->texture();
                if (live_tex && live_tex.device == layer.device) {
                    lease = live_frame;
                } else {
                    live_tex = nil;
                }
            }

            id<MTLCommandBuffer> commands = [queue commandBuffer];
            if (!commands) return false;
            if (lease && lease->ready()) {
                [commands encodeWaitForEvent:(__bridge id<MTLSharedEvent>)lease->ready() value:1];
            }

            auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
            auto color = pass.colorAttachments[0];
            color.texture = drawable.texture;
            color.loadAction = MTLLoadActionClear;
            color.storeAction = MTLStoreActionStore;
            color.clearColor = MTLClearColorMake(12.0 / 255, 16.0 / 255, 24.0 / 255, 1);
            auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
            if (!encoder) return false;

            const MTLViewport full_vp = {0, 0, static_cast<double>(dw), static_cast<double>(dh), 0, 1};
            const CoverUvRect uv = compute_cover_uv_rect(blur_w, blur_h, dw, dh);

            if (!params.show_new_frame) {
                // Blurring phase: opaque full-window frosted cover eliminates letterbox bars
                // immediately, while the sharp pre-resize snapshot smoothly dissolves out.
                [encoder setViewport:full_vp];
                [encoder setRenderPipelineState:frost_pipeline];
                [encoder setFragmentTexture:blur_tex_a atIndex:0];
                FrostUniforms fu{uv.u0, uv.v0, uv.u1, uv.v1, params.blur_alpha, 1.0f, 0.0f, 0.0f};
                [encoder setFragmentBytes:&fu length:sizeof(fu) atIndex:0];
                [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];

                if (params.sharp_alpha > 0.005f && snapshot_sharp_tex && alpha_pipeline) {
                    const CoverRectF fit = compute_fit_dst_rect(snapshot_src_w, snapshot_src_h, dw, dh);
                    if (fit.w > 0.0f && fit.h > 0.0f) {
                        [encoder setViewport:MTLViewport{fit.x, fit.y, fit.w, fit.h, 0, 1}];
                        [encoder setRenderPipelineState:alpha_pipeline];
                        [encoder setFragmentTexture:snapshot_sharp_tex atIndex:0];
                        AlphaUniforms au{params.sharp_alpha, 0.0f, 0.0f, 0.0f};
                        [encoder setFragmentBytes:&au length:sizeof(au) atIndex:0];
                        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                    }
                }
            } else {
                // Revealing phase: fill full window with frosted cover first so slight aspect
                // drift during reveal never exposes dark letterbox margins, then draw the crisp
                // relaid-out frame and fade the top frosted cover out.
                [encoder setViewport:full_vp];
                [encoder setRenderPipelineState:frost_pipeline];
                [encoder setFragmentTexture:blur_tex_a atIndex:0];
                FrostUniforms bg_fu{uv.u0, uv.v0, uv.u1, uv.v1, 1.0f, 1.0f, 0.0f, 0.0f};
                [encoder setFragmentBytes:&bg_fu length:sizeof(bg_fu) atIndex:0];
                [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];

                if (live_tex) {
                    const CoverRectF fit = compute_fit_dst_rect(
                        static_cast<uint32_t>(live_tex.width),
                        static_cast<uint32_t>(live_tex.height), dw, dh);
                    if (fit.w > 0.0f && fit.h > 0.0f) {
                        [encoder setViewport:MTLViewport{fit.x, fit.y, fit.w, fit.h, 0, 1}];
                        [encoder setRenderPipelineState:pipeline];
                        [encoder setFragmentTexture:live_tex atIndex:0];
                        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                    }
                }
                if (params.blur_alpha > 0.005f) {
                    [encoder setViewport:full_vp];
                    [encoder setRenderPipelineState:frost_pipeline];
                    [encoder setFragmentTexture:blur_tex_a atIndex:0];
                    FrostUniforms fu{uv.u0, uv.v0, uv.u1, uv.v1, params.blur_alpha, params.blur_alpha, 0.0f, 0.0f};
                    [encoder setFragmentBytes:&fu length:sizeof(fu) atIndex:0];
                    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                }
            }

            encode_overlay(encoder, dw, dh);
            [encoder endEncoding];
            return finalize_and_capture(commands, drawable, lease, capture);
        }
    }
};

}  // namespace

std::unique_ptr<MetalPresenter> MetalPresenter::create(SDL_Renderer* renderer) {
    @autoreleasepool {
        CAMetalLayer* layer = (__bridge CAMetalLayer*)SDL_GetRenderMetalLayer(renderer);
        if (!layer || layer.pixelFormat != MTLPixelFormatBGRA8Unorm) return nullptr;
        auto p = std::make_unique<Presenter>();
        p->renderer = renderer;
        p->layer = layer;
        p->queue = [layer.device newCommandQueue];
        NSError* error = nil;
        auto library = [layer.device newLibraryWithSource:[NSString stringWithUTF8String:kShader]
                                                   options:nil error:&error];
        if (library && p->queue) {
            p->pipeline = make_pipeline(layer.device, library, @"image", layer.pixelFormat, true, &error);
            p->opaque_pipeline = make_pipeline(layer.device, library, @"image", layer.pixelFormat, false, &error);
            p->alpha_pipeline = make_pipeline(layer.device, library, @"image_alpha", layer.pixelFormat, true, &error);
            p->blur_pipeline = make_pipeline(layer.device, library, @"blur_pass", layer.pixelFormat, false, &error);
            p->frost_pipeline = make_pipeline(layer.device, library, @"frosted_overlay", layer.pixelFormat, true, &error);
        }
        if (!p->pipeline) {
            SDL_LogWarn(SDL_LOG_CATEGORY_RENDER, "Metal initialization failed: %s",
                        error ? error.localizedDescription.UTF8String : "command queue unavailable");
            return nullptr;
        }
        return p;
    }
}

void set_macos_app_icon(uint32_t width, uint32_t height, const uint8_t* rgba) {
    if (!rgba || width == 0 || height == 0 || width > 1024u || height > 1024u) return;
    @autoreleasepool {
        if (!NSApp || !NSThread.isMainThread) return;
        NSBitmapImageRep* rep = [[NSBitmapImageRep alloc]
            initWithBitmapDataPlanes:NULL
                          pixelsWide:static_cast<NSInteger>(width)
                          pixelsHigh:static_cast<NSInteger>(height)
                       bitsPerSample:8
                     samplesPerPixel:4
                            hasAlpha:YES
                            isPlanar:NO
                      colorSpaceName:NSCalibratedRGBColorSpace
                        bitmapFormat:0
                         bytesPerRow:static_cast<NSInteger>(width * 4u)
                        bitsPerPixel:32];
        if (!rep || !rep.bitmapData) return;
        uint8_t* dst = rep.bitmapData;
        const size_t pixels = static_cast<size_t>(width) * static_cast<size_t>(height);
        for (size_t i = 0; i < pixels; ++i) {
            const uint32_t a = rgba[i * 4 + 3];
            dst[i * 4 + 0] = static_cast<uint8_t>((rgba[i * 4 + 0] * a + 127u) / 255u);
            dst[i * 4 + 1] = static_cast<uint8_t>((rgba[i * 4 + 1] * a + 127u) / 255u);
            dst[i * 4 + 2] = static_cast<uint8_t>((rgba[i * 4 + 2] * a + 127u) / 255u);
            dst[i * 4 + 3] = static_cast<uint8_t>(a);
        }
        NSBitmapImageRep* srgb =
            [rep bitmapImageRepByRetaggingWithColorSpace:NSColorSpace.sRGBColorSpace];
        NSBitmapImageRep* final_rep = srgb ? srgb : rep;
        NSImage* image = [[NSImage alloc] initWithSize:NSMakeSize(width * 0.5, height * 0.5)];
        [image addRepresentation:final_rep];
        [NSApp setApplicationIconImage:image];
    }
}

}  // namespace artlet::gfx
