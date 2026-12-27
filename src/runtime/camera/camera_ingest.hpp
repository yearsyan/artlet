#pragma once

#include "agent/json.hpp"
#include "media/ingest/ingest.hpp"
#include "runtime/camera/camera_frame_source.hpp"
#include "runtime/camera/live_frame_source.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace artlet::runtime::art::camera {

struct CameraIngestConfig {
    uint32_t rtmp_slots_mask = 0;  // bit 0 = back, bit 1 = front
    uint16_t port = 1935;          // 0 = auto ephemeral port on 127.0.0.1
    CameraFitMode fit = CameraFitMode::Cover;
    CameraRotationMode rotation = CameraRotationMode::Auto;
};

// In-process loopback-only (127.0.0.1) RTMP/H.264 publish-only live camera ingest
// service. Owns the TCP listener event loop and per-slot hardware decoder workers,
// publishing decoded RGBA frames into LiveCameraSlot instances attached to
// CameraSourceRegistry.
class CameraIngestService final : public media::ingest::IngestSink {
public:
    static CameraIngestService& instance();

    bool start(const CameraIngestConfig& config, std::string* error = nullptr);
    void stop();

    bool is_configured() const;
    bool is_listening() const;
    bool is_decoder_unavailable() const;
    uint16_t bound_port() const;
    uint32_t rtmp_slots_mask() const;

    // Structured JSON status for `artlet ctl camera status`.
    json::Value status_json() const;

    // IngestSink overrides (invoked from io_thread_).
    bool try_acquire_slot(int32_t slot_id,
                          uint64_t session_id,
                          const std::string& peer_addr,
                          std::string* reject_reason) override;
    void on_stream_config(int32_t slot_id,
                          uint64_t session_id,
                          media::ingest::StreamConfig config) override;
    void on_access_unit(int32_t slot_id,
                        uint64_t session_id,
                        media::ingest::AccessUnit au) override;
    void on_stream_end(int32_t slot_id, uint64_t session_id) override;

private:
    CameraIngestService() = default;
    ~CameraIngestService() override;

    struct SlotWorker {
        mutable std::mutex mu;
        std::condition_variable cv;
        std::thread thread;
        std::shared_ptr<LiveCameraSlot> live_slot;

        bool stop_requested = false;
        bool device_enabled = false;
        bool rtmp_enabled = false;
        uint64_t active_session_id = 0;
        uint64_t config_gen = 0;
        std::string publisher_addr;

        // Pending codec config & compressed AU FIFO (bounded: 4 AUs / 8 MiB / 150 ms).
        std::vector<uint8_t> pending_avcc;
        std::vector<uint8_t> active_normalized_config;
        int active_nal_length_size = 0;
        std::vector<uint8_t> active_sps;
        std::vector<uint8_t> active_pps;
        bool config_dirty = false;
        bool reset_decoder = false;
        bool waiting_for_idr = true;
        std::deque<media::ingest::AccessUnit> queue;
        size_t queued_bytes = 0;

        // Telemetry.
        std::string decoder_name;
        int32_t width = 0;
        int32_t height = 0;
        uint64_t dropped_access_units = 0;
        uint64_t decoder_resets = 0;
        std::deque<int64_t> recent_frame_ns;
    };

    void io_loop();
    void decoder_loop(int32_t slot_id);
    void on_camera_config_changed(int32_t camera_id, bool enabled);
    void wake_io_loop();

    mutable std::mutex state_mu_;
    CameraIngestConfig config_{};
    bool started_ = false;
    bool listening_ = false;
    bool decoder_unavailable_ = false;
    uint16_t bound_port_ = 0;

    std::atomic<bool> stop_io_{false};
    int listen_fd_ = -1;
    std::mutex wake_mu_;
    int wake_pipe_[2] = {-1, -1};
    std::thread io_thread_;
    uint64_t next_session_id_ = 1;

    // Pending forced disconnects from config reload (read by io_thread_).
    std::mutex disconnect_mu_;
    uint64_t force_disconnect_session_[2] = {0, 0};

    SlotWorker slots_[2];
};

}  // namespace artlet::runtime::art::camera
