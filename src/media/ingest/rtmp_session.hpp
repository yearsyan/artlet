#pragma once

#include "media/ingest/amf0.hpp"
#include "media/ingest/ingest.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace artlet::media::ingest {

// Publish-only RTMP 1.0 server state machine for one TCP connection.
// Strictly decoupled from sockets so it can be driven by any nonblocking event loop.
class RtmpSession {
public:
    RtmpSession(uint64_t session_id,
                std::string peer_addr,
                IngestSink& sink,
                int64_t created_ns);
    ~RtmpSession();

    RtmpSession(const RtmpSession&) = delete;
    RtmpSession& operator=(const RtmpSession&) = delete;

    // Feeds incoming TCP bytes. Returns false if the connection must be closed
    // (after flushing any queued error response when close_after_flush() is set).
    bool on_bytes(std::span<const uint8_t> data, int64_t now_ns);

    // Checks handshake, publish, and no-video inactivity deadlines.
    bool is_timed_out(int64_t now_ns) const;

    // Outgoing bytes buffered for the socket writer.
    bool has_outgoing() const { return out_pos_ < out_buf_.size(); }
    std::span<const uint8_t> outgoing_span() const;
    void consume_outgoing(size_t n);

    bool should_close() const { return closed_ || (close_after_flush_ && !has_outgoing()); }
    bool wants_read() const { return !closed_ && !close_after_flush_; }
    bool is_publishing() const { return publishing_slot_ >= 0; }
    int32_t publishing_slot() const { return publishing_slot_; }
    uint64_t session_id() const { return session_id_; }
    const std::string& peer_addr() const { return peer_addr_; }

    // Explicitly terminates the session and releases any owned camera slot.
    void close();

private:
    enum class State : uint8_t {
        WaitC0C1 = 0,
        WaitC2,
        Streaming,
    };

    struct ChunkStream {
        bool initialized = false;
        bool in_progress = false;
        bool has_ext_ts = false;
        bool discard_payload = false;
        uint8_t last_fmt = 0;
        uint32_t timestamp = 0;
        uint32_t timestamp_delta = 0;
        uint32_t msg_len = 0;
        uint8_t msg_type = 0;
        uint32_t msg_stream_id = 0;
        uint32_t bytes_received = 0;
        size_t reserved_bytes = 0;
        std::vector<uint8_t> payload;
    };

    bool process_handshake();
    bool process_chunks(int64_t now_ns);
    void release_chunk_stream_buffer(ChunkStream& cs, bool force_shrink);
    bool dispatch_message(uint8_t msg_type,
                          uint32_t msg_stream_id,
                          uint32_t timestamp_ms,
                          std::span<const uint8_t> payload,
                          int64_t now_ns);
    bool handle_control_message(uint8_t msg_type, std::span<const uint8_t> payload);
    bool handle_amf0_command(uint32_t msg_stream_id, std::span<const uint8_t> payload, int64_t now_ns);
    bool handle_video_message(uint32_t msg_stream_id,
                              uint32_t timestamp_ms,
                              std::span<const uint8_t> payload,
                              int64_t now_ns);

    bool queue_rtmp_message(uint32_t csid,
                            uint8_t msg_type,
                            uint32_t msg_stream_id,
                            std::span<const uint8_t> payload);
    bool send_window_ack_size(uint32_t size);
    bool send_set_peer_bandwidth(uint32_t size, uint8_t limit_type);
    bool send_set_chunk_size(uint32_t size);
    bool send_acknowledgement(uint32_t seq_bytes);
    bool send_user_control(uint16_t event_type, uint32_t param);
    bool send_amf0_command(uint32_t csid,
                           uint32_t msg_stream_id,
                           std::span<const amf0::Value> args);
    bool check_rate_limit(size_t bytes_added, int64_t now_ns);
    void release_slot();

    uint64_t session_id_ = 0;
    std::string peer_addr_;
    IngestSink& sink_;
    State state_ = State::WaitC0C1;
    bool closed_ = false;
    bool close_after_flush_ = false;
    bool connected_ = false;

    int64_t created_ns_ = 0;
    int64_t handshake_done_ns_ = 0;
    int64_t publish_start_ns_ = 0;
    int64_t last_video_ns_ = 0;

    // Rate limiter (~25 Mbps sustained, 4 MiB burst).
    int64_t rate_window_start_ns_ = 0;
    size_t rate_window_bytes_ = 0;

    uint32_t in_chunk_size_ = 128;
    uint32_t out_chunk_size_ = 128;
    uint32_t peer_window_ack_size_ = 2'500'000;
    uint64_t bytes_received_total_ = 0;
    uint64_t last_ack_sent_ = 0;

    int32_t publishing_slot_ = -1;
    uint32_t publishing_stream_id_ = 0;
    std::string publishing_key_;
    uint32_t next_stream_id_ = 1;
    int avc_nal_length_size_ = 0;
    bool has_video_ts_ = false;
    uint32_t last_video_ts32_ = 0;
    int64_t unwrapped_dts_ms_ = 0;

    std::vector<uint8_t> in_buf_;
    size_t in_pos_ = 0;
    std::vector<uint8_t> out_buf_;
    size_t out_pos_ = 0;

    std::unordered_map<uint32_t, ChunkStream> chunk_streams_;
    size_t total_reserved_bytes_ = 0;
};

}  // namespace artlet::media::ingest
