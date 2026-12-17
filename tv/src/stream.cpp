#include "stream.hpp"

#include <arpa/inet.h>

#include <chrono>
#include <cstring>
#include <random>
#include <stdexcept>

#include "log.hpp"
#include "rtp_recovery.hpp"

namespace xs {
namespace {

using namespace std::chrono_literals;

// What we claim to be (copied from Greenlight; the console uses it to pick stream settings).
const json kDeviceInfo = {
    {"appInfo", {{"env", {{"clientAppId", "Microsoft.GamingApp"}, {"clientAppType", "native"},
                          {"clientAppVersion", "2203.1001.4.0"}, {"clientSdkVersion", "8.5.2"},
                          {"httpEnvironment", "prod"}, {"sdkInstallId", ""}}}}},
    {"dev", {{"hw", {{"make", "Microsoft"}, {"model", "Surface Pro"}, {"sdktype", "native"}}},
             {"os", {{"name", "Windows 11"}, {"ver", "22631.2715"}, {"platform", "desktop"}}},
             {"displayInfo", {{"dimensions", {{"widthInPixels", 0}, {"heightInPixels", 0}}},
                              {"pixelDensity", {{"dpiX", 1}, {"dpiY", 1}}}}}}}};

const json kSdpConfiguration = {
    {"chatConfiguration", {{"bytesPerSample", 2}, {"expectedClipDurationMs", 20},
                           {"format", {{"codec", "opus"}, {"container", "webm"}}},
                           {"numChannels", 1}, {"sampleFrequencyHz", 24000}}},
    {"chat", {{"minVersion", 1}, {"maxVersion", 1}}},
    {"control", {{"minVersion", 1}, {"maxVersion", 3}}},
    {"input", {{"minVersion", 1}, {"maxVersion", 9}}},
    {"message", {{"minVersion", 1}, {"maxVersion", 1}}},
    {"reliableinput", {{"minVersion", 9}, {"maxVersion", 9}}},
    {"unreliableinput", {{"minVersion", 9}, {"maxVersion", 9}}}};

std::string uuid4() {
    static std::mt19937_64 rng{std::random_device{}()};
    uint64_t a = rng(), b = rng();
    a = (a & 0xffffffffffff0fffULL) | 0x0000000000004000ULL;
    b = (b & 0x3fffffffffffffffULL) | 0x8000000000000000ULL;
    char s[37];
    snprintf(s, sizeof(s), "%08x-%04x-%04x-%04x-%012llx", static_cast<unsigned>(a >> 32),
             static_cast<unsigned>((a >> 16) & 0xffff), static_cast<unsigned>(a & 0xffff),
             static_cast<unsigned>(b >> 48), static_cast<unsigned long long>(b & 0xffffffffffffULL));
    return s;
}

std::string message(const std::string &target, const json &content) {
    return json{{"type", "Message"}, {"content", content.dump()}, {"id", uuid4()},
                {"target", target}, {"cv", ""}}.dump();
}

// Greenlight adds IPv4 host candidates decoded from the console's Teredo (2001::/32) address.
std::vector<std::string> teredo_candidates(const std::string &cand) {
    std::vector<std::string> parts;
    size_t pos = 0, next;
    while ((next = cand.find(' ', pos)) != std::string::npos) {
        parts.push_back(cand.substr(pos, next - pos));
        pos = next + 1;
    }
    parts.push_back(cand.substr(pos));
    if (parts.size() <= 4 || parts[4].rfind("2001:", 0) != 0) return {};
    in6_addr a6;
    if (inet_pton(AF_INET6, parts[4].c_str(), &a6) != 1) return {};
    const uint8_t *b = a6.s6_addr;
    char ip[INET_ADDRSTRLEN];
    in_addr a4;
    uint8_t client[4] = {static_cast<uint8_t>(~b[12]), static_cast<uint8_t>(~b[13]),
                         static_cast<uint8_t>(~b[14]), static_cast<uint8_t>(~b[15])};
    memcpy(&a4, client, 4);
    inet_ntop(AF_INET, &a4, ip, sizeof(ip));
    unsigned port = (static_cast<unsigned>(b[10]) << 8 | b[11]) ^ 0xffff;
    return {std::string("candidate:10 1 UDP 1 ") + ip + " 9002 typ host",
            std::string("candidate:11 1 UDP 1 ") + ip + " " + std::to_string(port) + " typ host"};
}

bool contains_idr(const std::byte *data, size_t size) {
    const auto *p = reinterpret_cast<const uint8_t *>(data);
    for (size_t i = 0; i + 3 < size; i++) {
        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1) {
            uint8_t type = p[i + 3] & 0x1f;
            if (type == 5 || type == 7) return true;
        }
    }
    return false;
}

}  // namespace

json Stream::device_info() const {
    json d = kDeviceInfo;
    d["dev"]["displayInfo"]["dimensions"] = {{"widthInPixels", options_.width}, {"heightInPixels", options_.height}};
    return d;
}

Stream::Stream(Auth &auth, MediaSink &sink, StreamOptions options)
    : auth_(auth), sink_(sink), options_(std::move(options)) {
    base_ = auth_.xhome().base_uri;
    while (!base_.empty() && base_.back() == '/') base_.pop_back();
}

Stream::~Stream() { stop(); }

Response Stream::api(const std::string &method, const std::string &path, const json &body,
                     const Headers &extra) {
    Headers h = extra;
    h["Authorization"] = "Bearer " + auth_.xhome().gs_token;
    h["Accept"] = "application/json";
    std::string url = base_ + "/" + (path.front() == '/' ? path.substr(1) : path);
    Response r = method == "POST" ? http::post_json(url, body, h) : http::request(method, url, h);
    LOGD("api", "%s %s -> %ld %s", method.c_str(), path.c_str(), r.status, r.body.substr(0, 200).c_str());
    return r;
}

json Stream::poll_exchange(const std::string &path, int timeout_s) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_s);
    while (std::chrono::steady_clock::now() < deadline) {
        check_cancel();
        Response r = api("GET", path);
        if (r.status == 200 && !r.body.empty()) return r.json_body();
        std::this_thread::sleep_for(500ms);
    }
    throw std::runtime_error("No response on " + path);
}

std::vector<Console> Stream::list_consoles() {
    Response r = api("GET", "v6/servers/home");
    if (!r.ok()) throw std::runtime_error("Console list failed: " + std::to_string(r.status));
    std::vector<Console> out;
    json body = r.json_body();  // keep alive: range-for wouldn't extend a temporary's lifetime here
    for (const auto &c : body["results"]) {
        out.push_back({c.value("deviceName", ""), c.value("serverId", ""), c.value("consoleType", ""),
                       c.value("powerState", "")});
    }
    return out;
}

void Stream::start(const std::string &server_id) {
    json body = {{"titleId", ""}, {"systemUpdateGroup", ""}, {"clientSessionId", ""},
                 {"settings", {{"nanoVersion", "V3;WebrtcTransport.dll"}, {"enableTextToSpeech", false},
                               {"highContrast", 0}, {"locale", options_.locale}, {"useIceConnection", false},
                               {"timezoneOffsetMinutes", options_.tz_offset_minutes}, {"sdkType", "web"}, {"osName", options_.os_name}}},
                 {"serverId", server_id}, {"fallbackRegionNames", json::array()}};
    Response r = api("POST", "v5/sessions/home/play", body, {{"X-MS-Device-Info", device_info().dump()}});
    if (!r.ok()) throw std::runtime_error("Session start failed (" + std::to_string(r.status) + "): " + r.body);
    session_path_ = r.json_body().value("sessionPath", "");
    running_ = true;
    LOGI("stream", "Session started: %s", session_path_.c_str());

    wait_provisioned();
    check_cancel();
    setup_peer();
    negotiate();
    check_cancel();
    background_ = std::thread([this] { background_loop(); });
}

// Turn a Failed session state into something a person can act on.
static std::string describe_failure(const json &j, const std::string &raw) {
    std::string code, message;
    if (j.is_object() && j.contains("errorDetails") && j["errorDetails"].is_object()) {
        const json &d = j["errorDetails"];
        if (d.contains("code") && d["code"].is_string()) code = d["code"];
        if (d.contains("message") && d["message"].is_string()) message = d["message"];
    }
    LOGW("stream", "Session failed: %s", raw.c_str());
    if (message.find("WaitingForServerToRegister") != std::string::npos)
        return "Your Xbox isn\xE2\x80\x99t ready to stream. If it\xE2\x80\x99s off, turn it on; if it\xE2\x80\x99s just started, give it a minute. Then try again.\n\n(" + code + ")";
    std::string text = "The console refused the stream. It may already be streaming to another device, "
                       "or Remote features may be turned off in its settings.";
    if (!code.empty() || !message.empty())
        text += "\n\n(" + code + (code.empty() || message.empty() ? "" : ": ") + message + ")";
    return text;
}

void Stream::wait_provisioned() {
    bool connected = false;
    std::string last;
    for (int i = 0; i < 120; i++) {
        check_cancel();
        Response r = api("GET", session_path_ + "/state");
        json j = r.json_body();
        std::string state = j.is_object() ? j.value("state", "") : "";
        if (state != last) {
            LOGI("stream", "Session state: %s", state.c_str());
            last = state;
        }
        if (state == "ReadyToConnect" && !connected) {
            Response c = api("POST", session_path_ + "/connect", {{"userToken", auth_.transfer_token()}});
            LOGI("stream", "Sent transfer token -> %ld", c.status);
            connected = true;
        } else if (state == "Provisioned") {
            return;
        } else if (state == "Failed" || r.status >= 400) {
            throw std::runtime_error(describe_failure(j, r.body));
        }
        std::this_thread::sleep_for(1s);
    }
    throw std::runtime_error("Session never reached Provisioned");
}

void Stream::setup_peer() {
    rtc::Configuration config;
    config.disableAutoNegotiation = true;  // we create the offer once, after adding everything
    pc_ = std::make_shared<rtc::PeerConnection>(config);

    pc_->onStateChange([this](rtc::PeerConnection::State s) {
        LOGI("webrtc", "Peer connection: %d", static_cast<int>(s));
        if (s == rtc::PeerConnection::State::Failed || s == rtc::PeerConnection::State::Closed)
            end(EndReason::ConnectionLost);
    });
    pc_->onGatheringStateChange([this](rtc::PeerConnection::GatheringState s) {
        if (s == rtc::PeerConnection::GatheringState::Complete) {
            std::lock_guard<std::mutex> lock(mutex_);
            gathering_done_ = true;
            cv_.notify_all();
        }
    });

    // Media first (mids 0 and 1, same order as the browser client), then data channels.
    rtc::Description::Audio audio("0", rtc::Description::Direction::SendRecv);
    audio.addOpusCodec(111, "minptime=10;useinbandfec=1;stereo=1");
    audio_ = pc_->addTrack(audio);
    auto opus = std::make_shared<rtc::OpusRtpDepacketizer>();
    audio_->setMediaHandler(opus);
    audio_->onFrame([this](rtc::binary data, rtc::FrameInfo info) {
        stats_.audio_packets++;
        sink_.audio_packet(data.data(), data.size(), info.timestamp);
    });

    rtc::Description::Video video("1", rtc::Description::Direction::RecvOnly);
    video.addH264Codec(99, "level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42001f");
    video.addH264Codec(101, "level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f");
    // Offer RTX (RFC 4588) so the console can resend packets we NACK; it supports nack/pli/fir.
    video.addRtxCodec(100, 99, 90000);
    video.addRtxCodec(102, 101, 90000);
    video_ = pc_->addTrack(video);
    // Incoming RTP passes through the chain last-to-first: the RTCP session (receiver reports)
    // sees raw RTP, then loss recovery (NACK/RTX, in-order release), then the depacketizer
    // reassembles Annex B access units.
    RtpRecovery::Config rc;
    rc.rtx_to_media = {{100, 99}, {102, 101}};
    recovery_ = std::make_shared<RtpRecovery>(rc);
    recovery_->on_loss([this] {
        keyframe_wanted_ = true;
        cv_.notify_all();
    });
    video_->setMediaHandler(std::make_shared<rtc::H264RtpDepacketizer>());
    video_->chainMediaHandler(recovery_);
    video_->chainMediaHandler(std::make_shared<rtc::RtcpReceivingSession>());
    video_->onFrame([this](rtc::binary data, rtc::FrameInfo info) {
        bool key = contains_idr(data.data(), data.size());
        if (stats_.video_frames++ == 0) LOGI("stream", "First video frame (%zu bytes, key=%d)", data.size(), key);
        stats_.video_bytes += data.size();
        if (key) stats_.keyframes++;
        sink_.video_frame(data.data(), data.size(), key, info.timestamp);
        queue_frame_metadata(info.timestamp);
    });

    auto make_channel = [this](const char *label, const char *protocol) {
        rtc::DataChannelInit init;
        init.protocol = protocol;
        auto dc = pc_->createDataChannel(label, init);
        std::string name = label;
        dc->onMessage([this, name](rtc::message_variant m) {
            if (name == "message") {
                if (auto s = std::get_if<std::string>(&m)) on_message_channel(*s);
                else if (auto b = std::get_if<rtc::binary>(&m))
                    on_message_channel(std::string(reinterpret_cast<const char *>(b->data()), b->size()));
            } else if (auto s = std::get_if<std::string>(&m)) {
                LOGI(name.c_str(), "%s", s->substr(0, 200).c_str());
            } else if (auto b = std::get_if<rtc::binary>(&m)) {
                LOGD(name.c_str(), "%zu bytes", b->size());
            }
        });
        return dc;
    };
    chat_ = make_channel("chat", "chatV1");
    control_ = make_channel("control", "controlV1");
    input_ = make_channel("input", "1.0");
    message_ = make_channel("message", "messageV1");
    message_->onOpen([this] {
        LOGI("stream", "Message channel open, sending handshake");
        send_text(message_, json{{"type", "Handshake"}, {"version", "messageV1"}, {"id", uuid4()},
                                 {"cv", "0"}}.dump());
    });
}

void Stream::negotiate() {
    pc_->setLocalDescription(rtc::Description::Type::Offer);
    {
        std::unique_lock<std::mutex> lock(mutex_);
        if (!cv_.wait_for(lock, 10s, [this] { return gathering_done_; }))
            LOGW("webrtc", "ICE gathering not complete after 10s, continuing");
    }
    auto local = pc_->localDescription();
    if (!local) throw std::runtime_error("No local description");
    std::string sdp = std::string(*local);
    LOGD("webrtc", "Local SDP:\n%s", sdp.c_str());

    api("POST", session_path_ + "/sdp",
        {{"messageType", "offer"}, {"sdp", sdp}, {"requestId", "1"}, {"configuration", kSdpConfiguration}});
    json res = poll_exchange(session_path_ + "/sdp", 30);
    json answer = json::parse(res.value("exchangeResponse", "{}"));
    if (answer.contains("status") && answer["status"] != "success")
        throw std::runtime_error("SDP rejected: " + answer.dump());
    LOGD("webrtc", "Remote SDP:\n%s", answer.value("sdp", "").c_str());
    pc_->setRemoteDescription(rtc::Description(answer.value("sdp", ""), "answer"));

    // Our candidates, as the browser client sends them.
    json cands = json::array();
    std::string ufrag = local->iceUfrag().value_or("");
    for (const auto &c : local->extractCandidates()) {
        cands.push_back(json{{"candidate", c.candidate()}, {"sdpMid", "0"}, {"sdpMLineIndex", 0},
                             {"usernameFragment", ufrag}}.dump());
    }
    LOGI("webrtc", "Sending %zu local ICE candidates", cands.size());
    api("POST", session_path_ + "/ice", {{"candidates", cands}});
    json ice = poll_exchange(session_path_ + "/ice", 30);
    json remote = json::parse(ice.value("exchangeResponse", "[]"));
    LOGI("webrtc", "Got %zu remote ICE candidates", remote.size());
    for (const auto &c : remote) {
        std::string cand = c.value("candidate", "");
        if (cand.empty() || cand == "a=end-of-candidates") continue;
        if (cand.rfind("a=", 0) == 0) cand = cand.substr(2);
        std::string mid = c.value("sdpMid", "0");
        for (const auto &t : teredo_candidates(cand)) pc_->addRemoteCandidate(rtc::Candidate(t, mid));
        pc_->addRemoteCandidate(rtc::Candidate(cand, mid));
    }
}

void Stream::send_text(const std::shared_ptr<rtc::DataChannel> &dc, const std::string &s) {
    if (dc && dc->isOpen()) dc->send(s);
    else LOGW("stream", "Channel %s not open, dropped send", dc ? dc->label().c_str() : "?");
}

static int64_t steady_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

int Stream::idle_kick_seconds() const {
    int64_t at = idle_kick_at_ms_;
    if (!at) return 0;
    // The console sends no cancel when local controller input wakes it, so the banner is only a
    // brief notice (the console also dims the screen); a remote press clears it sooner.
    if (steady_ms() - idle_warned_at_ms_ > 10000) return 0;
    int64_t left = (at - steady_ms() + 999) / 1000;
    return left > 0 ? static_cast<int>(left) : 0;
}

void Stream::on_message_channel(const std::string &msg) {
    json data = json::parse(msg, nullptr, false);
    if (!data.is_object()) return;
    std::string type = data.value("type", ""), target = data.value("target", "");
    LOGI("message", "%s %s", type.c_str(), target.c_str());
    if (type == "HandshakeAck") {
        after_handshake();
    } else if (type == "TransactionStart" && target.find("serverInitiatedDisconnect") != std::string::npos) {
        std::string content = data.contains("content") ? (data["content"].is_string() ? data["content"].get<std::string>()
                                                                                       : data["content"].dump())
                                                       : "";
        json reason = json::parse(content, nullptr, false);
        if (reason.is_object() && reason.value("reason", "").rfind("WarningFor", 0) == 0) {
            // Not a disconnect: a heads-up that it will kick us after secondsUntilKick without input.
            int secs = reason.value("secondsUntilKick", 120);
            LOGI("message", "Console warning: %s", content.c_str());
            idle_warned_at_ms_ = steady_ms();
            idle_kick_at_ms_ = steady_ms() + secs * 1000LL;
            send_text(message_, json{{"type", "TransactionComplete"}, {"content", "\"\""},
                                     {"id", data.value("id", "")}, {"cv", ""}}.dump());
            return;
        }
        LOGW("message", "Console disconnect: %s", content.c_str());
        {
            std::lock_guard<std::mutex> lock(mutex_);
            end_detail_ = content;
        }
        send_text(message_, json{{"type", "TransactionComplete"}, {"content", "\"\""},
                                 {"id", data.value("id", "")}, {"cv", ""}}.dump());
        end(EndReason::ConsoleDisconnected);
    }
}

// Input report header: u16 report type, u32 sequence, f64 timestamp (ms); little-endian, as on
// both ARM and x86.
rtc::binary Stream::input_header(uint16_t report_type, size_t total) {
    rtc::binary b(total);
    uint32_t seq = input_seq_++;
    double ts = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
    memcpy(b.data(), &report_type, 2);
    memcpy(b.data() + 2, &seq, 4);
    memcpy(b.data() + 6, &ts, 8);
    return b;
}

static uint32_t now_ms32() {
    return static_cast<uint32_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

void Stream::queue_frame_metadata(uint32_t rtp_ts) {
    std::vector<FrameMeta> batch;
    {
        std::lock_guard<std::mutex> lock(meta_mutex_);
        frame_meta_.push_back({rtp_ts, now_ms32()});
        if (frame_meta_.size() < 6) return;  // batch ~100 ms at 60 fps, as the browser player's queue does
        batch.swap(frame_meta_);
    }
    if (!input_ || !input_->isOpen() || !handshake_done_) return;
    // Metadata report (type 1): u8 count, then per frame 7 x u32: server data key (RTP timestamp),
    // first packet arrival, submitted, decoded, rendered, packet time, now (all ms).
    rtc::binary b = input_header(1, 14 + 1 + 28 * batch.size());
    b[14] = std::byte(batch.size());
    size_t off = 15;
    uint32_t now = now_ms32();
    for (const auto &f : batch) {
        uint32_t v[7] = {f.rtp_ts, f.arrival_ms, f.arrival_ms, now, now, now, now};
        memcpy(b.data() + off, v, sizeof v);
        off += sizeof v;
    }
    input_->send(b);
}

void Stream::send_gamepad(const GamepadState &g) {
    if (!input_ || !input_->isOpen() || !handshake_done_) return;
    if (g.buttons) idle_kick_at_ms_ = 0;  // input answers the idle warning
    // Gamepad report (type 2): u8 count, then per pad: u8 index, u16 buttons, 4 x i16 sticks,
    // 2 x u16 triggers, u32 physicality, u32 virtual physicality.
    rtc::binary b = input_header(2, 14 + 1 + 23);
    b[14] = std::byte{1};
    b[15] = std::byte{0};
    const int16_t sticks[4] = {g.left_x, g.left_y, g.right_x, g.right_y};
    const uint16_t triggers[2] = {g.left_trigger, g.right_trigger};
    memcpy(b.data() + 16, &g.buttons, 2);
    memcpy(b.data() + 18, sticks, 8);
    memcpy(b.data() + 26, triggers, 4);
    uint32_t one = 1;
    memcpy(b.data() + 30, &one, 4);
    memcpy(b.data() + 34, &one, 4);
    input_->send(b);
}

// REMB to the console: the receiver's estimate of the bandwidth available, which the encoder keeps under.
void Stream::send_bitrate_cap() {
    if (options_.max_kbps && video_ && video_->isOpen()) video_->requestBitrate(options_.max_kbps * 1000);
}

void Stream::after_handshake() {
    LOGI("stream", "Handshake acknowledged; authorising control channel (os %s, cap %u kbit/s)",
         options_.os_name.c_str(), options_.max_kbps);
    send_bitrate_cap();
    send_text(control_, json{{"message", "authorizationRequest"},
                             {"accessKey", "4BDB3609-C1F1-4195-9B37-FEFF45DA8B8E"}}.dump());
    // Gamepad 0 is the TV remote (a virtual controller); the console's own controllers are separate.
    send_text(control_, json{{"message", "gamepadChanged"}, {"gamepadIndex", 0}, {"wasAdded", true}}.dump());

    // Input channel ClientMetadata (report type 8): header + u8 maxTouchpoints.
    rtc::binary meta = input_header(8, 15);
    meta[14] = std::byte{1};
    if (input_->isOpen()) input_->send(meta);

    send_text(message_, message("/streaming/systemUi/configuration",
                                {{"version", {0, 2, 0}}, {"systemUis", json::array()}}));
    send_text(message_, message("/streaming/properties/clientappinstallidchanged", {{"clientAppInstallId", uuid4()}}));
    send_text(message_, message("/streaming/characteristics/orientationchanged", {{"orientation", 0}}));
    send_text(message_, message("/streaming/characteristics/touchinputenabledchanged", {{"touchInputEnabled", false}}));
    send_text(message_, message("/streaming/characteristics/clientdevicecapabilities", json::object()));
    send_text(message_, message("/streaming/characteristics/dimensionschanged",
                                {{"horizontal", options_.width}, {"vertical", options_.height},
                                 {"preferredWidth", options_.width}, {"preferredHeight", options_.height},
                                 {"safeAreaLeft", 0}, {"safeAreaTop", 0}, {"safeAreaRight", options_.width},
                                 {"safeAreaBottom", options_.height},
                                 {"supportsCustomResolution", true}}));
    handshake_done_ = true;
}

void Stream::request_keyframe() {
    if (handshake_done_)
        send_text(control_, json{{"message", "videoKeyframeRequested"}, {"ifrRequested", true}}.dump());
    if (video_) video_->requestKeyframe();
}

// Keyframe request every 5 s (as the browser player does) and session keepalive every 30 s.
void Stream::background_loop() {
    auto last_keepalive = std::chrono::steady_clock::now();
    while (running_ && !ended_) {
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait_for(lock, 5s, [this] { return !running_ || ended_.load() || keyframe_wanted_.load(); });
        }
        if (!running_ || ended_) break;
        if (keyframe_wanted_.exchange(false)) {
            request_keyframe();  // after unrecoverable loss (PLI already sent by RtpRecovery)
            continue;
        }
        if (handshake_done_) send_text(control_, json{{"message", "videoKeyframeRequested"}, {"ifrRequested", true}}.dump());
        send_bitrate_cap();
        if (std::chrono::steady_clock::now() - last_keepalive > 30s) {
            Response r = api("POST", session_path_ + "/keepalive");
            LOGI("stream", "Keepalive -> %ld", r.status);
            last_keepalive = std::chrono::steady_clock::now();
        }
    }
}

void Stream::end(EndReason why) {
    EndReason none = EndReason::None;
    end_reason_.compare_exchange_strong(none, why);  // first reason wins
    ended_ = true;
    cv_.notify_all();
}

void Stream::stop() {
    if (!running_.exchange(false)) return;
    cv_.notify_all();
    if (background_.joinable()) background_.join();
    if (pc_) pc_->close();
    if (!session_path_.empty()) {
        Response r = api("DELETE", session_path_);
        LOGI("stream", "Session deleted -> %ld", r.status);
    }
}

}  // namespace xs
