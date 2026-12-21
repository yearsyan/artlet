# Hardware Video & Audio Codecs

Artlet builds both **native hardware video codecs** (`ARTLET_HW_VIDEO=ON`) and **compressed audio decoding** (`ARTLET_AUDIO_DECODING=ON`) by default, without requiring FFmpeg, the CUDA Toolkit, external codec `-dev` packages, or Runtime Pack rebuilds.

---

## 1. Hardware Video Codecs (`MediaCodec` / `AMediaCodec` / `scrcpy`)

The `scrcpy` bridge and Android `MediaCodec` / NDK `AMediaCodec` share a unified native hardware AVC/HEVC pipeline. Linux interface headers and attributions are documented in [third_party/video/NOTICE](../third_party/video/NOTICE).

| Host Platform | AVC / HEVC Backend | Runtime Requirement |
| --- | --- | --- |
| macOS (Apple Silicon) | VideoToolbox | System hardware encoder/decoder session support |
| Linux / WSL 2 (NVIDIA) | NVENC / NVDEC | Driver libraries `libcuda.so.1` and `libnvidia-encode.so.1` / `libnvcuvid.so.1` |
| Linux (Intel) | oneVPL 2.x | `libvpl.so.2` dispatcher, Intel GPU media runtime (e.g., `libmfx-gen.so.1.2`), and render node access |

On Linux, drivers are loaded dynamically on demand, probing encode and decode per format (preferring NVIDIA, then Intel). When no hardware session is available, `MediaCodecList` omits hardware video codecs and `scrcpy` falls back to its built-in lossless H.264 `I_PCM` encoder.

### Supported Video Scope

- Synchronous `MediaCodec` and NDK `AMediaCodec` for **8-bit SDR 4:2:0** AVC and HEVC Main (even dimensions), with `I420` / `NV12` byte buffers and decoded Android `Surface` output.
- Accepts Annex B, `avcC`, and `hvcC` parameter sets and length-prefixed access units (one complete access unit per input buffer). Encoded output uses Annex B with parameter sets and frame payloads emitted in separate buffers.
- `AMediaFormat` supports scalar types, strings, byte buffers, and crop rectangles.
- Out of scope: 10-bit HDR, DRM-protected surfaces, encoder input `Surface`, asynchronous `MediaCodec` callbacks, and `Image` planes.
- Runtime switches: set `ARTLET_HW_VIDEO=0` to force-disable hardware video backends, or `ARTLET_TRACE_MEDIA=1` to log backend probing, dimensions, timestamps, and `Surface` frame publication.

---

## 2. Compressed Audio Decoding (OpenSL ES & `SoundPool`)

When `ARTLET_AUDIO_DECODING=ON` (default), OpenSL ES (`SLDataFormat_MIME` / `AndroidBufferQueue`) and `android.media.SoundPool` share an in-process compressed audio decoder:

| Format | Linux | macOS |
| --- | --- | --- |
| WAV, FLAC, MP3 | `miniaudio` | AudioToolbox |
| AAC in M4A | `minimp4` + `libxaac` | AudioToolbox |
| ADTS AAC files & `AndroidBufferQueue` frames | `libxaac` | AudioConverter |
| Ogg Vorbis, Ogg Opus | `libogg`, `libvorbis`, `libopusfile`, `libopus` | Same as Linux |
| WebM Opus (mono / stereo) | `nestegg` + `libopus` | Same as Linux |

- Both platforms use `miniaudio` for sample-rate and channel conversion to target PCM formats. Decoders read strictly through bounded `pread` or buffer callbacks—never raw file paths or URLs.
- Validated for AAC-LC (complete access units with explicit channel configuration for ADTS). Linux does not decode ALAC, AMR, or standalone LATM streams.
- **Dependencies & offline builds**: [src/media/codecs/CMakeLists.txt](../src/media/codecs/CMakeLists.txt) pins each codec source archive by version and SHA-256. For offline builds, pass `-DFETCHCONTENT_SOURCE_DIR_ARTLET_<NAME>=/path/to/src` (`MINIAUDIO`, `OPUS`, `OPUSFILE`, `OGG`, `VORBIS`, `NESTEGG`, plus `XAAC` and `MINIMP4` on Linux).
- **Redistribution**: Include the generated `<build-dir>/audio-licenses/` directory alongside binary distributions.
- **PCM-only builds**: Configure with `-DARTLET_AUDIO_DECODING=OFF` to skip downloading and compiling compressed audio libraries while retaining PCM playback, recording, AAudio, and hardware video.
- **Playback volume** combines the player's gain with Android stream volume, stream mute, master mute, and ringer policy. The SDL mixer applies volume changes to queued audio over at most 4 ms. Playback continues while muted. The host's system volume stays unchanged.
- **Streaming AudioTrack buffers** initially hold at least three device periods, converted to source frames. An app can request a smaller active buffer with `setBufferSizeInFrames`. With `--audio off` or no available output device, playback uses a clock at the nominal sample rate.
- **Audio diagnostics** use `ARTLET_TRACE_AUDIO=1`. The trace includes the device period in frames, requested and allocated buffer sizes, effective gain, queued bytes, non-silent sample counts, and underruns. An underrun counts a transition from a full device request to a short one. Initial silence is excluded. When the producer falls behind, the mixer fades into the silent padding over at most 2 ms and ramps back up when data resumes.

---

## 3. Verification

```bash
# Unit tests (bitstream/color/scaling + in-memory audio decoding, no external tools required)
ctest --test-dir build/dev -R "artlet_video_tests|artlet_audio_decoder_tests" --output-on-failure

# End-to-end media routing, SoundPool, and NDK MediaCodec / DRM capability checks
python3 tests/verify_playback_services.py --bin build/dev/artlet --runtime-pack "$ARTLET_RUNTIME_PACK"
python3 tests/verify_soundpool.py --bin build/dev/artlet --runtime-pack "$ARTLET_RUNTIME_PACK" --sdl
python3 tests/verify_ndk_media_drm.py --bin build/dev/artlet --runtime-pack "$ARTLET_RUNTIME_PACK" \
  --ndk "$ANDROID_NDK_ROOT" --arm64 --avc   # omit --avc on hosts without hardware AVC

# Full OpenSL ES multi-codec suite (sample generation uses gst-launch-1.0 + plugins)
python3 tests/opensl_media.py /tmp/artlet-clips
python3 tests/verify_opensl.py --bin build/dev/artlet --runtime-pack "$ARTLET_RUNTIME_PACK" \
  --ndk "$ANDROID_NDK_ROOT" --media-dir /tmp/artlet-clips
```
