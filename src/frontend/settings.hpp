// SPDX-License-Identifier: MIT
#pragma once
#include "frontend/game_window.hpp"
#include "frontend/input.hpp"
#include "frontend/rewind.hpp"
#include "frontend/window_placement.hpp"
#include "speedrun/movie.hpp"
#include "speedrun/movie_journal.hpp"
#include "speedrun/splits.hpp"
#include "utils/logging.hpp"
#include "video/video_backend.hpp"
#include <array>
#include <string>
#include <vector>

namespace bitforge::frontend {

// [timer]: the run timer's view.
struct TimerConfig {
    speedrun::Method primary = speedrun::Method::Real;  // deltas, golds and the PB go by this one
    bool overlay = false;                               // the compact timer over the game picture
    Corner corner = Corner::TopRight;
};

// [race]: race mode (speedrun/race.hpp).
struct RaceConfig {
    bool enabled = false;            // on at start-up too (a game booted then starts clean)
    bool write_verification = true;  // a verified finish writes <splits>.attempt-<n>.verified.json
};

// [bridge]: localhost automation bridge (frontend/bridge.hpp). 0 = off.
struct BridgeConfig {
    int port = 0;  // 127.0.0.1 only, 1..65535
    std::string folder = "bridge";  // path commands stay inside this folder
    std::string token;              // empty: generate a session token on start
};

// [record]: gameplay video (PNG folder + WAV).
struct RecordConfig {
    std::string folder = "recordings";
    int scale = 2;                 // 1 or 2; 2x nearest-neighbour
    bool burn_input_display = true;
};

// [input_display]: buttons over the game picture. Window and recordings are independent.
struct InputDisplayConfig {
    bool show = false;
    Corner corner = Corner::BottomLeft;
};

// [movie]: input movies (speedrun/movie.hpp).
struct MovieConfig {
    bool read_only = true;                               // a state load during playback keeps playing
    speedrun::MovieEnd at_end = speedrun::MovieEnd::Pause;
    std::string author;                                  // written into new movies
    bool attempt_movies = true;                          // a verified run's movie: movies/<rom>/attempt-<n>.bfm
    bool overlay = true;                                 // the REC / PLAY badge in the game window
    int flush_frames = speedrun::kDefaultFlushFrames;    // a recording goes to its journal this often
};

// [window]: where the main and game windows were (restored place and size, per display) and the
// display fullscreen goes to (empty: the game window's own).
struct WindowConfig {
    WindowGeometry main;
    WindowGeometry game;
    DisplayRef fullscreen;
};

struct Settings {
    static constexpr int kMinScale = 1;
    static constexpr int kMaxScale = 4;
    static constexpr int kDefaultScale = 3;
    static constexpr size_t kMaxRecent = 8;

    int scale = kDefaultScale;
    bool integer_scaling = true;
    bool aspect_8_7 = false;
    bool show_log = true;
    bool show_messages = true;  // on-screen messages in the game window (save/load state)
    video::BackendKind renderer = video::BackendKind::Gpu;  // falls back to SDL_Renderer if GPU fails
    std::string filter = "nearest";                         // a preset name from shaders/presets.ini
    int volume = 100;                                       // percent, 0-100
    int msu1_volume = 100;                                  // MSU-1 audio, percent of the volume
    bool muted = false;
    bool audio_sync = false;  // pace emulation by the audio queue instead of the timer
    std::vector<std::string> recent_roms;  // newest first
    KeyMap keys = default_key_map();                // keyboard, pad 1
    HotkeyMap hotkeys = default_hotkeys();          // [hotkeys]: keyboard and any pad
    SpeedConfig speed;                              // [speed]: rewind, fast-forward
    std::array<PortConfig, kPadCount> ports{};      // [pad1]..[pad5]
    PortDevices port_devices = kDefaultPortDevices; // [ports]: what's in console ports 1 and 2
    PointerConfig pointer;                          // [ports]: mouse speed, scope crosshair
    TimerConfig timer;                              // [timer]
    RaceConfig race;                                // [race]
    BridgeConfig bridge;                            // [bridge]
    RecordConfig record;                            // [record]
    InputDisplayConfig input_display;               // [input_display]
    MovieConfig movie;                              // [movie]
    WindowConfig window;                            // [window]
    bool show_timer = false;                        // the Timer tab is open

    // [log]: per-sink level and log file, per-channel enable. Applied to utils::Logger.
    struct Log {
        std::array<utils::LogLevel, utils::kLogSinkCount> level{utils::LogLevel::Info, utils::LogLevel::Info};
        std::array<bool, utils::kLogSinkCount> file{true, false};  // logs/system.log on, logs/emu_trace.log off
        std::array<bool, utils::kLogChannelCount> channel = [] {
            std::array<bool, utils::kLogChannelCount> on{};
            on.fill(true);
            return on;
        }();
    };
    Log log;

    auto add_recent(const std::string& path) -> void;

    // Plain INI next to the executable. Missing or unknown keys keep their defaults.
    auto load(const std::string& path) -> void;
    auto save(const std::string& path) const -> bool;
};

} // namespace bitforge::frontend
