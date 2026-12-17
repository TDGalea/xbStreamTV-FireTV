// Screens and flow shared by every platform; see app.hpp.
#include "app.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "http.hpp"
#include "log.hpp"
#include "screens.hpp"

namespace xs {

namespace {

// Short readable form of the console's disconnect message content (JSON fields flattened).
std::string disconnect_detail(const std::string &raw) {
    if (raw.empty() || raw == "\"\"" || raw == "{}") return "";
    json j = json::parse(raw, nullptr, false);
    if (j.is_object() && j.contains("reason") && j["reason"].is_string()) {
        // Reasons seen so far; anything else is shown as the console sent it.
        static const std::pair<const char *, const char *> known[] = {
            {"KickByNewSession", "another device started streaming from this Xbox."},
            {"KickForNoClientConnection", "the Xbox stopped hearing from this TV."},
            {"KickForStopCommand", "the stream was stopped."},
            {"KickForBeingIdle", "no controller input for a while."},
            {"KickForServerShutdown", "the Xbox was turned off."},
        };
        std::string code = j["reason"];
        for (const auto &[k, text] : known)
            if (code == k) return std::string(text) + " (" + code + ")";
    }
    std::string out;
    if (j.is_object()) {
        for (auto it = j.begin(); it != j.end(); ++it) {
            if (!out.empty()) out += ", ";
            out += it.key() + " " + (it->is_string() ? it->get<std::string>() : it->dump());
        }
    } else {
        out = raw;
    }
    if (out.size() > 160) out = out.substr(0, 157) + "...";
    return out;
}

void log_stats(Stream &stream, OutputSink &sink) {
    const auto &s = stream.stats();
    LOGD("stats", "received %llu frames (%llu key), audio packets %llu", (unsigned long long) s.video_frames,
         (unsigned long long) s.keyframes, (unsigned long long) s.audio_packets);
    sink.log_stats();
    if (auto r = stream.recovery_stats())
        LOGD("stats", "rtp: %llu packets, %llu missing, %llu recovered (%llu rtx), %llu lost, %llu nacks, "
                      "%llu keyframe requests",
             (unsigned long long) r->packets, (unsigned long long) r->missing, (unsigned long long) r->recovered,
             (unsigned long long) r->rtx, (unsigned long long) r->lost, (unsigned long long) r->nacks,
             (unsigned long long) r->plis);
}

// User settings, saved as conf/settings.json.
struct Settings {
    static constexpr unsigned kBitrates[] = {0, 20000, 15000, 10000, 8000, 5000};  // kbit/s; 0 = Auto
    static constexpr int kAudio[] = {20, 40, 60, 80, 100};                         // ms
    int bitrate = 0;  // index into kBitrates
    int audio = 1;    // index into kAudio

    void load(const std::string &path) {
        FILE *f = fopen(path.c_str(), "r");
        if (!f) return;
        std::string text;
        char buf[1024];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, n);
        fclose(f);
        json j = json::parse(text, nullptr, false);
        if (!j.is_object()) return;
        unsigned kbps = j.value("max_kbps", 0u);
        int ms = j.value("audio_buffer_ms", 40);
        for (int i = 0; i < 6; i++)
            if (kBitrates[i] == kbps) bitrate = i;
        for (int i = 0; i < 5; i++)
            if (kAudio[i] == ms) audio = i;
    }
    void save(const std::string &path) const {
        std::string text = json{{"max_kbps", kBitrates[bitrate]}, {"audio_buffer_ms", kAudio[audio]}}.dump(2);
        if (FILE *f = fopen(path.c_str(), "w")) {
            fwrite(text.data(), 1, text.size(), f);
            fclose(f);
        }
    }
    std::vector<screens::SettingRow> rows() const {
        std::string b = kBitrates[bitrate] ? std::to_string(kBitrates[bitrate] / 1000) + " Mbit/s" : "Auto";
        return {{"Maximum bitrate", b,
                 "Lower it if the picture stutters or breaks up on WiFi. Auto is about 13 Mbit/s."},
                {"Audio buffer", std::to_string(kAudio[audio]) + " ms",
                 "Raise it if you hear crackles; lower means less audio delay."}};
    }
};

const char *kRetryHint = "OK  Try again          BACK  Back";

// Screens, and a worker thread for the slow parts (sign-in, profile, starting a session).
// The main thread owns SDL: it draws the current screen and handles the remote.
}  // namespace

class App::Impl {
public:
    Impl(Auth &auth, OutputSink &sink, ui::Ui &ui, std::string settings_path, const Platform &platform)
        : auth_(auth), sink_(sink), ui_(ui), settings_path_(std::move(settings_path)), platform_(platform) {
        settings_.load(settings_path_);
    }
    ~Impl() {
        shutdown();
        if (avatar_) SDL_DestroyTexture(avatar_);
        for (SDL_GameController *c : controllers_) SDL_GameControllerClose(c);
    }

    enum class Screen { SignIn, Busy, Home, Settings, Streaming, Error };

    // Sign in if needed, then load the profile and consoles and show the start screen.
    void load_home() {
        run([this] { job_home(); }, auth_.has_refresh_token() ? "Loading your profile" : "");
        on_error_ok_ = [this] { load_home(); };
        on_error_back_ = [this] { quit_ = true; };
    }

    // One pass of the main loop: input, stream housekeeping, drawing. False when the app should exit.
    bool tick(double t) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT) return false;
            if (controller_event(e)) continue;
            if (e.type != SDL_KEYDOWN && e.type != SDL_KEYUP) continue;
            if (current() == Screen::Streaming && !menu_open_) {
                stream_key(e.key, e.type == SDL_KEYDOWN);
                continue;
            }
            if (e.type != SDL_KEYDOWN) continue;
            LOGI("input", "Key scancode %d", e.key.keysym.scancode);
            on_key(platform_.classify(e.key.keysym));
        }
        if (quit_) return false;
        if (current() == Screen::Streaming) {
            flush_releases();
            watch_stream();
        }
        if (current() == Screen::Home) maybe_refresh();
        draw(current(), t);
        return true;
    }

    void shutdown() {
        {
            std::lock_guard<std::mutex> lock(m_);
            cancel_ = true;
            if (stream_) stream_->cancel();
        }
        finish_worker();
        stop_stream();
    }

private:
    Screen current() {
        std::lock_guard<std::mutex> lock(m_);
        return screen_;
    }

    void set_screen(Screen s) {
        std::lock_guard<std::mutex> lock(m_);
        screen_ = s;
    }

    // Starts `job` on the worker thread (after the previous one), showing a busy screen titled
    // `busy_title` unless it is empty.
    void run(std::function<void()> job, const std::string &busy_title) {
        finish_worker();
        stop_stream();  // a failed attempt may have left a session open
        {
            std::lock_guard<std::mutex> lock(m_);
            cancel_ = false;
            if (!busy_title.empty()) {
                busy_title_ = busy_title;
                busy_detail_.clear();
                screen_ = Screen::Busy;
            }
        }
        job_finished_ = false;
        worker_ = std::thread([this, job = std::move(job)] {
            try {
                job();
            } catch (const Auth::Cancelled &) {
                LOGI("main", "Sign-in cancelled");
            } catch (const Stream::Cancelled &) {
                LOGI("main", "Connection cancelled");
            } catch (const Auth::SignInRejected &e) {
                LOGW("main", "%s", e.what());
                rejected_ = true;  // main thread restarts at sign-in
            } catch (const std::exception &e) {
                LOGE("main", "%s", e.what());
                std::string title;
                {
                    std::lock_guard<std::mutex> lock(m_);
                    title = failure_title_;
                }
                show_error(title, e.what());
            }
            job_finished_ = true;
        });
    }

    void on_key(Key k) {
        switch (current()) {
            case Screen::SignIn:
                if (k == Key::Back || k == Key::Exit) quit_ = true;
                break;
            case Screen::Busy:
                if (k == Key::Back || k == Key::Exit) {
                    std::lock_guard<std::mutex> lock(m_);
                    cancel_ = true;
                    if (stream_) stream_->cancel();
                    busy_title_ = "Cancelling...";
                    busy_detail_.clear();
                    after_cancel_ = true;
                }
                break;
            case Screen::Home:
                home_key(k);
                break;
            case Screen::Settings:
                if (k == Key::Up) settings_focus_ = 0;
                else if (k == Key::Down) settings_focus_ = 1;
                else if (k == Key::Left || k == Key::Right) {
                    int d = k == Key::Right ? 1 : -1;
                    int &v = settings_focus_ == 0 ? settings_.bitrate : settings_.audio;
                    int n = settings_focus_ == 0 ? 6 : 5;
                    v = std::clamp(v + d, 0, n - 1);
                } else if (k == Key::Back || k == Key::Exit || k == Key::Ok) {
                    settings_.save(settings_path_);
                    LOGI("main", "Settings saved: max %u kbit/s, audio %d ms", Settings::kBitrates[settings_.bitrate],
                         Settings::kAudio[settings_.audio]);
                    set_screen(Screen::Home);
                }
                break;
            case Screen::Streaming:  // only reached with the in-stream menu open
                if (k == Key::Up) menu_focus_ = std::max(0, menu_focus_ - 1);
                else if (k == Key::Down) menu_focus_ = std::min(2, menu_focus_ + 1);
                else if (k == Key::Back || k == Key::Exit) menu_open_ = false;
                else if (k == Key::Ok) {
                    menu_open_ = false;
                    if (menu_focus_ == 1) {
                        stop_stream();
                        set_screen(Screen::Home);
                        last_refresh_ = {};  // refresh the console list now
                    } else if (menu_focus_ == 2) {
                        quit_ = true;
                    }
                }
                break;
            case Screen::Error:
                if (k == Key::Ok && on_error_ok_) on_error_ok_();
                else if ((k == Key::Back || k == Key::Exit) && on_error_back_) on_error_back_();
                break;
        }
    }

    // While streaming: Exit opens the menu, other remote buttons drive the virtual gamepad.
    void stream_key(const SDL_KeyboardEvent &k, bool down) {
        if (down && platform_.is_menu_key(k.keysym.scancode)) {
            LOGI("input", "Exit: stream menu");
            release_pad();
            menu_open_ = true;
            menu_focus_ = 0;
            return;
        }
        uint16_t bit = platform_.pad_button(k.keysym.scancode);
        if (!bit) {
            if (down && !k.repeat) LOGI("input", "Unmapped key scancode %d", k.keysym.scancode);
            return;
        }
        if (down && k.repeat) return;  // still held
        auto now = std::chrono::steady_clock::now();
        if (down) {
            pending_release_ &= ~bit;
            pressed_at_[__builtin_ctz(bit)] = now;
            set_pad(pad_buttons_ | bit);
        } else if (now - pressed_at_[__builtin_ctz(bit)] < kMinHold) {
            pending_release_ |= bit;  // released too quickly for the console to notice: hold a bit longer
        } else {
            set_pad(pad_buttons_ & ~bit);
        }
    }

    // Releases buttons whose minimum hold time has passed (called every tick while streaming).
    void flush_releases() {
        if (!pending_release_) return;
        auto now = std::chrono::steady_clock::now();
        uint16_t buttons = pad_buttons_;
        for (int b = 0; b < 16; b++)
            if ((pending_release_ & (1u << b)) && now - pressed_at_[b] >= kMinHold) {
                buttons &= ~(1u << b);
                pending_release_ &= ~(1u << b);
            }
        set_pad(buttons);
    }

    void set_pad(uint16_t buttons) {
        if (buttons == pad_buttons_) return;
        pad_buttons_ = buttons;
        LOGD("input", "remote buttons 0x%04x", buttons);
        send_pad();
    }

    // The console sees one gamepad: the remote's buttons plus every connected controller.
    void send_pad() {
        GamepadState g = controller_state();
        g.buttons |= pad_buttons_;
        if (stream_) stream_->send_gamepad(g);
    }

    void release_pad() {
        pending_release_ = 0;
        pad_buttons_ = 0;
        send_pad();
    }

    // ---- Game controllers (SDL GameController: USB/Bluetooth pads) ----

    // Handles controller events; true if `e` was one.
    bool controller_event(const SDL_Event &e) {
        switch (e.type) {
            case SDL_CONTROLLERDEVICEADDED:
                if (SDL_GameController *c = SDL_GameControllerOpen(e.cdevice.which)) {
                    LOGI("input", "Controller connected: %s", SDL_GameControllerName(c));
                    controllers_.push_back(c);
                }
                return true;
            case SDL_CONTROLLERDEVICEREMOVED:
                for (auto it = controllers_.begin(); it != controllers_.end(); ++it)
                    if (SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(*it)) == e.cdevice.which) {
                        LOGI("input", "Controller disconnected: %s", SDL_GameControllerName(*it));
                        SDL_GameControllerClose(*it);
                        controllers_.erase(it);
                        break;
                    }
                if (current() == Screen::Streaming) send_pad();
                return true;
            case SDL_CONTROLLERAXISMOTION:
                if (current() == Screen::Streaming && !menu_open_) send_pad();
                return true;
            case SDL_CONTROLLERBUTTONDOWN:
            case SDL_CONTROLLERBUTTONUP:
                break;
            default:
                return false;
        }
        bool down = e.type == SDL_CONTROLLERBUTTONDOWN;
        auto b = static_cast<SDL_GameControllerButton>(e.cbutton.button);
        if (current() == Screen::Streaming && !menu_open_) {
            GamepadState g = controller_state();
            // View + Menu together opens the stream menu (the remote's menu button also does).
            if ((g.buttons & (pad::kView | pad::kMenu)) == (pad::kView | pad::kMenu)) {
                LOGI("input", "View+Menu: stream menu");
                menu_open_ = true;
                menu_focus_ = 0;
                pad_buttons_ = pending_release_ = 0;
                if (stream_) stream_->send_gamepad({});
                return true;
            }
            send_pad();
            return true;
        }
        if (!down) return true;
        Key k = Key::Other;
        switch (b) {
            case SDL_CONTROLLER_BUTTON_A: k = Key::Ok; break;
            case SDL_CONTROLLER_BUTTON_B: k = Key::Back; break;
            case SDL_CONTROLLER_BUTTON_DPAD_UP: k = Key::Up; break;
            case SDL_CONTROLLER_BUTTON_DPAD_DOWN: k = Key::Down; break;
            case SDL_CONTROLLER_BUTTON_DPAD_LEFT: k = Key::Left; break;
            case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: k = Key::Right; break;
            default: break;
        }
        LOGD("input", "Controller button %d", b);
        if (k != Key::Other) on_key(k);
        return true;
    }

    // Combined state of every connected controller (buttons OR-ed, the largest stick/trigger values).
    GamepadState controller_state() const {
        static const std::pair<SDL_GameControllerButton, uint16_t> map[] = {
            {SDL_CONTROLLER_BUTTON_A, pad::kA},
            {SDL_CONTROLLER_BUTTON_B, pad::kB},
            {SDL_CONTROLLER_BUTTON_X, pad::kX},
            {SDL_CONTROLLER_BUTTON_Y, pad::kY},
            {SDL_CONTROLLER_BUTTON_BACK, pad::kView},
            {SDL_CONTROLLER_BUTTON_START, pad::kMenu},
            {SDL_CONTROLLER_BUTTON_GUIDE, pad::kNexus},
            {SDL_CONTROLLER_BUTTON_LEFTSHOULDER, pad::kLB},
            {SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, pad::kRB},
            {SDL_CONTROLLER_BUTTON_LEFTSTICK, pad::kLS},
            {SDL_CONTROLLER_BUTTON_RIGHTSTICK, pad::kRS},
            {SDL_CONTROLLER_BUTTON_DPAD_UP, pad::kUp},
            {SDL_CONTROLLER_BUTTON_DPAD_DOWN, pad::kDown},
            {SDL_CONTROLLER_BUTTON_DPAD_LEFT, pad::kLeft},
            {SDL_CONTROLLER_BUTTON_DPAD_RIGHT, pad::kRight},
        };
        auto bigger = [](int16_t a, int v) { return std::abs(v) > std::abs(a) ? static_cast<int16_t>(v) : a; };
        // SDL: stick up is negative, triggers 0..32767. The console: up is positive, triggers 0..65535.
        auto flip = [](int v) { return std::clamp(-v, -32767, 32767); };
        GamepadState g;
        for (SDL_GameController *c : controllers_) {
            for (const auto &[button, bit] : map)
                if (SDL_GameControllerGetButton(c, button)) g.buttons |= bit;
            g.left_x = bigger(g.left_x, SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_LEFTX));
            g.left_y = bigger(g.left_y, flip(SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_LEFTY)));
            g.right_x = bigger(g.right_x, SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_RIGHTX));
            g.right_y = bigger(g.right_y, flip(SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_RIGHTY)));
            g.left_trigger = std::max<uint16_t>(g.left_trigger,
                                                SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_TRIGGERLEFT) * 2);
            g.right_trigger = std::max<uint16_t>(g.right_trigger,
                                                 SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) * 2);
        }
        return g;
    }

    // Start screen: reload the console list quietly every 10 s.
    void maybe_refresh() {
        auto now = std::chrono::steady_clock::now();
        if (!job_finished_ || now - last_refresh_ < std::chrono::seconds(10)) return;
        last_refresh_ = now;
        finish_worker();
        job_finished_ = false;
        worker_ = std::thread([this] {
            try {
                Stream lister(auth_, sink_);
                auto consoles = lister.list_consoles();
                std::lock_guard<std::mutex> lock(m_);
                if (screen_ == Screen::Home) set_consoles(consoles);
            } catch (const std::exception &e) {
                LOGW("main", "Console refresh failed: %s", e.what());
            }
            job_finished_ = true;
        });
    }

    // With m_ held. Keeps the focused console focused if it is still there.
    void set_consoles(const std::vector<Console> &consoles) {
        std::string focused_id = home_.focus >= 1 && home_.focus <= static_cast<int>(consoles_.size())
                                     ? consoles_[home_.focus - 1].server_id
                                     : "";
        consoles_ = consoles;
        home_.consoles.clear();
        for (const auto &c : consoles) home_.consoles.push_back({c.name, c.type, c.power_state});
        int n = static_cast<int>(consoles.size());
        if (home_.focus > n) home_.focus = n;
        for (int i = 0; i < n; i++)
            if (consoles[i].server_id == focused_id) home_.focus = i + 1;
    }

    void home_key(Key k) {
        std::unique_lock<std::mutex> lock(m_);
        auto &h = home_;
        if (h.confirm_sign_out) {
            if (k == Key::Left || k == Key::Right) h.dialog_focus ^= 1;
            else if (k == Key::Back) h.confirm_sign_out = false;
            else if (k == Key::Ok) {
                h.confirm_sign_out = false;
                if (h.dialog_focus == 0) {
                    lock.unlock();
                    sign_out();
                }
            }
            return;
        }
        int n = static_cast<int>(h.consoles.size());
        switch (k) {
            case Key::Left:
                if (h.focus >= 1 && (h.focus - 1) % screens::kConsoleColumns > 0) h.focus--;
                else if (h.focus >= 1) h.focus = -1;  // leftmost tile -> Settings
                break;
            case Key::Right:
                if (h.focus <= 0) h.focus = n > 0 ? 1 : h.focus;
                else if ((h.focus - 1) % screens::kConsoleColumns < screens::kConsoleColumns - 1 && h.focus < n)
                    h.focus++;
                break;
            case Key::Up:
                if (h.focus == 0) h.focus = -1;
                else if (h.focus > screens::kConsoleColumns) h.focus -= screens::kConsoleColumns;
                break;
            case Key::Down:
                if (h.focus == -1) h.focus = 0;
                else if (h.focus >= 1 && h.focus + screens::kConsoleColumns <= n) h.focus += screens::kConsoleColumns;
                break;
            case Key::Ok:
                if (h.focus == -1) {
                    screen_ = Screen::Settings;
                    settings_focus_ = 0;
                } else if (h.focus == 0) {
                    h.confirm_sign_out = true;
                    h.dialog_focus = 1;
                } else if (h.focus <= n) {
                    Console c = consoles_[h.focus - 1];
                    lock.unlock();
                    connect(c);
                }
                break;
            case Key::Back:
            case Key::Exit:
                quit_ = true;
                break;
            default:
                break;
        }
    }

    void connect(const Console &c) {
        set_failure_title("Couldn\xE2\x80\x99t connect");
        run([this, c] { job_connect(c); }, "Connecting to " + c.name);
        on_error_ok_ = [this, c] { connect(c); };
        on_error_back_ = [this] { set_screen(Screen::Home); };
    }

    void sign_out() {
        LOGI("main", "Signing out");
        finish_worker();
        auth_.sign_out();
        {
            std::lock_guard<std::mutex> lock(m_);
            home_ = {};
            consoles_.clear();
            avatar_bytes_.clear();
            avatar_dirty_ = true;
        }
        load_home();
    }

    // Worker: sign in (if needed), then profile + consoles -> Home.
    void job_home() {
        set_failure_title("Couldn\xE2\x80\x99t sign in");
        if (!auth_.has_refresh_token()) {
            {
                std::lock_guard<std::mutex> lock(m_);
                signin_ = {};
                screen_ = Screen::SignIn;
            }
            while (!auth_.has_refresh_token()) {
                try {
                    auth_.login(
                        [this](const std::string &uri, const std::string &code, int expires_in) {
                            LOGI("auth", "Sign-in code shown (expires in %d s)", expires_in);
                            std::lock_guard<std::mutex> lock(m_);
                            signin_.uri = uri;
                            signin_.code = code;
                            code_deadline_ = std::chrono::steady_clock::now() + std::chrono::seconds(expires_in);
                        },
                        [this] { return cancel_.load(); });
                } catch (const Auth::Expired &) {
                    LOGI("auth", "Code expired; getting a new one");
                    std::lock_guard<std::mutex> lock(m_);
                    signin_.code.clear();
                }
            }
            set_busy("Loading your profile", "");
        }
        set_failure_title("Couldn\xE2\x80\x99t load your profile");
        Profile p = auth_.profile();
        std::string pic;
        if (!p.picture_url.empty()) {
            auto r = http::get(p.picture_url + (p.picture_url.find('?') == std::string::npos ? "?" : "&") +
                               "w=208&h=208&format=png");
            if (r.ok()) pic = r.body;
            else LOGW("main", "Gamerpic download failed (%ld)", r.status);
        }
        set_busy("Loading your profile", "Finding your consoles");
        Stream lister(auth_, sink_);
        auto consoles = lister.list_consoles();
        for (const auto &c : consoles)
            LOGI("main", "Console: %s (%s) %s", c.name.c_str(), c.type.c_str(), c.power_state.c_str());

        std::lock_guard<std::mutex> lock(m_);
        if (cancel_) throw Stream::Cancelled();
        home_.gamertag = p.gamertag;
        home_.real_name = p.real_name;
        home_.email = p.email;
        home_.focus = 1;
        set_consoles(consoles);
        home_.confirm_sign_out = false;
        last_refresh_ = std::chrono::steady_clock::now();
        avatar_bytes_ = pic;
        avatar_dirty_ = true;
        screen_ = Screen::Home;
    }

    // Worker: start a session on console `c` -> Streaming.
    void job_connect(const Console &c) {
        StreamOptions opts;
        opts.max_kbps = Settings::kBitrates[settings_.bitrate];
        opts.locale = platform_.locale();
        opts.tz_offset_minutes = platform_.tz_offset_minutes();
        LOGI("main", "Session locale %s, UTC offset %d min", opts.locale.c_str(), opts.tz_offset_minutes);
        sink_.set_audio_target_ms(Settings::kAudio[settings_.audio]);
        auto stream = std::make_unique<Stream>(auth_, sink_, opts);
        Stream *sp = stream.get();
        {
            std::lock_guard<std::mutex> lock(m_);
            if (cancel_) throw Stream::Cancelled();
            stream_ = std::move(stream);
            busy_detail_ = "Starting the stream";
        }
        sp->start(c.server_id);
        last_stats_ = std::chrono::steady_clock::now();
        std::lock_guard<std::mutex> lock(m_);
        if (cancel_) throw Stream::Cancelled();
        screen_ = Screen::Streaming;
    }

    void watch_stream() {
        if (!stream_->running()) {
            auto why = stream_->end_reason();
            std::string detail = disconnect_detail(stream_->end_detail());  // before stop_stream() frees it
            LOGI("main", "Stream ended (%d)", static_cast<int>(why));
            stop_stream();
            std::string text = why == Stream::EndReason::ConsoleDisconnected
                                   ? "Your Xbox ended the stream."
                                   : "The connection to your Xbox was lost.";
            if (!detail.empty()) text += "\n\nReason given: " + detail;
            show_error("The stream ended", text);
            set_error_hint("OK  Reconnect          BACK  Back");
            return;
        }
        if (sink_.take_keyframe_request()) stream_->request_keyframe();
        if (sink_.failed()) {
            stop_stream();
            show_error("Couldn\xE2\x80\x99t start the video",
                       std::string("The ") + platform_.device + "\xE2\x80\x99s video decoder failed to open.");
            return;
        }
        if (std::chrono::steady_clock::now() - last_stats_ > std::chrono::seconds(5)) {
            log_stats(*stream_, sink_);
            last_stats_ = std::chrono::steady_clock::now();
        }
    }

    void draw(Screen screen, double t) {
        // Worker finished a cancelled job, or the saved sign-in was rejected: decide where to go.
        if (rejected_.exchange(false)) {
            load_home();  // no token any more -> sign-in screen
            return;
        }
        if (after_cancel_ && job_finished_) {
            after_cancel_ = false;
            finish_worker();
            stop_stream();
            std::lock_guard<std::mutex> lock(m_);
            if (home_.gamertag.empty()) {
                quit_ = true;  // cancelled before the start screen ever loaded
                return;
            }
            screen_ = screen = Screen::Home;
        }

        if (screen == Screen::Streaming && menu_open_) {
            screens::stream_menu(ui_, menu_focus_);
            SDL_RenderPresent(ui_.renderer());
            drew_transparent_ = false;
            drew_idle_ = 0;
            return;
        }
        if (screen == Screen::Streaming) {
            // Transparent: the hardware video plane is underneath. Only needs drawing once.
            int idle = stream_ ? stream_->idle_kick_seconds() : 0;
            if (idle) {
                if (idle != drew_idle_) {
                    screens::idle_warning(ui_, idle);
                    SDL_RenderPresent(ui_.renderer());
                    drew_idle_ = idle;
                    drew_transparent_ = false;
                }
                return;
            }
            drew_idle_ = 0;
            if (!drew_transparent_) {
                ui_.clear({0, 0, 0, 0});
                SDL_RenderPresent(ui_.renderer());
                drew_transparent_ = true;
            }
            return;
        }
        drew_transparent_ = false;
        std::unique_lock<std::mutex> lock(m_);
        if (avatar_dirty_) {
            if (avatar_) SDL_DestroyTexture(avatar_);
            avatar_ = avatar_bytes_.empty() ? nullptr : ui_.load_image(avatar_bytes_, true);
            avatar_dirty_ = false;
        }
        switch (screen) {
            case Screen::SignIn: {
                screens::SignIn s = signin_;
                s.seconds_left = std::max(
                    0.0, std::chrono::duration<double>(code_deadline_ - std::chrono::steady_clock::now()).count());
                lock.unlock();
                screens::sign_in(ui_, s, t);
                break;
            }
            case Screen::Busy: {
                std::string title = busy_title_, detail = busy_detail_;
                lock.unlock();
                screens::busy(ui_, title, detail, t);
                break;
            }
            case Screen::Home: {
                screens::Home h = home_;
                h.avatar = avatar_;
                lock.unlock();
                screens::home(ui_, h);
                break;
            }
            case Screen::Settings:
                lock.unlock();
                screens::settings(ui_, settings_.rows(), settings_focus_);
                break;
            case Screen::Error: {
                std::string title = err_title_, msg = err_msg_, hint = err_hint_;
                lock.unlock();
                screens::error(ui_, title, msg, hint);
                break;
            }
            case Screen::Streaming:
                break;
        }
        SDL_RenderPresent(ui_.renderer());
    }

    void show_error(const std::string &title, const std::string &msg) {
        std::lock_guard<std::mutex> lock(m_);
        err_title_ = title;
        err_msg_ = msg;
        err_hint_ = kRetryHint;
        screen_ = Screen::Error;
    }

    void set_error_hint(const std::string &hint) {
        std::lock_guard<std::mutex> lock(m_);
        err_hint_ = hint;
    }

    void set_failure_title(const std::string &title) {
        std::lock_guard<std::mutex> lock(m_);
        failure_title_ = title;
    }

    void set_busy(const std::string &title, const std::string &detail) {
        std::lock_guard<std::mutex> lock(m_);
        busy_title_ = title;
        busy_detail_ = detail;
        screen_ = Screen::Busy;
    }

    void finish_worker() {
        if (worker_.joinable()) worker_.join();
    }

    // Main thread only, with the worker finished or not touching the stream.
    void stop_stream() {
        std::unique_ptr<Stream> s;
        {
            std::lock_guard<std::mutex> lock(m_);
            s = std::move(stream_);
        }
        if (!s) return;
        pad_buttons_ = pending_release_ = 0;
        menu_open_ = false;
        s->stop();
        sink_.close();
    }

    Auth &auth_;
    OutputSink &sink_;
    ui::Ui &ui_;
    std::thread worker_;
    std::atomic<bool> job_finished_{true};
    std::mutex m_;
    Screen screen_ = Screen::Busy;
    screens::SignIn signin_;
    screens::Home home_;
    std::vector<Console> consoles_;
    std::string avatar_bytes_;
    bool avatar_dirty_ = false;
    SDL_Texture *avatar_ = nullptr;
    std::chrono::steady_clock::time_point code_deadline_{};
    std::string busy_title_, busy_detail_, err_title_, err_msg_, err_hint_;
    std::string failure_title_ = "Something went wrong";
    std::function<void()> on_error_ok_, on_error_back_;
    std::unique_ptr<Stream> stream_;
    std::atomic<bool> cancel_{false}, quit_{false}, after_cancel_{false}, rejected_{false};
    bool drew_transparent_ = false;
    int drew_idle_ = 0;  // seconds shown on the idle banner, 0 = none
    std::chrono::steady_clock::time_point last_stats_{}, last_refresh_{};
    std::string settings_path_;
    Settings settings_;
    int settings_focus_ = 0;
    static constexpr auto kMinHold = std::chrono::milliseconds(150);
    uint16_t pad_buttons_ = 0, pending_release_ = 0;
    std::chrono::steady_clock::time_point pressed_at_[16]{};
    bool menu_open_ = false;
    int menu_focus_ = 0;
    const Platform &platform_;
    std::vector<SDL_GameController *> controllers_;
};

App::App(Auth &auth, OutputSink &sink, ui::Ui &ui, std::string settings_path, const Platform &platform)
    : impl_(std::make_unique<Impl>(auth, sink, ui, std::move(settings_path), platform)) {}
App::~App() = default;
void App::load_home() { impl_->load_home(); }
bool App::tick(double t) { return impl_->tick(t); }
void App::shutdown() { impl_->shutdown(); }

}  // namespace xs
