#pragma once

#include "graphics/host_gles_dispatch.hpp"

namespace artlet::gfx {

// RGBA uploads use a tightly packed CPU pointer, independent of guest GLES state.
class ScopedRgbaUnpack {
public:
    ScopedRgbaUnpack(const HostGlesDispatch::CoreFns& gl, int client_version)
        : gl_(gl), es3_(client_version >= 3) {
        gl_.getIntegerv(kGlUnpackAlignment, &alignment_);
        if (alignment_ != 4) gl_.pixelStorei(kGlUnpackAlignment, 4);
        if (!es3_) return;
        gl_.getIntegerv(kGlPixelUnpackBufferBinding, &pbo_);
        if (pbo_ && gl_.bindBuffer) gl_.bindBuffer(kGlPixelUnpackBuffer, 0);
        for (auto& item : unpack_) {
            gl_.getIntegerv(item.name, &item.value);
            if (item.value) gl_.pixelStorei(item.name, 0);
        }
    }
    ~ScopedRgbaUnpack() {
        if (alignment_ != 4) gl_.pixelStorei(kGlUnpackAlignment, alignment_);
        if (!es3_) return;
        for (auto& item : unpack_) {
            if (item.value) gl_.pixelStorei(item.name, item.value);
        }
        if (pbo_ && gl_.bindBuffer) gl_.bindBuffer(kGlPixelUnpackBuffer, pbo_);
    }
    ScopedRgbaUnpack(const ScopedRgbaUnpack&) = delete;
    ScopedRgbaUnpack& operator=(const ScopedRgbaUnpack&) = delete;

private:
    const HostGlesDispatch::CoreFns& gl_;
    bool es3_;
    GLint alignment_ = 4, pbo_ = 0;
    struct State { GLenum name; GLint value; };
    State unpack_[3] = {{kGlUnpackRowLength, 0}, {kGlUnpackSkipRows, 0}, {kGlUnpackSkipPixels, 0}};
};

}  // namespace artlet::gfx
