#pragma once

#include <cstdint>
#include <vector>

namespace artlet::gfx {

struct SomDrawBox {
    int32_t ref = 0;
    int32_t left = 0;
    int32_t top = 0;
    int32_t right = 0;
    int32_t bottom = 0;
};

// Compute downscaled dimensions respecting optional `scale` (0.1..1.0) and `max_dim` (longest edge).
// Never upscales beyond (src_w, src_h).
void compute_scaled_dimensions(uint32_t src_w,
                               uint32_t src_h,
                               uint32_t max_dim,
                               double scale,
                               uint32_t* out_w,
                               uint32_t* out_h);

// High-quality area-averaging RGBA8888 downscaler (also handles 1:1 copy cleanly).
bool downscale_rgba_area(const uint8_t* src,
                         uint32_t src_w,
                         uint32_t src_h,
                         uint32_t src_stride,
                         uint32_t dst_w,
                         uint32_t dst_h,
                         std::vector<uint8_t>* out_rgba);

// Draw crisp Set-of-Mark bounding boxes and numbered badges onto an RGBA8888 image.
// Box coordinates are specified in (src_w, src_h) space and scaled cleanly into (img_w, img_h).
void draw_som_overlay(uint8_t* rgba,
                      uint32_t img_w,
                      uint32_t img_h,
                      uint32_t img_stride,
                      uint32_t src_w,
                      uint32_t src_h,
                      const std::vector<SomDrawBox>& boxes);

}  // namespace artlet::gfx
