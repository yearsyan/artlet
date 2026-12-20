#include "media/video_native.hpp"

#include <VideoToolbox/VideoToolbox.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <map>

namespace artlet::media {
namespace {

class AppleEncoder final : public NativeEncoder {
    VTCompressionSessionRef vt_ = nullptr;

    static void encoded(void* ctx, void* opaque, OSStatus status, VTEncodeInfoFlags,
                        CMSampleBufferRef sample) {
        if (status || !sample || !opaque) return;
        bool hevc = static_cast<AppleEncoder*>(ctx)->fmt_.hevc;
        auto format = CMSampleBufferGetFormatDescription(sample);
        auto block = CMSampleBufferGetDataBuffer(sample);
        if (!format || !block) return;
        size_t count = 0;
        int length = 0;
        auto get = [&](size_t i, const uint8_t** data, size_t* size) {
            return hevc ? CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(
                                format, i, data, size, &count, &length)
                        : CMVideoFormatDescriptionGetH264ParameterSetAtIndex(
                                format, i, data, size, &count, &length);
        };
        if (get(0, nullptr, nullptr)) return;
        Buffer buf(CMBlockBufferGetDataLength(block)), annex;
        Packet packet;
        if (CMBlockBufferCopyDataBytes(block, 0, buf.size(), buf.data()) ||
            !normalize_packet(buf, length, annex) || !split_encoded(hevc, annex, packet)) return;
        if (packet.key && packet.config.empty()) {
            for (size_t i = 0; i < count; ++i) {
                const uint8_t* data = nullptr;
                size_t size = 0;
                if (get(i, &data, &size)) return;
                add_nal(packet.config, {data, size});
            }
        }
        *static_cast<Packet*>(opaque) = std::move(packet);
    }

    bool property(CFStringRef key, int value) {
        auto num = CFNumberCreate(nullptr, kCFNumberIntType, &value);
        if (!num) return false;
        auto status = VTSessionSetProperty(vt_, key, num);
        CFRelease(num);
        return !status;
    }

public:
    bool start() {
        const void* key = kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder;
        const void* value = kCFBooleanTrue;
        auto spec = CFDictionaryCreate(nullptr, &key, &value, 1, &kCFTypeDictionaryKeyCallBacks,
                                       &kCFTypeDictionaryValueCallBacks);
        auto status = VTCompressionSessionCreate(nullptr, fmt_.width, fmt_.height,
                fmt_.hevc ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264,
                spec, nullptr, nullptr, encoded, this, &vt_);
        CFRelease(spec);
        if (status) return false;
        return !VTSessionSetProperty(vt_, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue) &&
               !VTSessionSetProperty(vt_, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse) &&
               !VTSessionSetProperty(vt_, kVTCompressionPropertyKey_ProfileLevel,
                       fmt_.hevc ? kVTProfileLevel_HEVC_Main_AutoLevel : kVTProfileLevel_H264_High_AutoLevel) &&
               property(kVTCompressionPropertyKey_AverageBitRate, fmt_.bitrate) &&
               property(kVTCompressionPropertyKey_ExpectedFrameRate, fmt_.fps) &&
               property(kVTCompressionPropertyKey_MaxKeyFrameInterval, gop()) &&
               !VTCompressionSessionPrepareToEncodeFrames(vt_);
    }

    bool submit(int64_t pts, Packet& result) override {
        CVPixelBufferRef buffer = nullptr;
        if (CVPixelBufferCreate(nullptr, fmt_.width, fmt_.height,
                kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, nullptr, &buffer)) return false;
        if (CVPixelBufferLockBaseAddress(buffer, 0)) {
            CVPixelBufferRelease(buffer);
            return false;
        }
        for (int i = 0; i < 2; ++i) {
            auto* dst = static_cast<uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(buffer, i));
            const size_t stride = CVPixelBufferGetBytesPerRowOfPlane(buffer, i);
            for (int y = 0; y < (fmt_.height >> i); ++y)
                std::memcpy(dst + stride * y, nv12_.data() + i * fmt_.width * fmt_.height + y * fmt_.width, fmt_.width);
        }
        CVPixelBufferUnlockBaseAddress(buffer, 0);
        auto status = VTCompressionSessionEncodeFrame(vt_, buffer, CMTimeMake(pts, 1'000'000),
                CMTimeMake(1, fmt_.fps), nullptr, &result, nullptr);
        CVPixelBufferRelease(buffer);
        // A static screen might never send a second frame. Finish this callback before
        // returning the caller's buffer, including when VideoToolbox reports an error.
        if (status || VTCompressionSessionCompleteFrames(vt_, kCMTimeIndefinite)) {
            VTCompressionSessionInvalidate(vt_);
            return false;
        }
        return !result.data.empty();
    }

    using NativeEncoder::NativeEncoder;
    const char* name() const override { return "VideoToolbox"; }
    ~AppleEncoder() override {
        if (vt_) {
            VTCompressionSessionInvalidate(vt_);
            CFRelease(vt_);
        }
    }
};

class AppleDecoder final : public NativeDecoder {
    VTDecompressionSessionRef session_ = nullptr;
    CMVideoFormatDescriptionRef format_ = nullptr;
    std::array<Buffer, 3> sets_;
    bool changed_ = false;
    int reorder_ = 0;
    std::multimap<int64_t, CVPixelBufferRef> pending_;
    OSStatus error_ = 0;

    void close() {
        if (session_) {
            VTDecompressionSessionInvalidate(session_);
            CFRelease(session_);
            session_ = nullptr;
        }
        if (format_) {
            CFRelease(format_);
            format_ = nullptr;
        }
    }

    static void decoded(void* ctx, void*, OSStatus status, VTDecodeInfoFlags,
                        CVImageBufferRef image, CMTime time, CMTime) {
        auto& d = *static_cast<AppleDecoder*>(ctx);
        if (status) d.error_ = status;
        if (!status && image) {
            auto pts = CMTimeConvertScale(time, 1'000'000, kCMTimeRoundingMethod_Default).value;
            d.pending_.emplace(pts, CVPixelBufferRetain(image));
        }
    }

    bool start() {
        close();
        const uint8_t* data[3]{};
        size_t sizes[3]{};
        for (int i = 0; i < (hevc_ ? 3 : 2); ++i) {
            if (sets_[i].empty()) return false;
            data[i] = sets_[i].data();
            sizes[i] = sets_[i].size();
        }
        reorder_ = reorder_depth(hevc_, sets_[hevc_ ? 1 : 0]);
        auto rc = hevc_
            ? CMVideoFormatDescriptionCreateFromHEVCParameterSets(nullptr, 3, data, sizes, 4, nullptr, &format_)
            : CMVideoFormatDescriptionCreateFromH264ParameterSets(nullptr, 2, data, sizes, 4, &format_);
        if (rc) return false;
        auto size = CMVideoFormatDescriptionGetDimensions(format_);
        if (!valid_size(size.width, size.height)) return false;
        const void* key = kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder;
        const void* value = kCFBooleanTrue;
        auto spec = CFDictionaryCreate(nullptr, &key, &value, 1, &kCFTypeDictionaryKeyCallBacks,
                                       &kCFTypeDictionaryValueCallBacks);
        int nv12 = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
        auto number = CFNumberCreate(nullptr, kCFNumberIntType, &nv12);
        key = kCVPixelBufferPixelFormatTypeKey;
        value = number;
        auto attrs = CFDictionaryCreate(nullptr, &key, &value, 1, &kCFTypeDictionaryKeyCallBacks,
                                        &kCFTypeDictionaryValueCallBacks);
        VTDecompressionOutputCallbackRecord callback{decoded, this};
        rc = VTDecompressionSessionCreate(nullptr, format_, spec, attrs, &callback, &session_);
        CFRelease(attrs);
        CFRelease(number);
        CFRelease(spec);
        changed_ = false;
        if (rc && trace_enabled()) std::fprintf(stderr, "[media] VT decoder create=%d\n", int(rc));
        return !rc;
    }

    bool emit(size_t hold, PixelFormat output, std::vector<Picture>& frames) {
        while (pending_.size() > hold) {
            auto [pts, b] = *pending_.begin();
            if (CVPixelBufferGetPlaneCount(b) != 2 ||
                CVPixelBufferLockBaseAddress(b, kCVPixelBufferLock_ReadOnly)) return false;
            auto matrix = CVBufferCopyAttachment(b, kCVImageBufferYCbCrMatrixKey, nullptr);
            const int w = int(CVPixelBufferGetWidth(b)), h = int(CVPixelBufferGetHeight(b));
            bool hd = matrix ? CFEqual(matrix, kCVImageBufferYCbCrMatrix_ITU_R_709_2) : h >= 720;
            if (matrix) CFRelease(matrix);
            NV12 src{w, h, static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(b, 0)),
                      static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(b, 1)),
                      CVPixelBufferGetBytesPerRowOfPlane(b, 0), CVPixelBufferGetBytesPerRowOfPlane(b, 1),
                      hd, CVPixelBufferGetPixelFormatType(b) == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange};
            Picture pic{w, h, pts, {}};
            bool ok = from_nv12(src, output, pic.pixels);
            CVPixelBufferUnlockBaseAddress(b, kCVPixelBufferLock_ReadOnly);
            CVPixelBufferRelease(b);
            pending_.erase(pending_.begin());
            if (!ok) return false;
            frames.push_back(std::move(pic));
        }
        return true;
    }

    bool submit(Bytes annex, int64_t pts, PixelFormat output, std::vector<Picture>& frames) override {
        if (annex.empty()) {
            if (session_ && VTDecompressionSessionFinishDelayedFrames(session_)) return false;
            return emit(0, output, frames);
        }
        Buffer sample;
        bool vcl = false, idr = false;
        for (auto nal : units(annex)) {
            int type = nal_type(hevc_, nal);
            if (type < 0) return false;
            if (parameter(hevc_, type)) {
                auto& saved = sets_[type - (hevc_ ? 32 : 7)];
                if (!std::equal(nal.begin(), nal.end(), saved.begin(), saved.end())) {
                    saved.assign(nal.begin(), nal.end());
                    changed_ = true;
                }
                continue;
            }
            vcl |= hevc_ ? type <= 31 : type >= 1 && type <= 5;
            idr |= hevc_ ? type == 19 || type == 20 : type == 5;
            for (int shift : {24, 16, 8, 0}) sample.push_back(uint8_t(nal.size() >> shift));
            sample.insert(sample.end(), nal.begin(), nal.end());
        }
        if (!vcl) return true;
        if ((changed_ || idr) && !emit(0, output, frames)) return false;
        if ((changed_ || !session_) && !start()) return false;

        // No async or temporal flags. The callback has completed by return and
        // the input memory is borrowed only for this synchronous submission.
        CMBlockBufferRef block = nullptr;
        if (CMBlockBufferCreateWithMemoryBlock(nullptr, sample.data(), sample.size(), kCFAllocatorNull,
                nullptr, 0, sample.size(), 0, &block)) return false;
        CMSampleBufferRef buffer = nullptr;
        size_t bytes = sample.size();
        CMSampleTimingInfo timing{kCMTimeInvalid, CMTimeMake(pts, 1'000'000), kCMTimeInvalid};
        auto rc = CMSampleBufferCreateReady(nullptr, block, format_, 1, 1, &timing, 1, &bytes, &buffer);
        CFRelease(block);
        if (rc) return false;
        rc = VTDecompressionSessionDecodeFrame(session_, buffer, 0, nullptr, nullptr);
        CFRelease(buffer);
        if (rc || error_) {
            if (trace_enabled()) std::fprintf(stderr, "[media] VT decode=%d callback=%d\n", int(rc), int(error_));
            return false;
        }
        // Synchronous VideoToolbox callbacks arrive in decode order. Retain only
        // pixel buffer references until the presentation-order window advances.
        return emit(idr ? 0 : reorder_, output, frames);
    }

public:
    explicit AppleDecoder(bool hevc) : NativeDecoder(hevc, "VideoToolbox") {}
    ~AppleDecoder() override {
        close();
        for (auto [pts, b] : pending_) CVPixelBufferRelease(b);
    }
};

std::unique_ptr<Encoder> encode(Format fmt) {
    auto e = std::make_unique<AppleEncoder>(fmt);
    if (!e->start()) return {};
    return e;
}

std::unique_ptr<NativeDecoder> decode(bool hevc) { return std::make_unique<AppleDecoder>(hevc); }

}  // namespace

Backend videotoolbox() {
    Hardware h;
    h.avc_decode = VTIsHardwareDecodeSupported(kCMVideoCodecType_H264);
    h.hevc_decode = VTIsHardwareDecodeSupported(kCMVideoCodecType_HEVC);
    Format fmt{320, 240};
    h.avc_encode = bool(encode(fmt));
    fmt.hevc = true;
    h.hevc_encode = bool(encode(fmt));
    return {h, encode, decode};
}

}  // namespace artlet::media
