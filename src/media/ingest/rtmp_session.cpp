#include "media/ingest/rtmp_session.hpp"

#include "media/ingest/amf0.hpp"
#include "media/video_native.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <string_view>

namespace artlet::media::ingest {
namespace {

constexpr uint8_t kRtmpVersion = 3;
constexpr size_t kHandshakeBodyLen = 1536;

constexpr uint32_t kMaxInChunkSize = 1024u * 1024u;        // 1 MiB
constexpr uint32_t kServerOutChunkSize = 4096u;
constexpr uint32_t kServerWindowAckSize = 2'500'000u;
constexpr size_t kMaxChunkStreams = 16u;
constexpr size_t kMaxControlMsgBytes = 1024u;
constexpr size_t kMaxCommandMsgBytes = 64u * 1024u;
constexpr size_t kMaxAudioMsgBytes = 1024u * 1024u;
constexpr size_t kMaxVideoPayloadBytes = 4u * 1024u * 1024u;  // 4 MiB
constexpr size_t kMaxVideoMsgBytes = kMaxVideoPayloadBytes + 16u;
constexpr size_t kMaxAvccBytes = 64u * 1024u;
constexpr size_t kMaxAggregateBufferedBytes = 8u * 1024u * 1024u;  // 8 MiB
constexpr size_t kMaxInBufferBytes = 5u * 1024u * 1024u;
constexpr size_t kMaxOutBufferBytes = 256u * 1024u;
constexpr int kMaxNalsPerAu = 256;

// Deadlines in nanoseconds.
constexpr int64_t kHandshakeDeadlineNs = 5LL * 1'000'000'000LL;   // 5 s
constexpr int64_t kPublishDeadlineNs = 10LL * 1'000'000'000LL;    // 10 s
constexpr int64_t kNoVideoDeadlineNs = 10LL * 1'000'000'000LL;    // 10 s

// Bitrate / burst guard (~25 Mbps sustained => ~3.2 MiB/s, allow 8 MiB per 2s window for keyframe bursts).
constexpr int64_t kRateWindowNs = 2LL * 1'000'000'000LL;
constexpr size_t kMaxBytesPerRateWindow = 10u * 1024u * 1024u;

constexpr uint8_t kMsgSetChunkSize = 1;
constexpr uint8_t kMsgAbort = 2;
constexpr uint8_t kMsgAck = 3;
constexpr uint8_t kMsgUserControl = 4;
constexpr uint8_t kMsgWindowAckSize = 5;
constexpr uint8_t kMsgSetPeerBandwidth = 6;
constexpr uint8_t kMsgAudio = 8;
constexpr uint8_t kMsgVideo = 9;
constexpr uint8_t kMsgAmf3Data = 15;
constexpr uint8_t kMsgAmf3Command = 17;
constexpr uint8_t kMsgAmf0Data = 18;
constexpr uint8_t kMsgAmf0Command = 20;

constexpr uint16_t kUserCtrlStreamBegin = 0;
constexpr uint16_t kUserCtrlPingRequest = 6;
constexpr uint16_t kUserCtrlPingResponse = 7;

inline uint32_t read_be24(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 16) |
           (static_cast<uint32_t>(p[1]) << 8) |
           static_cast<uint32_t>(p[2]);
}

inline uint32_t read_be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

inline uint32_t read_le32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

inline void append_be24(std::vector<uint8_t>& dst, uint32_t v) {
    dst.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    dst.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    dst.push_back(static_cast<uint8_t>(v & 0xFFu));
}

inline void append_be32(std::vector<uint8_t>& dst, uint32_t v) {
    dst.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
    dst.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    dst.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    dst.push_back(static_cast<uint8_t>(v & 0xFFu));
}

inline void append_le32(std::vector<uint8_t>& dst, uint32_t v) {
    dst.push_back(static_cast<uint8_t>(v & 0xFFu));
    dst.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    dst.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    dst.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
}

std::string trim_slashes(std::string_view s) {
    while (!s.empty() && s.front() == '/') s.remove_prefix(1);
    while (!s.empty() && s.back() == '/') s.remove_suffix(1);
    return std::string(s);
}

bool is_control_msg(uint8_t t) {
    return t >= 1 && t <= 6;
}

size_t max_msg_len_for_type(uint8_t msg_type, bool* out_discard) {
    *out_discard = false;
    if (is_control_msg(msg_type)) return kMaxControlMsgBytes;
    if (msg_type == kMsgVideo) return kMaxVideoMsgBytes;
    if (msg_type == kMsgAmf0Command || msg_type == kMsgAmf3Command) return kMaxCommandMsgBytes;
    if (msg_type == kMsgAudio) {
        *out_discard = true;
        return kMaxAudioMsgBytes;
    }
    if (msg_type == kMsgAmf0Data || msg_type == kMsgAmf3Data) {
        *out_discard = true;
        return kMaxCommandMsgBytes;
    }
    *out_discard = true;
    return kMaxCommandMsgBytes;
}

}  // namespace

RtmpSession::RtmpSession(uint64_t session_id,
                         std::string peer_addr,
                         IngestSink& sink,
                         int64_t created_ns)
    : session_id_(session_id),
      peer_addr_(std::move(peer_addr)),
      sink_(sink),
      created_ns_(created_ns),
      rate_window_start_ns_(created_ns) {}

RtmpSession::~RtmpSession() {
    release_slot();
}

std::span<const uint8_t> RtmpSession::outgoing_span() const {
    if (out_pos_ >= out_buf_.size()) return {};
    return {out_buf_.data() + out_pos_, out_buf_.size() - out_pos_};
}

void RtmpSession::consume_outgoing(size_t n) {
    out_pos_ = std::min(out_buf_.size(), out_pos_ + n);
    if (out_pos_ == out_buf_.size()) {
        out_buf_.clear();
        out_pos_ = 0;
    } else if (out_pos_ >= 4096u) {
        out_buf_.erase(out_buf_.begin(), out_buf_.begin() + static_cast<std::ptrdiff_t>(out_pos_));
        out_pos_ = 0;
    }
}

void RtmpSession::release_slot() {
    if (publishing_slot_ >= 0) {
        const int32_t slot = publishing_slot_;
        publishing_slot_ = -1;
        publishing_stream_id_ = 0;
        publishing_key_.clear();
        sink_.on_stream_end(slot, session_id_);
    }
}

void RtmpSession::release_chunk_stream_buffer(ChunkStream& cs, bool force_shrink) {
    if (total_reserved_bytes_ >= cs.reserved_bytes) {
        total_reserved_bytes_ -= cs.reserved_bytes;
    } else {
        total_reserved_bytes_ = 0;
    }
    cs.reserved_bytes = 0;
    cs.bytes_received = 0;
    cs.in_progress = false;
    cs.payload.clear();
    if (force_shrink || cs.payload.capacity() > 256u * 1024u) {
        std::vector<uint8_t>().swap(cs.payload);
    }
}

void RtmpSession::close() {
    closed_ = true;
    for (auto& [id, cs] : chunk_streams_) {
        (void)id;
        release_chunk_stream_buffer(cs, /*force_shrink=*/true);
    }
    release_slot();
}

bool RtmpSession::is_timed_out(int64_t now_ns) const {
    if (closed_) return true;
    if (state_ != State::Streaming) {
        return (now_ns - created_ns_) > kHandshakeDeadlineNs;
    }
    if (publishing_slot_ < 0) {
        const int64_t base = handshake_done_ns_ > 0 ? handshake_done_ns_ : created_ns_;
        return (now_ns - base) > kPublishDeadlineNs;
    }
    const int64_t last_activity = last_video_ns_ > 0 ? last_video_ns_ : publish_start_ns_;
    return (now_ns - last_activity) > kNoVideoDeadlineNs;
}

bool RtmpSession::check_rate_limit(size_t bytes_added, int64_t now_ns) {
    if (now_ns - rate_window_start_ns_ >= kRateWindowNs) {
        rate_window_start_ns_ = now_ns;
        rate_window_bytes_ = 0;
    }
    if (rate_window_bytes_ > kMaxBytesPerRateWindow - std::min(bytes_added, kMaxBytesPerRateWindow)) {
        return false;
    }
    rate_window_bytes_ += bytes_added;
    return rate_window_bytes_ <= kMaxBytesPerRateWindow;
}

bool RtmpSession::on_bytes(std::span<const uint8_t> data, int64_t now_ns) {
    if (closed_ || close_after_flush_) return !closed_;
    if (data.empty()) return true;

    if (!check_rate_limit(data.size(), now_ns)) {
        close();
        return false;
    }

    const size_t buffered = in_buf_.size() - in_pos_;
    if (buffered + data.size() > kMaxInBufferBytes) {
        close();
        return false;
    }
    in_buf_.insert(in_buf_.end(), data.begin(), data.end());
    bytes_received_total_ += data.size();

    bool ok = true;
    if (state_ != State::Streaming) {
        ok = process_handshake();
        if (ok && state_ == State::Streaming) {
            handshake_done_ns_ = now_ns;
        }
    }
    if (ok && state_ == State::Streaming && !closed_ && !close_after_flush_) {
        ok = process_chunks(now_ns);
    }

    if (ok && state_ == State::Streaming && !closed_ && !close_after_flush_ &&
        peer_window_ack_size_ > 0) {
        // Respect any negotiated Window Ack Size (including small windows < 64 KiB).
        const uint64_t ack_step = std::max<uint64_t>(1u, peer_window_ack_size_ / 2u);
        if (bytes_received_total_ >= last_ack_sent_ + ack_step) {
            last_ack_sent_ = bytes_received_total_;
            ok = send_acknowledgement(static_cast<uint32_t>(bytes_received_total_ & 0xFFFFFFFFu));
        }
    }

    if (in_pos_ == in_buf_.size()) {
        in_buf_.clear();
        in_pos_ = 0;
    } else if (in_pos_ >= 4096u) {
        in_buf_.erase(in_buf_.begin(), in_buf_.begin() + static_cast<std::ptrdiff_t>(in_pos_));
        in_pos_ = 0;
    }

    if (!ok) {
        close();
        return false;
    }
    return true;
}

bool RtmpSession::process_handshake() {
    if (state_ == State::WaitC0C1) {
        const size_t avail = in_buf_.size() - in_pos_;
        if (avail < 1u + kHandshakeBodyLen) return true;
        if (in_buf_[in_pos_] != kRtmpVersion) {
            return false;
        }
        const uint8_t* c1 = in_buf_.data() + in_pos_ + 1u;

        if ((out_buf_.size() - out_pos_) + 1u + 2u * kHandshakeBodyLen > kMaxOutBufferBytes) {
            return false;
        }
        // Simple handshake: S0 (0x03) + S1 (zero version + deterministic bytes) + S2 (echo of C1).
        out_buf_.push_back(kRtmpVersion);
        const size_t s1_start = out_buf_.size();
        out_buf_.resize(s1_start + kHandshakeBodyLen, 0);
        for (size_t i = 8; i < kHandshakeBodyLen; ++i) {
            out_buf_[s1_start + i] = static_cast<uint8_t>((i * 31u + 0x5Au) & 0xFFu);
        }
        out_buf_.insert(out_buf_.end(), c1, c1 + kHandshakeBodyLen);

        in_pos_ += 1u + kHandshakeBodyLen;
        state_ = State::WaitC2;
    }

    if (state_ == State::WaitC2) {
        const size_t avail = in_buf_.size() - in_pos_;
        if (avail < kHandshakeBodyLen) return true;
        in_pos_ += kHandshakeBodyLen;
        state_ = State::Streaming;
    }
    return true;
}

bool RtmpSession::process_chunks(int64_t now_ns) {
    while (!closed_ && !close_after_flush_) {
        const size_t avail = in_buf_.size() - in_pos_;
        if (avail == 0) break;
        const uint8_t* p = in_buf_.data() + in_pos_;

        const uint8_t fmt = (p[0] >> 6) & 0x03u;
        uint32_t csid = p[0] & 0x3Fu;
        size_t hdr_len = 1;
        if (csid == 0) {
            if (avail < 2) break;
            csid = 64u + p[1];
            hdr_len = 2;
        } else if (csid == 1) {
            if (avail < 3) break;
            csid = 64u + p[1] + 256u * static_cast<uint32_t>(p[2]);
            hdr_len = 3;
        }

        auto it = chunk_streams_.find(csid);
        if (it == chunk_streams_.end()) {
            if (fmt != 0 || chunk_streams_.size() >= kMaxChunkStreams) {
                return false;
            }
        }
        const ChunkStream* existing = (it != chunk_streams_.end()) ? &it->second : nullptr;
        if (fmt != 0 && (!existing || !existing->initialized)) {
            return false;
        }

        size_t msg_hdr_len = 0;
        if (fmt == 0) msg_hdr_len = 11;
        else if (fmt == 1) msg_hdr_len = 7;
        else if (fmt == 2) msg_hdr_len = 3;

        if (avail < hdr_len + msg_hdr_len) break;

        uint32_t raw_ts = 0;
        uint32_t msg_len = existing ? existing->msg_len : 0;
        uint8_t msg_type = existing ? existing->msg_type : 0;
        uint32_t msg_stream_id = existing ? existing->msg_stream_id : 0;
        bool need_ext_ts = false;

        if (fmt == 0) {
            raw_ts = read_be24(p + hdr_len);
            msg_len = read_be24(p + hdr_len + 3);
            msg_type = p[hdr_len + 6];
            msg_stream_id = read_le32(p + hdr_len + 7);
            need_ext_ts = (raw_ts == 0xFFFFFFu);
        } else if (fmt == 1) {
            raw_ts = read_be24(p + hdr_len);
            msg_len = read_be24(p + hdr_len + 3);
            msg_type = p[hdr_len + 6];
            need_ext_ts = (raw_ts == 0xFFFFFFu);
        } else if (fmt == 2) {
            raw_ts = read_be24(p + hdr_len);
            need_ext_ts = (raw_ts == 0xFFFFFFu);
        } else {
            need_ext_ts = existing->has_ext_ts;
        }

        const size_t total_hdr_len = hdr_len + msg_hdr_len + (need_ext_ts ? 4u : 0u);
        if (avail < total_hdr_len) break;

        uint32_t ext_ts = 0;
        if (need_ext_ts) {
            ext_ts = read_be32(p + hdr_len + msg_hdr_len);
        }

        const bool starting_new_msg = (!existing || !existing->in_progress);
        bool discard = false;
        const size_t max_len = max_msg_len_for_type(msg_type, &discard);
        if (msg_len > max_len) {
            return false;
        }

        const uint32_t already = starting_new_msg ? 0u : existing->bytes_received;
        if (already > msg_len) return false;
        const uint32_t remaining = msg_len - already;
        const uint32_t chunk_payload = std::min<uint32_t>(remaining, in_chunk_size_);
        if (avail < total_hdr_len + chunk_payload) break;

        // Commit chunk state now that the entire chunk is available.
        ChunkStream& cs = chunk_streams_[csid];
        if (starting_new_msg) {
            if (!discard && msg_len > 0) {
                if (msg_len > kMaxAggregateBufferedBytes ||
                    total_reserved_bytes_ > kMaxAggregateBufferedBytes - msg_len) {
                    return false;
                }
            }
            cs.initialized = true;
            cs.msg_len = msg_len;
            cs.msg_type = msg_type;
            cs.msg_stream_id = msg_stream_id;
            cs.bytes_received = 0;
            cs.discard_payload = discard;
            cs.payload.clear();
            if (fmt == 0) {
                cs.last_fmt = 0;
                cs.has_ext_ts = need_ext_ts;
                cs.timestamp = need_ext_ts ? ext_ts : raw_ts;
                // Per RTMP 1.0 §5.3.1.2.4, a Type 3 chunk starting a new message directly
                // after a Type 0 chunk inherits the Type 0 timestamp as its delta.
                cs.timestamp_delta = cs.timestamp;
            } else if (fmt == 1 || fmt == 2) {
                cs.last_fmt = fmt;
                cs.has_ext_ts = need_ext_ts;
                cs.timestamp_delta = need_ext_ts ? ext_ts : raw_ts;
                cs.timestamp += cs.timestamp_delta;
            } else {
                // fmt == 3 starting a new message advances by the inherited delta.
                if (cs.has_ext_ts) {
                    cs.timestamp_delta = ext_ts;
                }
                cs.timestamp += cs.timestamp_delta;
            }
            if (!cs.discard_payload && msg_len > 0) {
                cs.reserved_bytes = msg_len;
                total_reserved_bytes_ += msg_len;
                cs.payload.reserve(msg_len);
            } else {
                cs.reserved_bytes = 0;
            }
            cs.in_progress = (msg_len > 0);
        } else {
            // Continuation chunk: must not change framing incompatibly.
            if (fmt != 3 && (msg_len != cs.msg_len || msg_type != cs.msg_type)) {
                return false;
            }
        }

        const uint8_t* payload_ptr = p + total_hdr_len;
        if (!cs.discard_payload && chunk_payload > 0) {
            cs.payload.insert(cs.payload.end(), payload_ptr, payload_ptr + chunk_payload);
        }
        cs.bytes_received += chunk_payload;
        in_pos_ += total_hdr_len + chunk_payload;

        if (cs.bytes_received == cs.msg_len) {
            const uint8_t done_type = cs.msg_type;
            const uint32_t done_stream_id = cs.msg_stream_id;
            const uint32_t done_ts = cs.timestamp;
            const bool done_discard = cs.discard_payload;
            std::vector<uint8_t> completed;
            if (!done_discard) {
                completed.swap(cs.payload);
            }
            release_chunk_stream_buffer(cs, /*force_shrink=*/false);
            if (!done_discard) {
                if (!dispatch_message(done_type, done_stream_id, done_ts, completed, now_ns)) {
                    return false;
                }
            }
        }
    }
    return true;
}

bool RtmpSession::dispatch_message(uint8_t msg_type,
                                   uint32_t msg_stream_id,
                                   uint32_t timestamp_ms,
                                   std::span<const uint8_t> payload,
                                   int64_t now_ns) {
    if (is_control_msg(msg_type)) {
        return handle_control_message(msg_type, payload);
    }
    if (msg_type == kMsgAmf0Command) {
        return handle_amf0_command(msg_stream_id, payload, now_ns);
    }
    if (msg_type == kMsgAmf3Command) {
        if (payload.empty() || payload[0] != 0x00) return false;
        return handle_amf0_command(msg_stream_id, payload.subspan(1), now_ns);
    }
    if (msg_type == kMsgVideo) {
        return handle_video_message(msg_stream_id, timestamp_ms, payload, now_ns);
    }
    return true;
}

bool RtmpSession::handle_control_message(uint8_t msg_type, std::span<const uint8_t> payload) {
    switch (msg_type) {
        case kMsgSetChunkSize: {
            if (payload.size() < 4) return false;
            const uint32_t raw = read_be32(payload.data());
            if ((raw & 0x80000000u) != 0) return false;
            if (raw == 0 || raw > kMaxInChunkSize) return false;
            in_chunk_size_ = raw;
            return true;
        }
        case kMsgAbort: {
            if (payload.size() < 4) return false;
            const uint32_t target_csid = read_be32(payload.data());
            auto it = chunk_streams_.find(target_csid);
            if (it != chunk_streams_.end()) {
                release_chunk_stream_buffer(it->second, /*force_shrink=*/true);
            }
            return true;
        }
        case kMsgAck:
            return true;
        case kMsgUserControl: {
            if (payload.size() < 2) return false;
            const uint16_t event_type =
                static_cast<uint16_t>((static_cast<uint16_t>(payload[0]) << 8) | payload[1]);
            if (event_type == kUserCtrlPingRequest) {
                if (payload.size() < 6) return false;
                const uint32_t ping_ts = read_be32(payload.data() + 2);
                return send_user_control(kUserCtrlPingResponse, ping_ts);
            }
            return true;
        }
        case kMsgWindowAckSize: {
            if (payload.size() < 4) return false;
            peer_window_ack_size_ = read_be32(payload.data());
            return true;
        }
        case kMsgSetPeerBandwidth:
            return payload.size() >= 5;
        default:
            return true;
    }
}

bool RtmpSession::handle_amf0_command(uint32_t msg_stream_id,
                                      std::span<const uint8_t> payload,
                                      int64_t now_ns) {
    std::vector<amf0::Value> args;
    if (!amf0::decode_values(payload, &args) || args.size() < 2 ||
        !args[0].is_string() || !args[1].is_number()) {
        return false;
    }

    const std::string& cmd = args[0].string_val;
    const double tx_id = args[1].number_val;

    if (cmd == "connect") {
        if (connected_ || args.size() < 3 || !args[2].is_object()) {
            return false;
        }
        std::string app;
        if (const auto* prop = args[2].find_property("app"); prop && prop->is_string()) {
            app = prop->string_val;
            const size_t q = app.find('?');
            if (q != std::string::npos) app.resize(q);
            app = trim_slashes(app);
        }
        if (app != "live") {
            const amf0::Value err_reply[] = {
                amf0::Value::make_string("_error"),
                amf0::Value::make_number(tx_id),
                amf0::Value::make_null(),
                amf0::Value::make_object({
                    {"level", amf0::Value::make_string("error")},
                    {"code", amf0::Value::make_string("NetConnection.Connect.Rejected")},
                    {"description", amf0::Value::make_string("Expected RTMP application 'live'")},
                }),
            };
            (void)send_amf0_command(3, 0, err_reply);
            close_after_flush_ = true;
            return true;
        }

        connected_ = true;
        if (!send_window_ack_size(kServerWindowAckSize) ||
            !send_set_peer_bandwidth(kServerWindowAckSize, 2) ||
            !send_set_chunk_size(kServerOutChunkSize) ||
            !send_user_control(kUserCtrlStreamBegin, 0)) {
            return false;
        }
        out_chunk_size_ = kServerOutChunkSize;

        const amf0::Value ok_reply[] = {
            amf0::Value::make_string("_result"),
            amf0::Value::make_number(tx_id),
            amf0::Value::make_object({
                {"fmsVer", amf0::Value::make_string("FMS/3,0,1,123")},
                {"capabilities", amf0::Value::make_number(31.0)},
            }),
            amf0::Value::make_object({
                {"level", amf0::Value::make_string("status")},
                {"code", amf0::Value::make_string("NetConnection.Connect.Success")},
                {"description", amf0::Value::make_string("Connection succeeded.")},
                {"objectEncoding", amf0::Value::make_number(0.0)},
            }),
        };
        return send_amf0_command(3, 0, ok_reply);
    }

    if (!connected_) {
        return false;
    }

    if (cmd == "releaseStream") {
        if (tx_id > 0.0) {
            const amf0::Value reply[] = {
                amf0::Value::make_string("_result"),
                amf0::Value::make_number(tx_id),
                amf0::Value::make_null(),
                amf0::Value::make_null(),
            };
            return send_amf0_command(3, 0, reply);
        }
        return true;
    }

    if (cmd == "FCPublish") {
        std::string key;
        if (args.size() >= 4 && args[3].is_string()) {
            key = args[3].string_val;
        }
        if (tx_id > 0.0) {
            const amf0::Value reply[] = {
                amf0::Value::make_string("_result"),
                amf0::Value::make_number(tx_id),
                amf0::Value::make_null(),
                amf0::Value::make_null(),
            };
            if (!send_amf0_command(3, 0, reply)) return false;
        }
        const amf0::Value notify[] = {
            amf0::Value::make_string("onFCPublish"),
            amf0::Value::make_number(0.0),
            amf0::Value::make_null(),
            amf0::Value::make_object({
                {"code", amf0::Value::make_string("NetStream.Publish.Start")},
                {"description", amf0::Value::make_string(key)},
            }),
        };
        return send_amf0_command(3, 0, notify);
    }

    if (cmd == "createStream") {
        const uint32_t sid = next_stream_id_++;
        const amf0::Value reply[] = {
            amf0::Value::make_string("_result"),
            amf0::Value::make_number(tx_id),
            amf0::Value::make_null(),
            amf0::Value::make_number(static_cast<double>(sid)),
        };
        return send_amf0_command(3, 0, reply);
    }

    if (cmd == "publish") {
        if (publishing_slot_ >= 0 || args.size() < 4 || !args[3].is_string()) {
            return false;
        }
        const uint32_t sid = (msg_stream_id != 0) ? msg_stream_id : 1u;
        const std::string key = trim_slashes(args[3].string_val);
        int32_t slot_id = -1;
        if (key == "back") slot_id = 0;
        else if (key == "front") slot_id = 1;

        std::string reject_reason;
        if (slot_id < 0) {
            reject_reason = "Unknown stream key (expected 'back' or 'front')";
        } else if (!sink_.try_acquire_slot(slot_id, session_id_, peer_addr_, &reject_reason)) {
            if (reject_reason.empty()) reject_reason = "Camera slot unavailable";
        }

        if (!reject_reason.empty()) {
            const amf0::Value err_status[] = {
                amf0::Value::make_string("onStatus"),
                amf0::Value::make_number(0.0),
                amf0::Value::make_null(),
                amf0::Value::make_object({
                    {"level", amf0::Value::make_string("error")},
                    {"code", amf0::Value::make_string("NetStream.Publish.BadName")},
                    {"description", amf0::Value::make_string(reject_reason)},
                }),
            };
            (void)send_amf0_command(5, sid, err_status);
            close_after_flush_ = true;
            return true;
        }

        publishing_slot_ = slot_id;
        publishing_stream_id_ = sid;
        publishing_key_ = key;
        publish_start_ns_ = now_ns;
        if (!send_user_control(kUserCtrlStreamBegin, sid)) return false;

        const amf0::Value ok_status[] = {
            amf0::Value::make_string("onStatus"),
            amf0::Value::make_number(0.0),
            amf0::Value::make_null(),
            amf0::Value::make_object({
                {"level", amf0::Value::make_string("status")},
                {"code", amf0::Value::make_string("NetStream.Publish.Start")},
                {"description", amf0::Value::make_string("Publishing " + key)},
            }),
        };
        return send_amf0_command(5, sid, ok_status);
    }

    if (cmd == "FCUnpublish" || cmd == "deleteStream" || cmd == "closeStream") {
        bool matches_published = false;
        if (publishing_slot_ >= 0) {
            if (cmd == "deleteStream") {
                if (args.size() >= 4 && args[3].is_number()) {
                    const double target_id = args[3].number_val;
                    matches_published = (target_id > 0.0 &&
                                         static_cast<uint32_t>(target_id) == publishing_stream_id_);
                } else {
                    matches_published = (msg_stream_id == 0 || msg_stream_id == publishing_stream_id_);
                }
            } else if (cmd == "closeStream") {
                matches_published = (msg_stream_id == 0 || msg_stream_id == publishing_stream_id_);
            } else {
                // FCUnpublish(tx, null, streamName)
                if (args.size() >= 4 && args[3].is_string()) {
                    matches_published = (trim_slashes(args[3].string_val) == publishing_key_);
                } else {
                    matches_published = true;
                }
            }
        }
        if (tx_id > 0.0) {
            const amf0::Value reply[] = {
                amf0::Value::make_string("_result"),
                amf0::Value::make_number(tx_id),
                amf0::Value::make_null(),
                amf0::Value::make_null(),
            };
            (void)send_amf0_command(3, 0, reply);
        }
        if (matches_published) {
            release_slot();
            close_after_flush_ = true;
        }
        return true;
    }

    if (cmd == "play") {
        // Publish-only ingest server: reject playback clients immediately.
        const amf0::Value err_status[] = {
            amf0::Value::make_string("onStatus"),
            amf0::Value::make_number(0.0),
            amf0::Value::make_null(),
            amf0::Value::make_object({
                {"level", amf0::Value::make_string("error")},
                {"code", amf0::Value::make_string("NetStream.Play.Failed")},
                {"description", amf0::Value::make_string("Artlet RTMP ingest is publish-only")},
            }),
        };
        (void)send_amf0_command(5, msg_stream_id ? msg_stream_id : 1u, err_status);
        close_after_flush_ = true;
        return true;
    }

    if (cmd == "_checkbw") {
        const amf0::Value reply[] = {
            amf0::Value::make_string("onBWDone"),
            amf0::Value::make_number(0.0),
            amf0::Value::make_null(),
        };
        return send_amf0_command(3, 0, reply);
    }

    // Respond cleanly to any other harmless client query that expects a transaction reply.
    if (tx_id > 0.0) {
        const amf0::Value reply[] = {
            amf0::Value::make_string("_result"),
            amf0::Value::make_number(tx_id),
            amf0::Value::make_null(),
            amf0::Value::make_null(),
        };
        return send_amf0_command(3, 0, reply);
    }
    return true;
}

bool RtmpSession::handle_video_message(uint32_t msg_stream_id,
                                       uint32_t timestamp_ms,
                                       std::span<const uint8_t> payload,
                                       int64_t now_ns) {
    if (publishing_slot_ < 0 || msg_stream_id != publishing_stream_id_ || payload.empty()) {
        return true;
    }

    const uint8_t header = payload[0];
    // Enhanced RTMP (ExHeader bit 7 set, e.g. HEVC/AV1) is not supported in Phase 1.
    if ((header & 0x80u) != 0) {
        return false;
    }
    const uint8_t frame_type = (header >> 4) & 0x0Fu;
    const uint8_t codec_id = header & 0x0Fu;
    if (frame_type == 5) {
        // Video info / command frame (e.g., seek markers); ignore.
        return true;
    }
    if (codec_id != 7) {
        // Phase 1 supports AVC (H.264) only.
        return false;
    }
    if (payload.size() < 5) {
        return false;
    }

    const uint8_t avc_packet_type = payload[1];
    int32_t cts_ms = static_cast<int32_t>(read_be24(payload.data() + 2));
    if ((cts_ms & 0x00800000) != 0) {
        cts_ms |= ~0x00FFFFFF;  // Sign-extend 24-bit composition time offset.
    }
    const auto body = payload.subspan(5);

    if (avc_packet_type == 0) {
        // AVC Sequence Header (ISO avcC).
        if (body.size() < 7 || body.size() > kMaxAvccBytes || body[0] != 1) {
            return false;
        }
        int length_size = 0;
        Buffer normalized;
        if (!normalize_config(/*hevc=*/false, body, length_size, normalized) ||
            length_size < 1 || length_size > 4) {
            return false;
        }
        bool has_sps = false;
        bool has_pps = false;
        for (auto nal : units(normalized)) {
            const int nt = nal_type(/*hevc=*/false, nal);
            if (nt == 7) has_sps = true;
            else if (nt == 8) has_pps = true;
        }
        if (!has_sps || !has_pps) {
            return false;
        }

        avc_nal_length_size_ = length_size;
        last_video_ns_ = now_ns;

        StreamConfig cfg;
        cfg.codec = VideoCodec::Avc;
        cfg.format = BitstreamFormat::LengthPrefixed;
        cfg.nal_length_size = length_size;
        cfg.config.assign(body.begin(), body.end());
        sink_.on_stream_config(publishing_slot_, session_id_, std::move(cfg));
        return true;
    }

    if (avc_packet_type == 2) {
        // AVC End of Sequence.
        return true;
    }

    if (avc_packet_type != 1) {
        return false;
    }

    // AVC NALU Access Unit.
    if (avc_nal_length_size_ < 1 || avc_nal_length_size_ > 4) {
        // Ignore video frames arriving before the initial avcC sequence header.
        return true;
    }
    if (body.empty() || body.size() > kMaxVideoPayloadBytes) {
        return false;
    }

    // Strictly validate length-prefixed NALU framing and inspect real H.264 NAL types
    // (never trust FLV frame_type == 1 alone for IDR recovery).
    size_t pos = 0;
    int nal_count = 0;
    bool has_idr = false;
    bool has_vcl = false;
    std::vector<uint8_t> inline_sps;
    std::vector<uint8_t> inline_pps;
    while (pos < body.size()) {
        if (++nal_count > kMaxNalsPerAu) return false;
        if (body.size() - pos < static_cast<size_t>(avc_nal_length_size_)) return false;
        size_t nlen = 0;
        for (int i = 0; i < avc_nal_length_size_; ++i) {
            nlen = (nlen << 8) | static_cast<size_t>(body[pos + i]);
        }
        pos += static_cast<size_t>(avc_nal_length_size_);
        if (nlen == 0 || nlen > body.size() - pos) return false;
        const uint8_t ntype = body[pos] & 0x1Fu;
        if (ntype == 5) {
            has_idr = true;
            has_vcl = true;
        } else if (ntype >= 1 && ntype <= 4) {
            has_vcl = true;
        } else if (ntype == 7) {
            inline_sps.assign(body.data() + pos, body.data() + pos + nlen);
        } else if (ntype == 8) {
            inline_pps.assign(body.data() + pos, body.data() + pos + nlen);
        }
        pos += nlen;
    }

    last_video_ns_ = now_ns;
    if (!has_vcl) {
        return true;
    }

    // Unwrap 32-bit RTMP timestamps safely across rollover.
    if (!has_video_ts_) {
        has_video_ts_ = true;
        last_video_ts32_ = timestamp_ms;
        unwrapped_dts_ms_ = static_cast<int64_t>(timestamp_ms);
    } else {
        const int32_t diff = static_cast<int32_t>(timestamp_ms - last_video_ts32_);
        last_video_ts32_ = timestamp_ms;
        unwrapped_dts_ms_ += static_cast<int64_t>(diff);
        if (unwrapped_dts_ms_ < 0) unwrapped_dts_ms_ = 0;
    }

    constexpr int64_t kMaxMs = std::numeric_limits<int64_t>::max() / 1000LL;
    int64_t dts_ms = std::clamp<int64_t>(unwrapped_dts_ms_, 0, kMaxMs);
    int64_t pts_ms = dts_ms + static_cast<int64_t>(cts_ms);
    pts_ms = std::clamp<int64_t>(pts_ms, 0, kMaxMs);

    AccessUnit au;
    au.session_id = session_id_;
    au.dts_us = dts_ms * 1000LL;
    au.pts_us = pts_ms * 1000LL;
    au.received_ns = now_ns;
    au.nal_length_size = avc_nal_length_size_;
    au.is_idr = has_idr;
    au.data.assign(body.begin(), body.end());
    au.inline_sps = std::move(inline_sps);
    au.inline_pps = std::move(inline_pps);

    sink_.on_access_unit(publishing_slot_, session_id_, std::move(au));
    return true;
}

bool RtmpSession::queue_rtmp_message(uint32_t csid,
                                     uint8_t msg_type,
                                     uint32_t msg_stream_id,
                                     std::span<const uint8_t> payload) {
    if (csid < 2 || csid >= 64 || payload.size() > 0xFFFFFFu) return false;
    const size_t approx_overhead = 12u + (payload.size() / std::max<uint32_t>(1u, out_chunk_size_)) + 2u;
    if ((out_buf_.size() - out_pos_) + payload.size() + approx_overhead > kMaxOutBufferBytes) {
        return false;
    }

    size_t offset = 0;
    bool first = true;
    do {
        if (first) {
            out_buf_.push_back(static_cast<uint8_t>(csid & 0x3Fu));  // fmt = 0
            append_be24(out_buf_, 0);                                // timestamp = 0
            append_be24(out_buf_, static_cast<uint32_t>(payload.size()));
            out_buf_.push_back(msg_type);
            append_le32(out_buf_, msg_stream_id);
            first = false;
        } else {
            out_buf_.push_back(static_cast<uint8_t>(0xC0u | (csid & 0x3Fu)));  // fmt = 3
        }
        const size_t n = std::min<size_t>(payload.size() - offset, out_chunk_size_);
        if (n > 0) {
            out_buf_.insert(out_buf_.end(),
                            payload.data() + offset,
                            payload.data() + offset + n);
            offset += n;
        }
    } while (offset < payload.size());
    return true;
}

bool RtmpSession::send_window_ack_size(uint32_t size) {
    std::vector<uint8_t> p;
    p.reserve(4);
    append_be32(p, size);
    return queue_rtmp_message(2, kMsgWindowAckSize, 0, p);
}

bool RtmpSession::send_set_peer_bandwidth(uint32_t size, uint8_t limit_type) {
    std::vector<uint8_t> p;
    p.reserve(5);
    append_be32(p, size);
    p.push_back(limit_type);
    return queue_rtmp_message(2, kMsgSetPeerBandwidth, 0, p);
}

bool RtmpSession::send_set_chunk_size(uint32_t size) {
    std::vector<uint8_t> p;
    p.reserve(4);
    append_be32(p, size & 0x7FFFFFFFu);
    return queue_rtmp_message(2, kMsgSetChunkSize, 0, p);
}

bool RtmpSession::send_acknowledgement(uint32_t seq_bytes) {
    std::vector<uint8_t> p;
    p.reserve(4);
    append_be32(p, seq_bytes);
    return queue_rtmp_message(2, kMsgAck, 0, p);
}

bool RtmpSession::send_user_control(uint16_t event_type, uint32_t param) {
    std::vector<uint8_t> p;
    p.reserve(6);
    p.push_back(static_cast<uint8_t>((event_type >> 8) & 0xFFu));
    p.push_back(static_cast<uint8_t>(event_type & 0xFFu));
    append_be32(p, param);
    return queue_rtmp_message(2, kMsgUserControl, 0, p);
}

bool RtmpSession::send_amf0_command(uint32_t csid,
                                    uint32_t msg_stream_id,
                                    std::span<const amf0::Value> args) {
    std::vector<uint8_t> body;
    body.reserve(128);
    amf0::encode_values(args, &body);
    return queue_rtmp_message(csid, kMsgAmf0Command, msg_stream_id, body);
}

}  // namespace artlet::media::ingest
