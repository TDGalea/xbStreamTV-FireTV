// Android (Fire TV) app: SDL draws the UI on a translucent surface layered over a video SurfaceView
// (MainActivity.java), which MediaCodec decodes into. Audio is Opus -> PCM -> SDL audio.
// Data (tokens, settings) lives in the app's internal storage; logs go to logcat (tag xbstreamtv).
#include <android/native_window_jni.h>
#include <jni.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <sys/system_properties.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <SDL.h>

#include "app.hpp"
#include "audio_decoder.hpp"
#include "h264_sps.hpp"
#include "auth.hpp"
#include "http.hpp"
#include "log.hpp"
#include "screens.hpp"
#include "ui.hpp"

using namespace xs;

namespace {

int64_t now_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// Byte ranges of the NAL units (start codes included) in an Annex B access unit.
std::vector<std::pair<size_t, size_t>> nal_units(const uint8_t *p, size_t n) {
    std::vector<size_t> starts;
    for (size_t i = 0; i + 3 <= n; i++)
        if (p[i] == 0 && p[i + 1] == 0 && (p[i + 2] == 1 || (i + 4 <= n && p[i + 2] == 0 && p[i + 3] == 1))) {
            starts.push_back(i);
            i += p[i + 2] == 1 ? 2 : 3;
        }
    std::vector<std::pair<size_t, size_t>> out;
    for (size_t k = 0; k < starts.size(); k++) out.emplace_back(starts[k], (k + 1 < starts.size() ? starts[k + 1] : n));
    return out;
}

int nal_type(const uint8_t *p, size_t begin, size_t end) {
    size_t i = begin;
    while (i < end && p[i] == 0) i++;
    return i + 1 < end ? p[i + 1] & 0x1f : -1;  // p[i] is the 1 of the start code
}

// Video: MediaCodec H.264 decoder rendering straight to the video surface. Audio: SDL.
class AndroidSink : public OutputSink {
public:
    AndroidSink() { set_audio_target_ms(40); }
    ~AndroidSink() override { close(); }

    void set_audio_target_ms(int ms) override {
        audio_target_bytes_ = static_cast<unsigned>(ms) * AudioDecoder::kSampleRate / 1000 * AudioDecoder::kChannels *
                              sizeof(int16_t);
        LOGI("audio", "Target audio queue: %d ms", ms);
    }

    // From MainActivity (UI thread): the video surface appeared or is going away.
    void set_window(ANativeWindow *window) {
        std::lock_guard<std::mutex> lock(video_mutex_);
        close_codec();  // the decoder must let go of the old surface before it is destroyed
        if (window_) ANativeWindow_release(window_);
        window_ = window;
        LOGI("video", "Video surface %s", window ? "ready" : "gone");
    }

    void video_frame(const std::byte *data, size_t size, bool keyframe, uint32_t rtp_ts) override {
        std::lock_guard<std::mutex> lock(video_mutex_);
        auto *p = reinterpret_cast<const uint8_t *>(data);
        if (keyframe) {
            patch_sps(p, size);
            p = patched_.data();
            size = patched_.size();
        }
        if (!codec_) {
            if (!keyframe || !window_) {
                need_keyframe_ = true;
                return;
            }
            if (!open_codec(p, size)) return;
            first_rtp_ = rtp_ts;
        }
        ssize_t idx = AMediaCodec_dequeueInputBuffer(codec_, 30000);
        if (idx < 0) {
            // Decoder backed up: drop the frame; the next ones are garbage until a keyframe.
            if (dropped_++ < 10) LOGW("video", "No decoder input buffer (%zd); dropping a frame", idx);
            need_keyframe_ = true;
            return;
        }
        size_t cap = 0;
        uint8_t *buf = AMediaCodec_getInputBuffer(codec_, idx, &cap);
        if (!buf || cap < size) {
            LOGW("video", "Frame of %zu bytes too big for the input buffer (%zu)", size, cap);
            AMediaCodec_queueInputBuffer(codec_, idx, 0, 0, 0, 0);
            need_keyframe_ = true;
            return;
        }
        memcpy(buf, p, size);
        // Presentation time from the 90 kHz RTP clock (only used to measure decode time).
        int64_t pts = static_cast<int64_t>(rtp_ts - first_rtp_) * 100 / 9;
        {
            std::lock_guard<std::mutex> l(timing_mutex_);
            fed_at_.push_back({pts, now_us()});
            if (fed_at_.size() > 240) fed_at_.pop_front();
        }
        if (AMediaCodec_queueInputBuffer(codec_, idx, 0, size, pts, 0) != AMEDIA_OK) errors_++;
        else fed_++;
    }

    void audio_packet(const std::byte *data, size_t size, uint32_t rtp_ts) override {
        if (audio_failed_) return;
        if (!audio_dev_) {
            SDL_AudioSpec want{}, have{};
            want.freq = AudioDecoder::kSampleRate;
            want.format = AUDIO_S16SYS;
            want.channels = AudioDecoder::kChannels;
            want.samples = 480;
            audio_dev_ = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
            if (!audio_dev_) {
                LOGE("audio", "SDL_OpenAudioDevice: %s", SDL_GetError());
                audio_failed_ = true;
                return;
            }
            LOGI("audio", "Audio open: %d Hz, %d ch, %d-sample buffer (%s)", have.freq, have.channels, have.samples,
                 SDL_GetCurrentAudioDriver());
            SDL_PauseAudioDevice(audio_dev_, 0);
        }
        audio_.decode(data, size, rtp_ts, [this](const int16_t *pcm, int samples) {
            // Keep the queue short: the console sends a burst of queued audio when the stream starts.
            Uint32 queued = SDL_GetQueuedAudioSize(audio_dev_);
            audio_queue_max_ = std::max<unsigned>(audio_queue_max_, queued);
            if (queued > audio_target_bytes_) {
                audio_dropped_ += samples;
                return;
            }
            SDL_QueueAudio(audio_dev_, pcm, static_cast<Uint32>(samples) * AudioDecoder::kChannels * sizeof(int16_t));
        });
    }

    bool take_keyframe_request() override { return need_keyframe_.exchange(false); }
    bool failed() const override { return failed_; }

    void close() override {
        {
            std::lock_guard<std::mutex> lock(video_mutex_);
            close_codec();
            failed_ = need_keyframe_ = false;
            fed_ = rendered_ = errors_ = dropped_ = 0;
        }
        if (audio_dev_) SDL_CloseAudioDevice(audio_dev_);
        audio_dev_ = 0;
        audio_failed_ = false;
        audio_.reset();
        audio_dropped_ = 0;
    }

    void log_stats() override {
        int64_t n = decode_samples_.exchange(0), total = decode_us_total_.exchange(0);
        LOGD("stats", "video: fed %llu, rendered %llu, errors %llu, dropped %llu, decode %.1f ms avg",
             (unsigned long long) fed_.load(), (unsigned long long) rendered_.load(), (unsigned long long) errors_.load(),
             (unsigned long long) dropped_.load(), n ? total / 1000.0 / n : 0.0);
        LOGD("stats", "audio: %llu decoded, %llu concealed, %llu errors; queue max %.0f ms; dropped %.0f ms",
             (unsigned long long) audio_.decoded(), (unsigned long long) audio_.concealed(),
             (unsigned long long) audio_.errors(), audio_queue_max_.exchange(0) / 192.0, audio_dropped_ / 48.0);
    }

private:
    // With video_mutex_ held: copies the access unit to patched_ with each SPS rewritten for low latency.
    void patch_sps(const uint8_t *p, size_t size) {
        patched_.clear();
        for (auto [b, e] : nal_units(p, size)) {
            size_t hdr = b;
            while (hdr < e && p[hdr] == 0) hdr++;
            hdr++;  // past the start code's 1
            if (hdr < e && (p[hdr] & 0x1f) == 7) {
                if (sps_in_.size() != e - hdr || memcmp(sps_in_.data(), p + hdr, e - hdr) != 0) {
                    sps_in_.assign(p + hdr, p + e);
                    sps_out_ = h264::low_latency_sps(p + hdr, e - hdr);
                    LOGI("video", "SPS %zu bytes -> %zu bytes with low-latency VUI%s", sps_in_.size(), sps_out_.size(),
                         sps_out_.empty() ? " (couldn't parse; left as is)" : "");
                }
                if (!sps_out_.empty()) {
                    patched_.insert(patched_.end(), {0, 0, 0, 1});
                    patched_.insert(patched_.end(), sps_out_.begin(), sps_out_.end());
                    continue;
                }
            }
            patched_.insert(patched_.end(), p + b, p + e);
        }
    }

    // With video_mutex_ held. SPS and PPS from the keyframe go in the format, as Android expects.
    bool open_codec(const uint8_t *p, size_t size) {
        std::vector<uint8_t> sps, pps;
        for (auto [b, e] : nal_units(p, size)) {
            int t = nal_type(p, b, e);
            if (t == 7 && sps.empty()) sps.assign(p + b, p + e);
            if (t == 8 && pps.empty()) pps.assign(p + b, p + e);
        }
        codec_ = AMediaCodec_createDecoderByType("video/avc");
        if (!codec_) {
            LOGE("video", "No H.264 decoder");
            failed_ = true;
            return false;
        }
        AMediaFormat *fmt = AMediaFormat_new();
        AMediaFormat_setString(fmt, AMEDIAFORMAT_KEY_MIME, "video/avc");
        AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_WIDTH, 1920);
        AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_HEIGHT, 1080);
        AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_MAX_INPUT_SIZE, 1024 * 1024);
        AMediaFormat_setInt32(fmt, "low-latency", 1);      // Android 11+
        AMediaFormat_setInt32(fmt, "vdec-lowlatency", 1);  // MediaTek decoders (Fire TV Stick)
        if (!sps.empty()) AMediaFormat_setBuffer(fmt, "csd-0", sps.data(), sps.size());
        if (!pps.empty()) AMediaFormat_setBuffer(fmt, "csd-1", pps.data(), pps.size());
        media_status_t rc = AMediaCodec_configure(codec_, fmt, window_, nullptr, 0);
        AMediaFormat_delete(fmt);
        if (rc == AMEDIA_OK) rc = AMediaCodec_start(codec_);
        LOGI("video", "Decoder open (SPS %zu bytes, PPS %zu bytes) -> %d", sps.size(), pps.size(), rc);
        if (rc != AMEDIA_OK) {
            AMediaCodec_delete(codec_);
            codec_ = nullptr;
            failed_ = true;
            return false;
        }
        output_running_ = true;
        output_ = std::thread([this, codec = codec_] { output_loop(codec); });
        return true;
    }

    // With video_mutex_ held.
    void close_codec() {
        if (!codec_) return;
        output_running_ = false;
        if (output_.joinable()) output_.join();
        AMediaCodec_stop(codec_);
        AMediaCodec_delete(codec_);
        codec_ = nullptr;
        std::lock_guard<std::mutex> l(timing_mutex_);
        fed_at_.clear();
        LOGI("video", "Decoder closed");
    }

    // Renders each decoded frame as soon as it is ready.
    void output_loop(AMediaCodec *codec) {
        while (output_running_) {
            AMediaCodecBufferInfo info;
            ssize_t idx = AMediaCodec_dequeueOutputBuffer(codec, &info, 20000);
            if (idx >= 0) {
                // Show it now (not at its presentation time, which is on the console's clock).
                AMediaCodec_releaseOutputBufferAtTime(codec, idx, now_us() * 1000);
                rendered_++;
                std::lock_guard<std::mutex> l(timing_mutex_);
                for (auto it = fed_at_.begin(); it != fed_at_.end(); ++it)
                    if (it->first == info.presentationTimeUs) {
                        decode_us_total_ += now_us() - it->second;
                        decode_samples_++;
                        fed_at_.erase(fed_at_.begin(), it + 1);
                        break;
                    }
            } else if (idx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
                AMediaFormat *f = AMediaCodec_getOutputFormat(codec);
                LOGI("video", "Decoder output format: %s", AMediaFormat_toString(f));
                AMediaFormat_delete(f);
            }
        }
    }

    std::mutex video_mutex_;
    ANativeWindow *window_ = nullptr;
    AMediaCodec *codec_ = nullptr;
    std::thread output_;
    std::atomic<bool> output_running_{false}, failed_{false}, need_keyframe_{false};
    std::atomic<uint64_t> fed_{0}, rendered_{0}, errors_{0}, dropped_{0};
    uint32_t first_rtp_ = 0;
    std::vector<uint8_t> patched_, sps_in_, sps_out_;
    std::mutex timing_mutex_;
    std::deque<std::pair<int64_t, int64_t>> fed_at_;  // (pts, time fed)
    std::atomic<int64_t> decode_us_total_{0}, decode_samples_{0};

    SDL_AudioDeviceID audio_dev_ = 0;
    bool audio_failed_ = false;
    AudioDecoder audio_;
    unsigned audio_target_bytes_ = 0;
    std::atomic<unsigned> audio_queue_max_{0};
    std::atomic<uint64_t> audio_dropped_{0};
};

std::mutex g_sink_mutex;
AndroidSink *g_sink = nullptr;
ANativeWindow *g_pending_window = nullptr;  // surface that arrived before the sink existed

// ---- Fire TV remote ----

Key classify(const SDL_Keysym &k) {
    switch (k.scancode) {
        case SDL_SCANCODE_RETURN:
        case SDL_SCANCODE_KP_ENTER:
        case SDL_SCANCODE_SELECT:  // D-pad centre
            return Key::Ok;
        case SDL_SCANCODE_AC_BACK:
        case SDL_SCANCODE_ESCAPE:
            return Key::Back;
        case SDL_SCANCODE_UP:
            return Key::Up;
        case SDL_SCANCODE_DOWN:
            return Key::Down;
        case SDL_SCANCODE_LEFT:
            return Key::Left;
        case SDL_SCANCODE_RIGHT:
            return Key::Right;
        default:
            return Key::Other;
    }
}

bool is_menu_key(SDL_Scancode sc) { return sc == SDL_SCANCODE_MENU; }

uint16_t pad_button(SDL_Scancode sc) {
    switch (sc) {
        case SDL_SCANCODE_UP: return pad::kUp;
        case SDL_SCANCODE_DOWN: return pad::kDown;
        case SDL_SCANCODE_LEFT: return pad::kLeft;
        case SDL_SCANCODE_RIGHT: return pad::kRight;
        case SDL_SCANCODE_SELECT:
        case SDL_SCANCODE_RETURN: return pad::kA;
        case SDL_SCANCODE_AC_BACK:
        case SDL_SCANCODE_ESCAPE: return pad::kB;
        case SDL_SCANCODE_AUDIOPLAY: return pad::kNexus;
        case SDL_SCANCODE_AUDIOREWIND: return pad::kView;
        case SDL_SCANCODE_AUDIOFASTFORWARD: return pad::kMenu;
        default: return 0;
    }
}

std::string system_locale() {
    std::string out = "en-US";
    if (SDL_Locale *l = SDL_GetPreferredLocales()) {
        if (l[0].language) {
            out = l[0].language;
            if (l[0].country) out += std::string("-") + l[0].country;
        }
        SDL_free(l);
    }
    return out;
}

int tz_offset_minutes() {
    time_t now = time(nullptr);
    tm t{};
    localtime_r(&now, &t);
    return static_cast<int>(t.tm_gmtoff / 60);
}

const Platform kPlatform = {classify, is_menu_key, pad_button, system_locale, tz_offset_minutes, "Fire TV"};

// A file from the APK's assets.
std::string read_asset(const char *name) {
    std::string out;
    if (SDL_RWops *rw = SDL_RWFromFile(name, "rb")) {
        char buf[16384];
        size_t n;
        while ((n = SDL_RWread(rw, buf, 1, sizeof buf)) > 0) out.append(buf, n);
        SDL_RWclose(rw);
    }
    return out;
}

}  // namespace

extern "C" JNIEXPORT void JNICALL Java_uk_co_tdgalea_xbstreamtv_MainActivity_nativeSetVideoSurface(JNIEnv *env, jclass,
                                                                                                    jobject surface) {
    ANativeWindow *w = surface ? ANativeWindow_fromSurface(env, surface) : nullptr;
    std::lock_guard<std::mutex> lock(g_sink_mutex);
    if (g_sink) {
        g_sink->set_window(w);
    } else {
        if (g_pending_window) ANativeWindow_release(g_pending_window);
        g_pending_window = w;
    }
}

int main(int, char *[]) {
    SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER) != 0) {
        LOGE("main", "SDL_Init: %s", SDL_GetError());
        return 1;
    }
    std::string data = SDL_AndroidGetInternalStoragePath() ? SDL_AndroidGetInternalStoragePath() : ".";
    // Verbose logging: `adb shell setprop debug.xbstreamtv 1`, then restart the app.
    char prop[PROP_VALUE_MAX] = {};
    if (__system_property_get("debug.xbstreamtv", prop) > 0 && prop[0] == '1') {
        log_debug_enabled() = true;
        LOGI("main", "Verbose logging on");
    }
    LOGI("main", "xbStreamTV starting (Android API %d); data in %s", SDL_GetAndroidSDKVersion(), data.c_str());

    http::global_init();
    // Root certificates shipped in the APK (curl can't read Android's own store).
    std::string ca = read_asset("cacert.pem"), ca_path = data + "/cacert.pem";
    if (FILE *f = fopen(ca_path.c_str(), "wb")) {
        fwrite(ca.data(), 1, ca.size(), f);
        fclose(f);
        http::set_ca_bundle(ca_path);
    }

    // The UI surface needs alpha so the video shows through while streaming.
    SDL_GL_SetAttribute(SDL_GL_ALPHA_SIZE, 8);
    SDL_Window *win = SDL_CreateWindow("xbStreamTV", 0, 0, 1920, 1080, SDL_WINDOW_FULLSCREEN);
    SDL_Renderer *ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    SDL_RenderSetLogicalSize(ren, 1920, 1080);
    {
        SDL_RendererInfo ri{};
        SDL_GetRendererInfo(ren, &ri);
        int ow = 0, oh = 0;
        SDL_GetRendererOutputSize(ren, &ow, &oh);
        LOGI("main", "Renderer %s, output %dx%d", ri.name, ow, oh);
    }

    {
        AndroidSink sink;
        {
            std::lock_guard<std::mutex> lock(g_sink_mutex);
            g_sink = &sink;
            if (g_pending_window) sink.set_window(g_pending_window);
            g_pending_window = nullptr;
        }
        Auth auth(data + "/tokens.json");
        ui::Ui ui(ren, {"/system/fonts"});
        std::string logo_png = read_asset("logo.png");
        SDL_Texture *logo = logo_png.empty() ? nullptr : ui.load_image(logo_png, false);
        screens::set_logo(logo);
        {
            App app(auth, sink, ui, data + "/settings.json", kPlatform);
            app.load_home();
            auto t0 = std::chrono::steady_clock::now();
            while (app.tick(std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count()))
                SDL_Delay(16);
            app.shutdown();
        }
        std::lock_guard<std::mutex> lock(g_sink_mutex);
        g_sink = nullptr;
    }
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    LOGI("main", "Exit");
    SDL_Quit();
    // A fresh process next time: static state (curl, SDL) doesn't survive a second SDL_main cleanly.
    exit(0);
}
