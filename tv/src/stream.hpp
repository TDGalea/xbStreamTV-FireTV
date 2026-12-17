// xHome streaming session: REST session lifecycle + WebRTC (libdatachannel) + the console's
// data-channel handshake. Port of poc/xbox_stream.py; protocol from unknownskl's
// xbox-xcloud-player / Greenlight.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <rtc/rtc.hpp>

#include "auth.hpp"
#include "http.hpp"
#include "rtp_recovery.hpp"

namespace xs {

// Receives decoded-ready media. Called from libdatachannel threads.
class MediaSink {
public:
    virtual ~MediaSink() = default;
    // One H.264 access unit in Annex B format (start codes included).
    virtual void video_frame(const std::byte *data, size_t size, bool keyframe, uint32_t rtp_ts) = 0;
    // One Opus packet (48 kHz).
    virtual void audio_packet(const std::byte *data, size_t size, uint32_t rtp_ts) = 0;
};

struct Console {
    std::string name, server_id, type, power_state;
};

struct StreamStats {
    std::atomic<uint64_t> video_frames{0}, video_bytes{0}, keyframes{0}, audio_packets{0};
};

// Gamepad button bits for the input channel (as in xbox-xcloud-player).
namespace pad {
constexpr uint16_t kNexus = 2, kMenu = 4, kView = 8, kA = 16, kB = 32, kX = 64, kY = 128, kUp = 256, kDown = 512,
                   kLeft = 1024, kRight = 2048, kLB = 4096, kRB = 8192, kLS = 16384, kRS = 32768;
}

// One gamepad report: buttons (pad::k*), sticks (up and right positive), triggers 0..65535.
struct GamepadState {
    uint16_t buttons = 0;
    int16_t left_x = 0, left_y = 0, right_x = 0, right_y = 0;
    uint16_t left_trigger = 0, right_trigger = 0;
};

struct StreamOptions {
    std::string os_name = "windows";  // device type reported to the console (affects resolution)
    unsigned max_kbps = 0;            // video bitrate cap sent as REMB; 0 = no cap
    int width = 1920, height = 1080;  // display size reported to the console
    std::string locale = "en-US";     // UI language hint for the console
    int tz_offset_minutes = 0;        // local time offset from UTC
};

class Stream {
public:
    Stream(Auth &auth, MediaSink &sink, StreamOptions options = {});
    ~Stream();

    std::vector<Console> list_consoles();

    // Starts a session on the console and connects. Blocks until media is flowing or throws.
    void start(const std::string &server_id);
    // Ends the session (also called by the destructor).
    void stop();

    // Abandons start() from another thread: its waits throw Cancelled soon after.
    struct Cancelled : std::runtime_error {
        Cancelled() : std::runtime_error("Connection cancelled") {}
    };
    void cancel() { cancelled_ = true; }

    enum class EndReason { None, ConsoleDisconnected, ConnectionLost };
    EndReason end_reason() const { return end_reason_; }
    // What the console said when it ended the stream (raw content of its disconnect message), if anything.
    // Seconds left after the console's idle warning (WarningForBeingIdle), during the 10 s after it; else 0.
    // Any input clears it.
    int idle_kick_seconds() const;
    std::string end_detail() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return end_detail_;
    }

    bool running() const { return running_ && !ended_; }
    void request_keyframe();

    // Gamepad 0 (the remote and any controllers): sends a gamepad report with this state.
    void send_gamepad(const GamepadState &g);
    const StreamStats &stats() const { return stats_; }
    // Video packet-loss recovery counters (null until connected).
    const RecoveryStats *recovery_stats() const { return recovery_ ? &recovery_->stats() : nullptr; }

private:
    Response api(const std::string &method, const std::string &path, const json &body = nullptr,
                 const Headers &extra = {});
    json poll_exchange(const std::string &path, int timeout_s);
    void wait_provisioned();
    void setup_peer();
    void negotiate();
    void on_message_channel(const std::string &msg);
    void after_handshake();
    void send_text(const std::shared_ptr<rtc::DataChannel> &dc, const std::string &s);
    void background_loop();

    Auth &auth_;
    MediaSink &sink_;
    std::string base_, session_path_;

    std::shared_ptr<rtc::PeerConnection> pc_;
    std::shared_ptr<rtc::Track> audio_, video_;
    std::shared_ptr<rtc::DataChannel> chat_, control_, input_, message_;

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    bool gathering_done_ = false;
    std::atomic<bool> handshake_done_{false}, keyframe_wanted_{false};
    std::shared_ptr<RtpRecovery> recovery_;
    std::atomic<bool> running_{false}, ended_{false}, cancelled_{false};
    std::atomic<uint32_t> input_seq_{1};
    std::string end_detail_;
    std::atomic<int64_t> idle_kick_at_ms_{0}, idle_warned_at_ms_{0};  // steady-clock ms; 0 = no warning
    // Video frame metadata echoed back on the input channel (report type 1), as the browser player
    // does per rendered frame; the console appears to treat its absence as an idle client.
    struct FrameMeta { uint32_t rtp_ts, arrival_ms; };
    std::vector<FrameMeta> frame_meta_;
    std::mutex meta_mutex_;
    void queue_frame_metadata(uint32_t rtp_ts);
    StreamOptions options_;
    void send_bitrate_cap();
    nlohmann::json device_info() const;
    rtc::binary input_header(uint16_t report_type, size_t total);
    std::atomic<EndReason> end_reason_{EndReason::None};
    void end(EndReason why);
    void check_cancel() const {
        if (cancelled_) throw Cancelled();
    }
    std::thread background_;
    StreamStats stats_;
};

}  // namespace xs
