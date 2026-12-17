// The app's screens and flow (sign-in, start screen, settings, streaming), shared by every platform.
// Each platform supplies its video/audio output (OutputSink) and remote-control mapping (Platform),
// creates the SDL window, renderer and ui::Ui, then calls App::tick() once per frame.
#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include <SDL2/SDL.h>

#include "auth.hpp"
#include "stream.hpp"
#include "ui.hpp"

namespace xs {

// Hardware video and audio output for a stream.
class OutputSink : public MediaSink {
public:
    // Audio latency target; set before a stream starts.
    virtual void set_audio_target_ms(int ms) = 0;
    // True once after the decoder lost its place and wants a keyframe.
    virtual bool take_keyframe_request() = 0;
    // The decoder couldn't open: the stream is ended with an error.
    virtual bool failed() const = 0;
    // After the stream has stopped (no more callbacks): close the decoders and reset for a reconnect.
    virtual void close() = 0;
    // Debug statistics, every 5 s while streaming (verbose logging only).
    virtual void log_stats() {}
};

// What a remote button means on the app's own screens.
enum class Key { None, Ok, Back, Exit, Up, Down, Left, Right, Other };

struct Platform {
    // Remote buttons on the app's screens.
    Key (*classify)(const SDL_Keysym &key);
    // While streaming: the remote button that opens the stream menu.
    bool (*is_menu_key)(SDL_Scancode sc);
    // While streaming: remote button -> gamepad button bit (pad::k*), 0 = none.
    uint16_t (*pad_button)(SDL_Scancode sc);
    // The system's UI language (BCP-47) and offset from UTC, sent to the console.
    std::string (*locale)();
    int (*tz_offset_minutes)();
    // Platform word for messages, e.g. "TV".
    const char *device = "TV";
};

class App {
public:
    App(Auth &auth, OutputSink &sink, ui::Ui &ui, std::string settings_path, const Platform &platform);
    ~App();

    // Sign in if needed, then load the profile and consoles and show the start screen.
    void load_home();
    // One pass of the main loop: input, stream housekeeping, drawing. False when the app should exit.
    bool tick(double t);
    void shutdown();

    class Impl;

private:
    std::unique_ptr<Impl> impl_;
};

}  // namespace xs
