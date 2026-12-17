// webOS (TV) app: fullscreen SDL window, Xbox stream decoded by the TV's hardware via SS4S/NDL.
// Launched by webOS as bin/xbstreamtv (appinfo "main") with launch-parameter JSON in argv[1].
// Tokens: $HOME/conf/tokens.json ($HOME is the app's directory, as Moonlight uses).
// Log: /tmp/xbstreamtv.log. Screens: sign-in (if needed) -> connecting -> stream; errors offer a retry.
#include <dlfcn.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <utility>
#include <sstream>
#include <string>
#include <thread>

#include <SDL2/SDL.h>

#include "app.hpp"
#include "audio_decoder.hpp"
#include "auth.hpp"
#include "screens.hpp"
#include "ui.hpp"
#include "http.hpp"
#include "log.hpp"
#include "ss4s.h"
#include "ss4s/module.h"
#include "stream.hpp"

using namespace xs;

// LG's NDL_DirectAudioCheckBufferSize (bytes still queued for playback), looked up at runtime
// so the app still starts where it doesn't exist. Returns -1 when unavailable.
int ndl_audio_buffered(unsigned int *remain) {
    using Fn = int (*)(unsigned int *);
    static Fn fn = [] {
        void *lib = dlopen("libNDL_directmedia.so.1", RTLD_NOW | RTLD_GLOBAL);
        Fn f = lib ? reinterpret_cast<Fn>(dlsym(lib, "NDL_DirectAudioCheckBufferSize")) : nullptr;
        LOGI("audio", "NDL audio buffer level %s", f ? "available" : "unavailable: no audio trimming");
        return f;
    }();
    return fn ? fn(remain) : -1;
}

namespace {

void app_setup() {
    char exe[512];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n > 0) {
        exe[n] = '\0';
        for (int i = 0; i < 2; i++)  // strip /bin/xbstreamtv
            if (char *slash = strrchr(exe, '/')) *slash = '\0';
        if (chdir(exe) != 0) perror("chdir");
    }
    if (getenv("APPID")) {
        if (!freopen("/tmp/xbstreamtv.log", "w", stderr)) perror("freopen");
        setvbuf(stderr, nullptr, _IOLBF, 0);
    }
    if (!getenv("EGL_PLATFORM")) setenv("EGL_PLATFORM", "wayland", 0);
    if (!getenv("XDG_RUNTIME_DIR")) setenv("XDG_RUNTIME_DIR", "/tmp/xdg", 0);
}

// Feeds H.264 access units to the hardware decoder. Opens the decoder on the first keyframe.
class Ss4sSink : public OutputSink {
public:
    explicit Ss4sSink(SS4S_Player *player) : player_(player) { set_audio_target_ms(40); }

    // Target NDL audio buffer; set before a stream starts.
    void set_audio_target_ms(int ms) override {
        audio_target_bytes_ = static_cast<unsigned>(ms) * AudioDecoder::kSampleRate / 1000 *
                              AudioDecoder::kChannels * sizeof(int16_t);
        LOGI("audio", "Target NDL audio buffer: %d ms", ms);
    }

    void video_frame(const std::byte *data, size_t size, bool keyframe, uint32_t) override {
        if (!opened_) {
            if (!keyframe) {
                need_keyframe_ = true;
                return;
            }
            SS4S_VideoInfo info = {};
            info.codec = SS4S_VIDEO_H264;
            info.width = 1920;
            info.height = 1080;
            info.frameRateNumerator = 60;
            info.frameRateDenominator = 1;
            int rc = SS4S_PlayerVideoOpen(player_, &info);
            LOGI("video", "Decoder open 1920x1080@60 -> %d", rc);
            if (rc != SS4S_VIDEO_OPEN_OK) {
                failed_ = true;
                return;
            }
            opened_ = true;
        }
        int flags = SS4S_VIDEO_FEED_DATA_FRAME_START | SS4S_VIDEO_FEED_DATA_FRAME_END;
        if (keyframe) flags |= SS4S_VIDEO_FEED_DATA_KEYFRAME;
        auto rc = SS4S_PlayerVideoFeed(player_, reinterpret_cast<const unsigned char *>(data), size,
                                       static_cast<SS4S_VideoFeedFlags>(flags));
        if (rc == SS4S_VIDEO_FEED_OK) {
            fed_++;
        } else {
            errors_++;
            if (rc == SS4S_VIDEO_FEED_REQUEST_KEYFRAME || rc == SS4S_VIDEO_FEED_ERROR) need_keyframe_ = true;
            if (errors_ <= 10) LOGW("video", "Feed result %d (frame %llu)", rc, (unsigned long long) fed_);
        }
    }

    // Opus -> PCM here (NDL on webOS 4 takes PCM/AAC/AC3, not Opus), then to the TV's audio.
    void audio_packet(const std::byte *data, size_t size, uint32_t rtp_ts) override {
        if (audio_failed_) return;
        if (!audio_opened_) {
            SS4S_AudioInfo info = {};
            info.codec = SS4S_AUDIO_PCM_S16LE;
            info.sampleRate = AudioDecoder::kSampleRate;
            info.numOfChannels = AudioDecoder::kChannels;
            info.samplesPerFrame = 960;
            info.appName = "xbStreamTV";
            info.streamName = "Xbox";
            int rc = SS4S_PlayerAudioOpen(player_, &info);
            LOGI("audio", "Audio open PCM 48k stereo -> %d", rc);
            if (rc != SS4S_AUDIO_OPEN_OK) {
                audio_failed_ = true;
                return;
            }
            audio_opened_ = true;
            audio_start_ = std::chrono::steady_clock::now();
        }
        audio_.decode(data, size, rtp_ts, [this](const int16_t *pcm, int samples) {
            size_t bytes = static_cast<size_t>(samples) * AudioDecoder::kChannels * sizeof(int16_t);
            // Keep NDL's buffer short. The console sends a burst of queued audio when the stream
            // connects, and NDL's "no delay" mode doesn't drain it (measured: a steady ~210 ms
            // backlog). Skip blocks while more than the target is buffered.
            unsigned int buffered = 0;
            if (ndl_audio_buffered(&buffered) == 0) {
                std::lock_guard<std::mutex> lock(level_mutex_);
                level_min_ = std::min(level_min_, buffered);
                level_max_ = std::max(level_max_, buffered);
            }
            if (buffered > audio_target_bytes_) {
                audio_dropped_ += samples;
                return;
            }
            auto rc = SS4S_PlayerAudioFeed(player_, reinterpret_cast<const unsigned char *>(pcm), bytes);
            if (rc != SS4S_AUDIO_FEED_OK && audio_feed_errors_++ < 10) LOGW("audio", "Feed result %d", rc);
            audio_fed_ += samples;
        });
    }

    // After the stream has stopped (no more callbacks): close the decoders and reset for a reconnect.
    void close() override {
        if (opened_) SS4S_PlayerVideoClose(player_);
        if (audio_opened_) SS4S_PlayerAudioClose(player_);
        opened_ = audio_opened_ = audio_failed_ = false;
        failed_ = need_keyframe_ = false;
        fed_ = errors_ = 0;
        audio_.reset();
        audio_feed_errors_ = audio_fed_ = audio_dropped_ = 0;
        take_buffer_range();
    }
    const AudioDecoder &audio() const { return audio_; }
    uint64_t audio_feed_errors() const { return audio_feed_errors_; }
    uint64_t audio_dropped() const { return audio_dropped_; }
    // Min/max NDL buffer level (bytes) seen before each feed since the last call; resets.
    std::pair<unsigned, unsigned> take_buffer_range() {
        std::lock_guard<std::mutex> lock(level_mutex_);
        auto r = std::make_pair(level_min_, level_max_);
        level_min_ = ~0u;
        level_max_ = 0;
        return r;
    }
    // PCM samples fed per second of wall time since audio opened (48000 = real time).
    double audio_feed_rate() const {
        double dt = std::chrono::duration<double>(std::chrono::steady_clock::now() - audio_start_).count();
        return dt > 0 ? audio_fed_ / dt : 0;
    }

    bool take_keyframe_request() override { return need_keyframe_.exchange(false); }
    bool failed() const override { return failed_; }
    uint64_t fed() const { return fed_; }
    uint64_t errors() const { return errors_; }

    void log_stats() override {
        LOGD("stats", "decoder fed %llu, feed errors %llu", (unsigned long long) fed_.load(),
             (unsigned long long) errors_.load());
        LOGD("stats", "audio: %llu samples decoded, %llu concealed, %llu decode errors, %llu feed errors",
             (unsigned long long) audio_.decoded(), (unsigned long long) audio_.concealed(),
             (unsigned long long) audio_.errors(), (unsigned long long) audio_feed_errors_.load());
        unsigned int ndl_remain = 0;
        int ndl_rc = ndl_audio_buffered(&ndl_remain);
        auto range = take_buffer_range();
        LOGD("stats", "audio buffer now %.0f ms (rc=%d), range %.0f-%.0f ms over last 5 s; "
                      "feed rate %.1f samples/s; dropped %.0f ms in total",
             ndl_remain / 192.0, ndl_rc, range.first == ~0u ? 0 : range.first / 192.0, range.second / 192.0,
             audio_feed_rate(), audio_dropped_ / 48.0);
    }

private:
    SS4S_Player *player_;
    bool opened_ = false;
    std::atomic<bool> failed_{false}, need_keyframe_{false};
    std::atomic<uint64_t> fed_{0}, errors_{0};
    AudioDecoder audio_;
    bool audio_opened_ = false, audio_failed_ = false;
    std::atomic<uint64_t> audio_feed_errors_{0}, audio_fed_{0}, audio_dropped_{0};
    unsigned audio_target_bytes_ = 0;
    std::mutex level_mutex_;
    unsigned level_min_ = ~0u, level_max_ = 0;
    std::chrono::steady_clock::time_point audio_start_{};
};

}  // namespace

namespace {

// webOS release from /var/run/nyx/os_info.json ("webos_release": "4.10.2"); empty if unknown.
std::string webos_release() {
    FILE *f = fopen("/var/run/nyx/os_info.json", "r");
    if (!f) return "";
    std::string text;
    char buf[2048];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, n);
    fclose(f);
    json j = json::parse(text, nullptr, false);
    std::string rel = j.is_object() ? j.value("webos_release", "") : "";
    LOGI("main", "webOS release %s (%s)", rel.c_str(), j.is_object() ? j.value("webos_name", "").c_str() : "?");
    return rel;
}

std::vector<int> version_parts(const std::string &v) {
    std::vector<int> out;
    size_t i = 0;
    while (i < v.size()) {
        out.push_back(atoi(v.c_str() + i));
        size_t dot = v.find('.', i);
        if (dot == std::string::npos) break;
        i = dot + 1;
    }
    return out;
}

// Does `version` satisfy a constraint list such as ">=3.5.0,<5" or "=4" (ss4s_modules.ini)?
// "=" compares only the parts given ("=4" is any 4.x); the others pad the shorter side with zeros.
bool version_matches(const std::vector<int> &version, const std::string &constraints) {
    size_t start = 0;
    while (start <= constraints.size()) {
        size_t end = constraints.find(',', start);
        std::string c = constraints.substr(start, end == std::string::npos ? std::string::npos : end - start);
        start = end == std::string::npos ? constraints.size() + 1 : end + 1;
        c.erase(std::remove(c.begin(), c.end(), ' '), c.end());
        if (c.empty()) continue;
        std::string op;
        while (!c.empty() && strchr("<>=", c[0])) op += c[0], c.erase(0, 1);
        std::vector<int> want = version_parts(c);
        int cmp = 0;
        size_t len = op == "=" ? want.size() : std::max(want.size(), version.size());
        for (size_t i = 0; i < len && cmp == 0; i++) {
            int a = i < version.size() ? version[i] : 0, b = i < want.size() ? want[i] : 0;
            cmp = (a > b) - (a < b);
        }
        bool ok = op == ">=" ? cmp >= 0 : op == "<=" ? cmp <= 0 : op == ">" ? cmp > 0 : op == "<" ? cmp < 0 : cmp == 0;
        if (!ok) return false;
    }
    return true;
}

struct OutputModule {
    std::string id, group, os_version;
    std::vector<std::string> conflicts;
    bool audio = false, video = false;
    int weight = 0;
};

// The module list we ship next to the modules (lib/ss4s_modules.ini), as generated by SS4S.
std::vector<OutputModule> read_module_list() {
    std::vector<OutputModule> out;
    char exe[4096];
    ssize_t len = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (len <= 0) return out;
    exe[len] = 0;
    std::string dir = exe;
    dir = dir.substr(0, dir.rfind('/'));  // .../bin
    std::ifstream f(dir + "/../lib/ss4s_modules.ini");
    std::string line;
    while (std::getline(f, line)) {
        if (line.empty() || line[0] == ';') continue;
        if (line[0] == '[') {
            out.push_back({});
            out.back().id = line.substr(1, line.find(']') - 1);
            continue;
        }
        size_t eq = line.find('=');
        if (out.empty() || eq == std::string::npos) continue;
        auto trim = [](std::string v) {
            v.erase(0, v.find_first_not_of(" \t"));
            v.erase(v.find_last_not_of(" \t\r") + 1);
            return v;
        };
        std::string key = trim(line.substr(0, eq)), val = trim(line.substr(eq + 1));
        OutputModule &m = out.back();
        if (key == "audio") m.audio = val == "true";
        else if (key == "video") m.video = val == "true";
        else if (key == "weight") m.weight = atoi(val.c_str());
        else if (key == "group") m.group = val;
        else if (key == "os_version") m.os_version = val;
        else if (key == "conflicts") {
            std::stringstream ss(val);
            for (std::string c; std::getline(ss, c, ',');) m.conflicts.push_back(trim(c));
        }
    }
    return out;
}

// SS4S output modules for this TV, as Moonlight picks them: among modules whose os_version fits
// this webOS release, the heaviest video module that loads, then for audio the same module if it
// does audio, else the heaviest audio module that loads and doesn't conflict with it.
// $XS_SS4S_MODULE overrides both.
std::pair<std::string, std::string> pick_output_modules() {
    if (const char *m = getenv("XS_SS4S_MODULE")) return {m, m};
    std::vector<int> version = version_parts(webos_release());
    std::vector<OutputModule> mods = read_module_list();
    std::stable_sort(mods.begin(), mods.end(), [](auto &a, auto &b) { return a.weight > b.weight; });
    auto fits = [&](const OutputModule &m) {
        return m.id != "dummy" && (version.empty() || m.os_version.empty() || version_matches(version, m.os_version));
    };
    auto conflicts = [](const OutputModule &a, const OutputModule &b) {
        auto hits = [](const OutputModule &x, const OutputModule &y) {
            for (const auto &c : x.conflicts)
                if (c == y.id || (!y.group.empty() && c == y.group)) return true;
            return false;
        };
        return hits(a, b) || hits(b, a);
    };
    const OutputModule *video = nullptr;
    for (const auto &m : mods) {
        if (!m.video || !fits(m)) continue;
        bool ok = SS4S_ModuleCheck(m.id.c_str(), SS4S_MODULE_CHECK_VIDEO) & SS4S_MODULE_CHECK_VIDEO;
        LOGI("main", "Video module %s: %s", m.id.c_str(), ok ? "ok" : "unavailable");
        if (ok) {
            video = &m;
            break;
        }
    }
    if (!video) {
        LOGW("main", "No video module passed its check; trying ndl-webos4");
        return {"ndl-webos4", "ndl-webos4"};
    }
    if (video->audio && (SS4S_ModuleCheck(video->id.c_str(), SS4S_MODULE_CHECK_AUDIO) & SS4S_MODULE_CHECK_AUDIO))
        return {video->id, video->id};
    for (const auto &m : mods) {
        if (!m.audio || !fits(m) || &m == video || conflicts(m, *video)) continue;
        bool ok = SS4S_ModuleCheck(m.id.c_str(), SS4S_MODULE_CHECK_AUDIO) & SS4S_MODULE_CHECK_AUDIO;
        LOGI("main", "Audio module %s: %s", m.id.c_str(), ok ? "ok" : "unavailable");
        if (ok) return {video->id, m.id};
    }
    LOGW("main", "No audio module passed its check; using %s for audio too", video->id.c_str());
    return {video->id, video->id};
}

// Local offset from UTC, from the TV's zone (/etc/localtime).
int tz_offset_minutes() {
    time_t now = time(nullptr);
    tm t{};
    localtime_r(&now, &t);
    return static_cast<int>(t.tm_gmtoff / 60);
}

// The TV's UI language as a BCP-47 tag, read from the system settings file; en-US if unknown.
std::string system_locale() {
    for (const char *path : {"/var/luna/preferences/localeInfo", "/var/run/localeInfo"}) {
        std::ifstream f(path);
        if (!f) continue;
        try {
            json j = json::parse(f);
            const json *li = j.contains("localeInfo") ? &j["localeInfo"] : &j;
            std::string ui = li->at("locales").value("UI", "");
            if (!ui.empty()) return ui;
        } catch (...) {}
    }
    if (const char *lang = getenv("LANG")) {
        std::string l = lang;
        l = l.substr(0, l.find('.'));
        std::replace(l.begin(), l.end(), '_', '-');
        if (l.size() >= 2 && l != "C" && l != "POSIX") return l;
    }
    return "en-US";
}

Key classify(const SDL_Keysym &k) {
    switch (k.scancode) {
        case SDL_SCANCODE_RETURN:
        case SDL_SCANCODE_KP_ENTER:
        case SDL_SCANCODE_SELECT:
            return Key::Ok;
        case SDL_SCANCODE_WEBOS_BACK:  // the remote's Back (SDL-webOS custom scancode)
        case SDL_SCANCODE_AC_BACK:
        case SDL_SCANCODE_ESCAPE:
            return Key::Back;
        case SDL_SCANCODE_WEBOS_EXIT:
            return Key::Exit;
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

bool is_menu_key(SDL_Scancode sc) { return sc == SDL_SCANCODE_WEBOS_EXIT; }

// Remote button -> gamepad button while streaming (0 = not a gamepad button).
uint16_t pad_button(SDL_Scancode sc) {
    switch (static_cast<int>(sc)) {
        case SDL_SCANCODE_UP: return pad::kUp;
        case SDL_SCANCODE_DOWN: return pad::kDown;
        case SDL_SCANCODE_LEFT: return pad::kLeft;
        case SDL_SCANCODE_RIGHT: return pad::kRight;
        case SDL_SCANCODE_RETURN:
        case SDL_SCANCODE_KP_ENTER:
        case SDL_SCANCODE_WEBOS_GREEN: return pad::kA;
        case SDL_SCANCODE_WEBOS_BACK:
        case SDL_SCANCODE_ESCAPE:
        case SDL_SCANCODE_WEBOS_RED: return pad::kB;
        case SDL_SCANCODE_WEBOS_BLUE: return pad::kX;
        case SDL_SCANCODE_WEBOS_YELLOW: return pad::kY;
        case SDL_SCANCODE_0:  // the Guide button never reaches apps on webOS 4
        case SDL_SCANCODE_WEBOS_GUIDE: return pad::kNexus;
        case SDL_SCANCODE_WEBOS_CH_UP: return pad::kMenu;
        case SDL_SCANCODE_WEBOS_CH_DOWN: return pad::kView;
        default: return 0;
    }
}

const Platform kPlatform = {classify, is_menu_key, pad_button, system_locale, tz_offset_minutes, "TV"};

}  // namespace

int main(int argc, char *argv[]) {
    app_setup();
    // Verbose logging: XS_DEBUG=1, or create conf/debug in the app folder.
    if (getenv("XS_DEBUG") || access("conf/debug", F_OK) == 0) log_debug_enabled() = true;
    LOGI("main", "xbStreamTV starting; APPID=%s HOME=%s", getenv("APPID") ? getenv("APPID") : "-",
         getenv("HOME") ? getenv("HOME") : "-");
    if (argc > 1) LOGI("main", "Launch params: %s", argv[1]);

    http::global_init();
    if (access("/etc/ssl/certs/ca-certificates.crt", R_OK) == 0) http::set_ca_bundle("/etc/ssl/certs/ca-certificates.crt");

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER) != 0) {
        LOGE("main", "SDL_Init: %s", SDL_GetError());
        return 1;
    }
    SDL_SetHint(SDL_HINT_WEBOS_ACCESS_POLICY_KEYS_BACK, "true");
    SDL_SetHint(SDL_HINT_WEBOS_ACCESS_POLICY_KEYS_EXIT, "true");

    SS4S_Config config = {};
    auto [video_module, audio_module] = pick_output_modules();
    config.videoDriver = video_module.c_str();
    config.audioDriver = audio_module.c_str();
    if (SS4S_Init(argc, argv, &config) != 0) {
        LOGE("main", "SS4S_Init failed");
        return 1;
    }
    SDL_Window *win = SDL_CreateWindow("xbStreamTV", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, 1920,
                                       1080, SDL_WINDOW_FULLSCREEN);
    SDL_Renderer *ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    SDL_RenderSetLogicalSize(ren, 1920, 1080);
    {
        SDL_RendererInfo ri{};
        SDL_GetRendererInfo(ren, &ri);
        int ow = 0, oh = 0, ww = 0, wh = 0;
        SDL_GetRendererOutputSize(ren, &ow, &oh);
        SDL_GetWindowSize(win, &ww, &wh);
        LOGI("main", "Renderer %s, output %dx%d, window %dx%d", ri.name, ow, oh, ww, wh);
    }
    SS4S_PostInit(argc, argv);
    LOGI("main", "webOS output modules: video %s, audio %s", SS4S_GetVideoModuleName() ? SS4S_GetVideoModuleName() : "none",
         SS4S_GetAudioModuleName() ? SS4S_GetAudioModuleName() : "none");

    SS4S_Player *player = SS4S_PlayerOpen();
    int ret = 0;
    {
        Ss4sSink sink(player);
        std::string home = getenv("HOME") ? getenv("HOME") : ".";
        Auth auth(home + "/conf/tokens.json");
        ui::Ui ui(ren, {"/usr/share/fonts", home + "/fonts"});
        SDL_Texture *logo = nullptr;
        if (FILE *f = fopen("logo.png", "rb")) {
            std::string bytes;
            char buf[16384];
            size_t n;
            while ((n = fread(buf, 1, sizeof buf, f)) > 0) bytes.append(buf, n);
            fclose(f);
            logo = ui.load_image(bytes, false);
        }
        screens::set_logo(logo);
        App app(auth, sink, ui, home + "/conf/settings.json", kPlatform);
        app.load_home();
        auto t0 = std::chrono::steady_clock::now();
        while (app.tick(std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count()))
            SDL_Delay(16);
        app.shutdown();
    }
    SS4S_PlayerClose(player);
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SS4S_Quit();
    SDL_Quit();
    LOGI("main", "Exit %d", ret);
    return ret;
}
