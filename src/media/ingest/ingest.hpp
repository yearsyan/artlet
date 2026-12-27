#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace artlet::media::ingest {

enum class VideoCodec : uint8_t {
    Avc = 0,
};

enum class BitstreamFormat : uint8_t {
    LengthPrefixed = 0,
    AnnexB = 1,
};

struct StreamConfig {
    VideoCodec codec = VideoCodec::Avc;
    BitstreamFormat format = BitstreamFormat::LengthPrefixed;
    int nal_length_size = 4;  // 1..4 when format == LengthPrefixed
    std::vector<uint8_t> config;  // ISO avcC record or Annex-B parameter sets
};

struct AccessUnit {
    uint64_t session_id = 0;
    int64_t pts_us = 0;
    int64_t dts_us = 0;
    int64_t received_ns = 0;
    int nal_length_size = 4;
    bool is_idr = false;
    std::vector<uint8_t> data;
    std::vector<uint8_t> inline_sps;
    std::vector<uint8_t> inline_pps;
};

// Protocol-independent ingest sink boundary so RTMP (Phase 1) and future RTSP/WebRTC
// transports share the same slot ownership, decoder worker, and fallback machinery.
class IngestSink {
public:
    virtual ~IngestSink() = default;

    // Attempts to acquire exclusive publisher ownership for camera slot (0 = back, 1 = front).
    // Returns false (with a human-readable rejection reason) if the slot is disabled or busy.
    virtual bool try_acquire_slot(int32_t slot_id,
                                  uint64_t session_id,
                                  const std::string& peer_addr,
                                  std::string* reject_reason) = 0;

    // Delivers codec configuration (e.g., ISO avcC sequence header).
    virtual void on_stream_config(int32_t slot_id,
                                  uint64_t session_id,
                                  StreamConfig config) = 0;

    // Delivers one validated compressed video access unit.
    virtual void on_access_unit(int32_t slot_id,
                                uint64_t session_id,
                                AccessUnit au) = 0;

    // Releases publisher ownership on graceful unpublish, disconnect, or protocol error.
    virtual void on_stream_end(int32_t slot_id, uint64_t session_id) = 0;
};

}  // namespace artlet::media::ingest
