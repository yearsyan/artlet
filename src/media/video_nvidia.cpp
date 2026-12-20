#include "media/video_native.hpp"
#include "media/video_driver.hpp"

#include <nv/dynlink_cuda.h>
#include <nv/dynlink_nvcuvid.h>
#include <nv/nvEncodeAPI.h>
#include <algorithm>
#include <cstdio>
#include <cstring>

namespace artlet::media {
namespace {

struct Nvidia {
    Driver cuda{"libcuda.so.1"}, vid{"libnvcuvid.so.1"}, enc{"libnvidia-encode.so.1"};
    tcuInit* init{};
    tcuDeviceGet* device{};
    tcuCtxCreate_v2* create{};
    tcuCtxDestroy_v2* destroy{};
    tcuCtxPushCurrent_v2* push{};
    tcuCtxPopCurrent_v2* pop{};
    tcuMemcpyDtoH_v2* copy{};
    tcuvidGetDecoderCaps* caps{};
    tcuvidCreateDecoder* create_decoder{};
    tcuvidDestroyDecoder* destroy_decoder{};
    tcuvidDecodePicture* decode{};
    tcuvidMapVideoFrame64* map{};
    tcuvidUnmapVideoFrame64* unmap{};
    tcuvidCreateVideoParser* create_parser{};
    tcuvidParseVideoData* parse{};
    tcuvidDestroyVideoParser* destroy_parser{};
    NV_ENCODE_API_FUNCTION_LIST api{};
    CUdevice gpu{};
    bool decode_ok = false, encode_ok = false;

    Nvidia() {
        if (!cuda.get(init, "cuInit") || !cuda.get(device, "cuDeviceGet") ||
            !cuda.get(create, "cuCtxCreate_v2") || !cuda.get(destroy, "cuCtxDestroy_v2") ||
            !cuda.get(push, "cuCtxPushCurrent_v2") || !cuda.get(pop, "cuCtxPopCurrent_v2") ||
            init(0) || device(&gpu, 0)) return;
        decode_ok = cuda.get(copy, "cuMemcpyDtoH_v2") &&
            vid.get(caps, "cuvidGetDecoderCaps") &&
            vid.get(create_decoder, "cuvidCreateDecoder") &&
            vid.get(destroy_decoder, "cuvidDestroyDecoder") &&
            vid.get(decode, "cuvidDecodePicture") &&
            vid.get(map, "cuvidMapVideoFrame64") &&
            vid.get(unmap, "cuvidUnmapVideoFrame64") &&
            vid.get(create_parser, "cuvidCreateVideoParser") &&
            vid.get(parse, "cuvidParseVideoData") &&
            vid.get(destroy_parser, "cuvidDestroyVideoParser");
        decltype(&NvEncodeAPICreateInstance) instance{};
        api.version = NV_ENCODE_API_FUNCTION_LIST_VER;
        encode_ok = enc.get(instance, "NvEncodeAPICreateInstance") && !instance(&api);
    }
};

Nvidia& driver() {
    static Nvidia nv;
    return nv;
}

// MediaCodec calls and destruction need not occur on the thread that opened
// the session. Always restore the embedding application's current CUDA context.
struct Context {
    CUcontext ctx{};
    Context() {
        CUcontext current{};
        if (driver().create(&ctx, 0, driver().gpu) == CUDA_SUCCESS) driver().pop(&current);
    }
    ~Context() { if (ctx) driver().destroy(ctx); }
    struct Scope {
        bool ok;
        explicit Scope(Context& c) : ok(c.ctx && !driver().push(c.ctx)) {}
        ~Scope() {
            CUcontext current{};
            if (ok) driver().pop(&current);
        }
    };
};

class NvDecoder final : public NativeDecoder {
    Context context_;
    CUvideoparser parser_{};
    CUvideodecoder decoder_{};
    int width_{}, height_{};
    bool full_{}, hd_{};
    Buffer host_;
    PixelFormat output_{};
    std::vector<Picture>* frames_{};

    int sequence(const CUVIDEOFORMAT& f) {
        const auto& rect = f.display_area;
        int w = rect.right - rect.left, h = rect.bottom - rect.top;
        if (!valid_size(w, h) || !valid_size(f.coded_width, f.coded_height) ||
            rect.left < 0 || rect.top < 0 || unsigned(rect.right) > f.coded_width ||
            unsigned(rect.bottom) > f.coded_height || f.bit_depth_luma_minus8 ||
            f.chroma_format != cudaVideoChromaFormat_420) return 0;
        auto& nv = driver();
        if (decoder_) {
            nv.destroy_decoder(decoder_);
            decoder_ = nullptr;
        }
        CUVIDDECODECREATEINFO info{};
        info.CodecType = f.codec;
        info.ChromaFormat = f.chroma_format;
        info.OutputFormat = cudaVideoSurfaceFormat_NV12;
        info.DeinterlaceMode = cudaVideoDeinterlaceMode_Weave;
        info.ulWidth = f.coded_width;
        info.ulHeight = f.coded_height;
        info.ulNumDecodeSurfaces = std::max(2, int(f.min_num_decode_surfaces));
        info.ulNumOutputSurfaces = 1;
        info.ulTargetWidth = w;
        info.ulTargetHeight = h;
        info.display_area.left = rect.left;
        info.display_area.top = rect.top;
        info.display_area.right = rect.right;
        info.display_area.bottom = rect.bottom;
        if (nv.create_decoder(&decoder_, &info)) return 0;
        width_ = w;
        height_ = h;
        const auto& color = f.video_signal_description;
        full_ = color.video_full_range_flag;
        hd_ = color.matrix_coefficients == 1 || (color.matrix_coefficients == 2 && h >= 720);
        return int(info.ulNumDecodeSurfaces);
    }

    int display(const CUVIDPARSERDISPINFO& f) {
        CUVIDPROCPARAMS params{};
        params.progressive_frame = f.progressive_frame;
        params.top_field_first = f.top_field_first;
        params.unpaired_field = f.repeat_first_field < 0;
        unsigned long long address{};
        unsigned pitch{};
        auto& nv = driver();
        if (!frames_ || !decoder_ || nv.map(decoder_, f.picture_index, &address, &pitch, &params)) return 0;
        bool ok = pitch >= unsigned(width_) && pitch <= 16384;
        if (ok) {
            host_.resize(size_t(pitch) * height_ * 3 / 2);
            ok = !nv.copy(host_.data(), address, host_.size());
        }
        if (nv.unmap(decoder_, address) || !ok) return 0;
        Picture pic{width_, height_, f.timestamp, {}};
        if (!from_nv12({width_, height_, host_.data(), host_.data() + pitch * height_,
                        pitch, pitch, hd_, full_}, output_, pic.pixels)) return 0;
        frames_->push_back(std::move(pic));
        return 1;
    }

    bool submit(Bytes annex, int64_t pts, PixelFormat output, std::vector<Picture>& frames) override {
        Context::Scope scope(context_);
        if (!scope.ok) return false;
        CUVIDSOURCEDATAPACKET pkt{};
        pkt.flags = annex.empty() ? CUVID_PKT_ENDOFSTREAM : CUVID_PKT_TIMESTAMP | CUVID_PKT_ENDOFPICTURE;
        pkt.timestamp = pts;
        pkt.payload = annex.empty() ? nullptr : annex.data();
        pkt.payload_size = annex.size();
        output_ = output;
        frames_ = &frames;
        CUresult r = driver().parse(parser_, &pkt);
        frames_ = nullptr;
        if (r && trace_enabled()) std::fprintf(stderr, "[media] CUVID parse=%d\n", int(r));
        return !r;
    }

public:
    explicit NvDecoder(bool hevc) : NativeDecoder(hevc, "NVDEC") {}
    bool start() {
        Context::Scope scope(context_);
        if (!scope.ok) return false;
        CUVIDPARSERPARAMS params{};
        params.CodecType = hevc_ ? cudaVideoCodec_HEVC : cudaVideoCodec_H264;
        params.ulMaxNumDecodeSurfaces = 1; // sequence callback sets the DPB size
        params.ulMaxDisplayDelay = 1;
        params.ulClockRate = 1'000'000;
        params.pUserData = this;
        params.pfnSequenceCallback = [](void* ctx, CUVIDEOFORMAT* fmt) {
            return static_cast<NvDecoder*>(ctx)->sequence(*fmt);
        };
        params.pfnDecodePicture = [](void* ctx, CUVIDPICPARAMS* pic) -> int {
            return !driver().decode(static_cast<NvDecoder*>(ctx)->decoder_, pic);
        };
        params.pfnDisplayPicture = [](void* ctx, CUVIDPARSERDISPINFO* pic) {
            return static_cast<NvDecoder*>(ctx)->display(*pic);
        };
        return !driver().create_parser(&parser_, &params);
    }
    ~NvDecoder() override {
        Context::Scope scope(context_);
        if (parser_) driver().destroy_parser(parser_);
        if (decoder_) driver().destroy_decoder(decoder_);
    }
};

class NvEncoder final : public NativeEncoder {
    Context context_;
    NV_ENCODE_API_FUNCTION_LIST& api_ = driver().api;
    void* encoder_{};
    NV_ENC_INPUT_PTR input_{};
    NV_ENC_OUTPUT_PTR output_{};
    unsigned frame_ = 0;

    bool submit(int64_t pts, Packet& result) override {
        Context::Scope scope(context_);
        if (!scope.ok) return false;
        NV_ENC_LOCK_INPUT_BUFFER lock{};
        lock.version = NV_ENC_LOCK_INPUT_BUFFER_VER;
        lock.inputBuffer = input_;
        if (api_.nvEncLockInputBuffer(encoder_, &lock)) return false;
        auto* dst = static_cast<uint8_t*>(lock.bufferDataPtr);
        for (int y = 0; y < fmt_.height * 3 / 2; ++y)
            std::memcpy(dst + y * lock.pitch, nv12_.data() + y * fmt_.width, fmt_.width);
        if (api_.nvEncUnlockInputBuffer(encoder_, input_)) return false;

        NV_ENC_PIC_PARAMS pic{};
        pic.version = NV_ENC_PIC_PARAMS_VER;
        pic.inputBuffer = input_;
        pic.outputBitstream = output_;
        pic.bufferFmt = NV_ENC_BUFFER_FORMAT_NV12;
        pic.inputWidth = fmt_.width;
        pic.inputHeight = fmt_.height;
        pic.inputPitch = lock.pitch;
        pic.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
        pic.inputTimeStamp = pts;
        pic.frameIdx = frame_++;
        if (!pic.frameIdx) pic.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
        if (api_.nvEncEncodePicture(encoder_, &pic)) return false;
        NV_ENC_LOCK_BITSTREAM stream{};
        stream.version = NV_ENC_LOCK_BITSTREAM_VER;
        stream.outputBitstream = output_;
        if (api_.nvEncLockBitstream(encoder_, &stream)) return false;
        bool ok = split_encoded(fmt_.hevc, {static_cast<const uint8_t*>(stream.bitstreamBufferPtr),
                                            stream.bitstreamSizeInBytes}, result);
        return !api_.nvEncUnlockBitstream(encoder_, output_) && ok;
    }

public:
    using NativeEncoder::NativeEncoder;
    const char* name() const override { return "NVENC"; }
    bool start() {
        Context::Scope scope(context_);
        if (!scope.ok) return false;
        NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS open{};
        open.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
        open.apiVersion = NVENCAPI_VERSION;
        open.deviceType = NV_ENC_DEVICE_TYPE_CUDA;
        open.device = context_.ctx;
        if (api_.nvEncOpenEncodeSessionEx(&open, &encoder_)) return false;
        NV_ENC_INITIALIZE_PARAMS init{};
        init.version = NV_ENC_INITIALIZE_PARAMS_VER;
        init.encodeGUID = fmt_.hevc ? NV_ENC_CODEC_HEVC_GUID : NV_ENC_CODEC_H264_GUID;
        init.presetGUID = NV_ENC_PRESET_P2_GUID;
        init.tuningInfo = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;
        init.encodeWidth = init.darWidth = fmt_.width;
        init.encodeHeight = init.darHeight = fmt_.height;
        init.frameRateNum = fmt_.fps;
        init.frameRateDen = 1;
        init.enablePTD = 1;
        NV_ENC_PRESET_CONFIG preset{};
        preset.version = NV_ENC_PRESET_CONFIG_VER;
        preset.presetCfg.version = NV_ENC_CONFIG_VER;
        if (api_.nvEncGetEncodePresetConfigEx(encoder_, init.encodeGUID, init.presetGUID,
                                               init.tuningInfo, &preset)) return false;
        auto& cfg = preset.presetCfg;
        cfg.profileGUID = fmt_.hevc ? NV_ENC_HEVC_PROFILE_MAIN_GUID : NV_ENC_H264_PROFILE_HIGH_GUID;
        cfg.gopLength = gop();
        cfg.frameIntervalP = 1;
        cfg.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CBR;
        cfg.rcParams.averageBitRate = fmt_.bitrate;
        cfg.rcParams.enableLookahead = 0;
        cfg.rcParams.zeroReorderDelay = 1;
        if (fmt_.hevc) {
            cfg.encodeCodecConfig.hevcConfig.repeatSPSPPS = 1;
            cfg.encodeCodecConfig.hevcConfig.idrPeriod = gop();
        } else {
            cfg.encodeCodecConfig.h264Config.repeatSPSPPS = 1;
            cfg.encodeCodecConfig.h264Config.idrPeriod = gop();
        }
        init.encodeConfig = &cfg;
        if (api_.nvEncInitializeEncoder(encoder_, &init)) return false;
        NV_ENC_CREATE_INPUT_BUFFER in{};
        in.version = NV_ENC_CREATE_INPUT_BUFFER_VER;
        in.width = fmt_.width;
        in.height = fmt_.height;
        in.bufferFmt = NV_ENC_BUFFER_FORMAT_NV12;
        if (api_.nvEncCreateInputBuffer(encoder_, &in)) return false;
        input_ = in.inputBuffer;
        NV_ENC_CREATE_BITSTREAM_BUFFER out{};
        out.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
        if (api_.nvEncCreateBitstreamBuffer(encoder_, &out)) return false;
        output_ = out.bitstreamBuffer;
        return true;
    }
    ~NvEncoder() override {
        if (!encoder_) return;
        Context::Scope scope(context_);
        if (input_) api_.nvEncDestroyInputBuffer(encoder_, input_);
        if (output_) api_.nvEncDestroyBitstreamBuffer(encoder_, output_);
        api_.nvEncDestroyEncoder(encoder_);
    }
};

std::unique_ptr<Encoder> encode(Format fmt) {
    auto encoder = std::make_unique<NvEncoder>(fmt);
    if (!encoder->start()) return {};
    return encoder;
}
std::unique_ptr<NativeDecoder> decode(bool hevc) {
    auto decoder = std::make_unique<NvDecoder>(hevc);
    if (!decoder->start()) return {};
    return decoder;
}
}  // namespace

Backend nvidia() {
    Hardware h;
    auto& nv = driver();
    if (nv.decode_ok) {
        Context context;
        Context::Scope scope(context);
        auto supported = [&](cudaVideoCodec codec) {
            CUVIDDECODECAPS caps{};
            caps.eCodecType = codec;
            caps.eChromaFormat = cudaVideoChromaFormat_420;
            return scope.ok && !nv.caps(&caps) && caps.bIsSupported &&
                   (caps.nOutputFormatMask & (1 << cudaVideoSurfaceFormat_NV12));
        };
        h.avc_decode = supported(cudaVideoCodec_H264);
        h.hevc_decode = supported(cudaVideoCodec_HEVC);
    }
    if (nv.encode_ok) {
        Format fmt{320, 240};
        h.avc_encode = bool(encode(fmt));
        fmt.hevc = true;
        h.hevc_encode = bool(encode(fmt));
    }
    return {h, encode, decode};
}

}  // namespace artlet::media
