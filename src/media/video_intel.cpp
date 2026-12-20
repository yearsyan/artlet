#include "media/video_native.hpp"
#include "media/video_driver.hpp"

#include <vpl/mfxdispatcher.h>
#include <vpl/mfxvideo.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>

namespace artlet::media {
namespace {

struct Vpl {
    Driver lib{"libvpl.so.2"};
    mfxLoader loader{};
    std::mutex mutex;
    decltype(&::MFXLoad) MFXLoad{};
    decltype(&::MFXUnload) MFXUnload{};
    decltype(&::MFXCreateConfig) MFXCreateConfig{};
    decltype(&::MFXSetConfigFilterProperty) MFXSetConfigFilterProperty{};
    decltype(&::MFXCreateSession) MFXCreateSession{};
    decltype(&::MFXClose) MFXClose{};
    decltype(&::MFXVideoCORE_SyncOperation) MFXVideoCORE_SyncOperation{};
    decltype(&::MFXVideoDECODE_Query) MFXVideoDECODE_Query{};
    decltype(&::MFXVideoDECODE_DecodeHeader) MFXVideoDECODE_DecodeHeader{};
    decltype(&::MFXVideoDECODE_Init) MFXVideoDECODE_Init{};
    decltype(&::MFXVideoDECODE_DecodeFrameAsync) MFXVideoDECODE_DecodeFrameAsync{};
    decltype(&::MFXVideoDECODE_Close) MFXVideoDECODE_Close{};
    decltype(&::MFXVideoENCODE_GetVideoParam) MFXVideoENCODE_GetVideoParam{};
    decltype(&::MFXVideoENCODE_Init) MFXVideoENCODE_Init{};
    decltype(&::MFXVideoENCODE_EncodeFrameAsync) MFXVideoENCODE_EncodeFrameAsync{};
    decltype(&::MFXVideoENCODE_Close) MFXVideoENCODE_Close{};

    Vpl() {
        if (!lib.get(MFXLoad, "MFXLoad") ||
            !lib.get(MFXUnload, "MFXUnload") ||
            !lib.get(MFXCreateConfig, "MFXCreateConfig") ||
            !lib.get(MFXSetConfigFilterProperty, "MFXSetConfigFilterProperty") ||
            !lib.get(MFXCreateSession, "MFXCreateSession") ||
            !lib.get(MFXClose, "MFXClose") ||
            !lib.get(MFXVideoCORE_SyncOperation, "MFXVideoCORE_SyncOperation") ||
            !lib.get(MFXVideoDECODE_Query, "MFXVideoDECODE_Query") ||
            !lib.get(MFXVideoDECODE_DecodeHeader, "MFXVideoDECODE_DecodeHeader") ||
            !lib.get(MFXVideoDECODE_Init, "MFXVideoDECODE_Init") ||
            !lib.get(MFXVideoDECODE_DecodeFrameAsync, "MFXVideoDECODE_DecodeFrameAsync") ||
            !lib.get(MFXVideoDECODE_Close, "MFXVideoDECODE_Close") ||
            !lib.get(MFXVideoENCODE_GetVideoParam, "MFXVideoENCODE_GetVideoParam") ||
            !lib.get(MFXVideoENCODE_Init, "MFXVideoENCODE_Init") ||
            !lib.get(MFXVideoENCODE_EncodeFrameAsync, "MFXVideoENCODE_EncodeFrameAsync") ||
            !lib.get(MFXVideoENCODE_Close, "MFXVideoENCODE_Close")) return;
        loader = MFXLoad();
        if (!loader) return;
        auto filter = [&](const char* name, mfxU32 value) {
            mfxVariant v{};
            v.Type = MFX_VARIANT_TYPE_U32;
            v.Data.U32 = value;
            auto config = MFXCreateConfig(loader);
            return config && !MFXSetConfigFilterProperty(config,
                                    reinterpret_cast<const mfxU8*>(name), v);
        };
        // Internal-surface allocation requires API 2.x. Exclude legacy and
        // software implementations even if the dispatcher finds them first.
        if (!filter("mfxImplDescription.Impl", MFX_IMPL_TYPE_HARDWARE) ||
            !filter("mfxImplDescription.ApiVersion.Version", 2u << 16)) {
            MFXUnload(loader);
            loader = nullptr;
        }
    }
    ~Vpl() { if (loader) MFXUnload(loader); }
};

Vpl& driver() {
    static Vpl vpl;
    return vpl;
}

bool supported(mfxStatus status) {
    return status >= 0 && status != MFX_WRN_PARTIAL_ACCELERATION;
}

struct Session {
    Vpl& vpl = driver();
    mfxSession session{};
    Session() {
        std::lock_guard lock(vpl.mutex);
        if (vpl.loader) {
            auto rc = vpl.MFXCreateSession(vpl.loader, 0, &session);
            if (rc && trace_enabled())
                std::fprintf(stderr, "[media] oneVPL hardware session unavailable status=%d\n", int(rc));
        }
    }
    ~Session() { if (session) vpl.MFXClose(session); }

    template<class F> mfxStatus submit_async(F call) {
        using namespace std::chrono_literals;
        for (int i = 0; i < 500; ++i) {
            mfxSyncPoint sync{};
            auto rc = call(&sync);
            if (rc == MFX_WRN_DEVICE_BUSY) {
                std::this_thread::sleep_for(1ms);
                continue;
            }
            if (!sync || rc < 0) return rc;
            auto done = vpl.MFXVideoCORE_SyncOperation(session, sync, 5000);
            return !done ? MFX_ERR_NONE : MFX_ERR_DEVICE_FAILED;
        }
        return MFX_ERR_DEVICE_FAILED;
    }
};

class IntelEncoder final : public NativeEncoder, private Session {
    mfxFrameSurface1 surface_{};
    Buffer input_, output_;
    unsigned order_ = 0;

    bool submit(int64_t pts, Packet& packet) override {
        if (surface_.Data.Locked) return false;
        const int w = fmt_.width, h = fmt_.height;
        for (int i = 0; i < h; ++i)
            std::memcpy(surface_.Data.Y + i * surface_.Data.Pitch, nv12_.data() + i * w, w);
        for (int i = 0; i < h / 2; ++i)
            std::memcpy(surface_.Data.UV + i * surface_.Data.Pitch, nv12_.data() + (i + h) * w, w);
        surface_.Data.TimeStamp = pts / 100 * 9;
        surface_.Data.FrameOrder = order_++;
        mfxBitstream bs{};
        bs.Data = output_.data();
        bs.MaxLength = output_.size();
        auto rc = submit_async([&](mfxSyncPoint* sync) {
            return vpl.MFXVideoENCODE_EncodeFrameAsync(session, nullptr, &surface_, &bs, sync);
        });
        if (rc || !bs.DataLength) {
            if (trace_enabled()) std::fprintf(stderr, "[media] oneVPL encode=%d\n", int(rc));
            return false;
        }
        return split_encoded(fmt_.hevc, {bs.Data + bs.DataOffset, bs.DataLength}, packet);
    }

public:
    using NativeEncoder::NativeEncoder;
    const char* name() const override { return "oneVPL"; }
    bool start() {
        if (!session) return false;
        mfxVideoParam p{};
        p.mfx.CodecId = fmt_.hevc ? MFX_CODEC_HEVC : MFX_CODEC_AVC;
        p.mfx.CodecProfile = fmt_.hevc ? MFX_PROFILE_HEVC_MAIN : MFX_PROFILE_AVC_HIGH;
        p.mfx.TargetUsage = MFX_TARGETUSAGE_BALANCED;
        p.mfx.RateControlMethod = MFX_RATECONTROL_CBR;
        p.mfx.TargetKbps = std::clamp(fmt_.bitrate / 1000, 1, 65535);
        p.mfx.LowPower = MFX_CODINGOPTION_ON;
        p.mfx.GopRefDist = 1;
        p.mfx.GopPicSize = std::min(gop(), 65535);
        p.AsyncDepth = 1;
        p.IOPattern = MFX_IOPATTERN_IN_SYSTEM_MEMORY;
        auto& f = p.mfx.FrameInfo;
        f.FourCC = MFX_FOURCC_NV12;
        f.ChromaFormat = MFX_CHROMAFORMAT_YUV420;
        f.Width = (fmt_.width + 15) & ~15;
        f.Height = (fmt_.height + 15) & ~15;
        f.CropW = fmt_.width;
        f.CropH = fmt_.height;
        f.FrameRateExtN = fmt_.fps;
        f.FrameRateExtD = 1;
        f.PicStruct = MFX_PICSTRUCT_PROGRESSIVE;
        auto rc = vpl.MFXVideoENCODE_Init(session, &p);
        if (!supported(rc)) {
            if (trace_enabled()) std::fprintf(stderr, "[media] oneVPL encoder init=%d\n", int(rc));
            return false;
        }
        surface_.Info = f;
        input_.resize(f.Width * f.Height * 3 / 2, 128);
        // oneVPL checks its negotiated coded-picture buffer size before
        // accepting input, even for a tiny high-bitrate scrcpy window.
        mfxVideoParam actual{};
        if (vpl.MFXVideoENCODE_GetVideoParam(session, &actual)) return false;
        const size_t bytes = size_t(actual.mfx.BufferSizeInKB) * 1000 *
                             std::max(1, int(actual.mfx.BRCParamMultiplier));
        if (bytes > 64u << 20) return false;
        output_.resize(std::max(bytes, size_t(f.Width) * f.Height * 2));
        surface_.Data.Y = input_.data();
        surface_.Data.UV = input_.data() + f.Width * f.Height;
        surface_.Data.Pitch = f.Width;
        return true;
    }
    ~IntelEncoder() override { if (session) vpl.MFXVideoENCODE_Close(session); }
};

class IntelDecoder final : public NativeDecoder, private Session {
    bool started_ = false, full_ = false, hd_ = false;
    Buffer header_;
    struct Timestamp { mfxU64 ticks; int64_t us; };
    std::vector<Timestamp> timestamps_;

    bool configure_stream(mfxBitstream bs) {
        mfxVideoParam p{};
        p.mfx.CodecId = hevc_ ? MFX_CODEC_HEVC : MFX_CODEC_AVC;
        mfxExtVideoSignalInfo color{};
        color.Header.BufferId = MFX_EXTBUFF_VIDEO_SIGNAL_INFO;
        color.Header.BufferSz = sizeof(color);
        mfxExtBuffer* ext = &color.Header;
        p.ExtParam = &ext;
        p.NumExtParam = 1;
        auto rc = vpl.MFXVideoDECODE_DecodeHeader(session, &bs, &p);
        if (rc == MFX_ERR_MORE_DATA) return true;
        const auto& f = p.mfx.FrameInfo;
        if (!supported(rc) || f.FourCC != MFX_FOURCC_NV12 || !valid_size(f.CropW, f.CropH) ||
            f.Width > 4096 || f.Height > 4096 || f.Width * int(f.Height) > 4096 * 2304) return false;
        full_ = color.VideoFullRange;
        hd_ = color.ColourDescriptionPresent ? color.MatrixCoefficients == 1 : f.CropH >= 720;
        p.ExtParam = nullptr;
        p.NumExtParam = 0;
        p.IOPattern = MFX_IOPATTERN_OUT_VIDEO_MEMORY;
        p.AsyncDepth = 1;
        started_ = supported(vpl.MFXVideoDECODE_Init(session, &p));
        return started_;
    }

    bool copy(mfxFrameSurface1& surface, int64_t pts, PixelFormat output, std::vector<Picture>& frames) {
        const auto& f = surface.Info;
        if (f.FourCC != MFX_FOURCC_NV12 || !valid_size(f.CropW, f.CropH) ||
            f.CropX + f.CropW > f.Width || f.CropY + f.CropH > f.Height) return false;
        if (surface.FrameInterface->Map(&surface, MFX_MAP_READ)) return false;
        auto& d = surface.Data;
        auto it = std::find_if(timestamps_.begin(), timestamps_.end(),
                               [&](auto t) { return t.ticks == d.TimeStamp; });
        if (it != timestamps_.end()) {
            pts = it->us;
            timestamps_.erase(it);
        }
        Picture pic{f.CropW, f.CropH, pts, {}};
        const size_t pitch = d.Pitch;
        bool ok = d.Y && d.UV && from_nv12({f.CropW, f.CropH, d.Y + pitch * f.CropY + f.CropX,
            d.UV + pitch * (f.CropY / 2) + f.CropX, pitch, pitch, hd_, full_}, output, pic.pixels);
        surface.FrameInterface->Unmap(&surface);
        if (ok) frames.push_back(std::move(pic));
        return ok;
    }

    bool submit(Bytes annex, int64_t pts, PixelFormat output, std::vector<Picture>& frames) override {
        if (!started_) {
            if (annex.empty()) return true;
            if (header_.size() + annex.size() > (17u << 20)) return false;
            header_.insert(header_.end(), annex.begin(), annex.end());
            annex = header_;
        }
        mfxBitstream bs{};
        // oneVPL takes a mutable pointer but consumes a complete input AU
        // synchronously and updates only DataOffset/DataLength.
        bs.Data = const_cast<mfxU8*>(annex.data());
        bs.MaxLength = bs.DataLength = annex.size();
        bs.DataFlag = MFX_BITSTREAM_COMPLETE_FRAME;
        if (!started_) {
            if (!configure_stream(bs)) return false;
            if (!started_) return true;
        }
        if (!annex.empty()) {
            // Preserve the original microseconds across 90 kHz rounding and B-frame reordering.
            bs.TimeStamp = mfxU64(pts / 100 * 9 + pts % 100 * 9 / 100);
            if (timestamps_.size() >= 64) timestamps_.erase(timestamps_.begin());
            timestamps_.push_back({bs.TimeStamp, pts});
        }
        for (int n = 0; n < 64; ++n) {
            mfxFrameSurface1* out = nullptr;
            auto rc = submit_async([&](mfxSyncPoint* sync) {
                return vpl.MFXVideoDECODE_DecodeFrameAsync(session, annex.empty() ? nullptr : &bs,
                                                            nullptr, &out, sync);
            });
            if (rc == MFX_ERR_MORE_DATA) return true;
            if (rc == MFX_ERR_MORE_SURFACE) continue;
            // A sequence header may consume input without producing a surface.
            // The next call must see the unconsumed part of this access unit.
            if (rc == MFX_WRN_VIDEO_PARAM_CHANGED && !out) {
                if (!bs.DataLength) return true;
                continue;
            }
            if (rc || !out) {
                if (trace_enabled()) std::fprintf(stderr, "[media] oneVPL decode=%d\n", int(rc));
                if (out) out->FrameInterface->Release(out);
                return false;
            }
            bool ok = copy(*out, pts, output, frames);
            out->FrameInterface->Release(out);
            if (!ok) return false;
            if (!annex.empty() && !bs.DataLength) return true;
        }
        return false;
    }

public:
    explicit IntelDecoder(bool hevc) : NativeDecoder(hevc, "oneVPL") {}
    bool valid() const { return session != nullptr; }
    ~IntelDecoder() override { if (started_) vpl.MFXVideoDECODE_Close(session); }
};

std::unique_ptr<Encoder> encode(Format fmt) {
    auto encoder = std::make_unique<IntelEncoder>(fmt);
    if (!encoder->start()) return {};
    return encoder;
}
std::unique_ptr<NativeDecoder> decode(bool hevc) {
    auto decoder = std::make_unique<IntelDecoder>(hevc);
    if (!decoder->valid()) return {};
    return decoder;
}
}  // namespace

Backend intel() {
    Session probe;
    if (!probe.session) return {};
    auto can_decode = [&](mfxU32 id) {
        mfxVideoParam p{};
        p.mfx.CodecId = id;
        return supported(probe.vpl.MFXVideoDECODE_Query(probe.session, nullptr, &p));
    };
    Hardware h;
    h.avc_decode = can_decode(MFX_CODEC_AVC);
    h.hevc_decode = can_decode(MFX_CODEC_HEVC);
    Format fmt{320, 240};
    h.avc_encode = bool(encode(fmt));
    fmt.hevc = true;
    h.hevc_encode = bool(encode(fmt));
    return {h, encode, decode};
}

}  // namespace artlet::media
