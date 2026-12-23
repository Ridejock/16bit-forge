// SPDX-License-Identifier: MIT
#pragma once
#include "frontend/audio.hpp"
#include "frontend/bridge.hpp"
#include "frontend/emu_thread.hpp"
#include "frontend/emulator.hpp"
#include "frontend/game_window.hpp"
#include "frontend/input.hpp"
#include "frontend/input_display.hpp"
#include "frontend/memory_panel.hpp"
#include "frontend/settings.hpp"
#include "frontend/timer_panel.hpp"
#include "utils/log_view.hpp"

#include <SDL3/SDL.h>
#include <array>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace bitforge::frontend {

struct LaunchOptions {
    std::string rom;               // boot this ROM on start, if set
    uint64_t exit_after_frames = 0;  // 0 = run until the user quits (used by headless smoke tests)
    std::optional<video::BackendKind> renderer;  // overrides (and saves) View > Renderer
    std::string filter;                          // overrides (and saves) View > Filter
    std::string screenshot;                      // with exit_after_frames: save the game window here (BMP)
    std::string record_audio;                    // record core + device audio to <stem>_core.wav / <stem>_device.wav
    std::optional<int> bridge_port;              // --bridge-port; otherwise Settings::bridge.port (0 = off)
};

// PCSX2-style shell: an ImGui main window (menus, library, debug panels, status bar)
// plus a separate game window that only shows the emulated picture. This is the UI thread
// (SDL events, both windows, ImGui); emulation and audio run on the EmuThread.
class App {
public:
    App() = default;
    App(const App&) = delete;
    auto operator=(const App&) -> App& = delete;
    ~App();

    auto init() -> bool;
    auto run(const LaunchOptions& options) -> int;

private:
    // The UI loop waits at most this long for the next emulated frame before drawing anyway.
    static constexpr uint64_t kUiWaitNs = EmuThread::kFrameNs;

    auto ui_frame() -> void;
    auto finish_smoke_run() -> void;

    // Lifecycle
    auto boot(const std::string& path) -> void;
    auto stop() -> void;
    auto shutdown() -> void;

    // Events, routed by SDL window id
    auto handle_event(const SDL_Event& event) -> void;
    auto handle_game_event(const SDL_Event& event) -> void;

    // Main-window UI
    auto draw_ui() -> void;
    auto draw_menu_bar() -> void;
    auto draw_library() -> void;
    auto draw_controls() -> void;
    auto draw_port_controls(int port) -> void;
    auto draw_console_ports() -> void;
    auto send_input() -> void;                       // pads, mouse and scope to the emulation thread
    auto present_game(const FrameImage& image) -> void;  // with the Super Scope crosshair
    auto set_mouse_captured(bool on) -> void;
    auto uses(bitforge::Device device) const -> bool;
    auto draw_log_panel() -> void;
    auto draw_state_menu(bool save) -> void;
    auto toggle_pause() -> void;
    auto refresh_slots() -> void;
    auto save_slot(int slot) -> void;
    auto load_slot(int slot) -> void;
    auto state_hotkey(SDL_Keycode key, SDL_Keymod mod) -> bool;  // F1-F10 load, Shift+F1-F10 save
    auto set_status(std::string text) -> void;
    // set_status, plus an on-screen message in the game window (if View > On-screen messages).
    auto notify(std::string text) -> void;
    auto apply_log_settings() -> void;
    auto sync_input_settings() -> void;
    auto draw_status_bar() -> void;
    auto timeline_hint_height() -> float;
    auto timeline_block_height() -> float;
    auto sync_timeline() -> void;
    auto draw_timeline() -> void;
    auto clear_timeline() -> void;
    auto play_from(uint64_t id) -> void;
    auto save_moment(uint64_t id, int slot) -> void;
    auto draw_video_menus() -> void;
    auto draw_record_menu() -> void;
    auto draw_audio_menu() -> void;
    auto apply_record_settings() -> void;
    auto toggle_video_recording() -> void;
    auto draw_audio_panel() -> void;
    auto draw_speed_panel() -> void;
    auto draw_cheats_panel() -> void;
    auto sync_cheats() -> void;  // fetches the running game's list when the game changed
    auto apply_cheats() -> void;
    auto add_cheat(bitforge::CheatEntry entry) -> void;
    auto toggle_memory_panel() -> void;
    auto apply_speed_settings() -> void;
    auto draw_hotkey_rows() -> void;
    auto set_core_recording(bool on, const std::string& path = {}) -> void;
    auto set_device_recording(bool on, const std::string& path = {}) -> void;
    auto recording_path(const char* kind) const -> std::string;
    auto request_stop() -> void;
    auto request_quit() -> void;

    // Race mode (speedrun/race.hpp). request_race asks first when turning it on (the game
    // restarts) or off during a race run (the run stops counting); set_race does it.
    auto request_race(bool on) -> void;
    auto set_race(bool on) -> void;
    auto draw_race_prompt() -> void;
    // True when race mode blocks `guard`; the first time per guard (until race mode is switched
    // again) it also says so in the status bar and the game window.
    auto race_blocks(speedrun::Guard guard) -> bool;
    // The hover text on a control race mode greys out (nothing when race mode is off).
    auto race_tooltip(speedrun::Guard guard) const -> void;

    // Movies (app_movie.cpp): the Movie menu, its dialogs, the prompt for a movie made with
    // another ROM, the one for a recording a crash left unfinished, the status bar entry and the
    // game window badge.
    enum class MovieDialog : uint8_t { None, RecordPowerOn, RecordState, Play };
    struct PendingMovie {
        speedrun::Movie movie;
        std::string path;
        uint8_t mismatch = 0;  // speedrun::MovieMismatch bits
    };
    static auto running_version() -> std::string;  // "16bit Forge <version>", as movies and verification files say
    auto apply_movie_settings() -> void;
    auto draw_movie_menu() -> void;
    auto show_movie_dialog(MovieDialog kind) -> void;
    auto take_movie_dialog() -> void;
    auto record_movie(speedrun::MovieStart start, const std::string& path) -> void;
    auto open_movie(const std::string& path) -> void;
    auto play_movie(speedrun::Movie movie, const std::string& path) -> void;
    auto stop_movie() -> void;
    auto watch_movie() -> void;
    auto draw_movie_prompt() -> void;
    // A recording that never stopped leaves its journal (<movie>.bfm.part): asked about at start-up
    // (those under movies/) and before recording to or playing its movie. Recover / Discard.
    auto find_unfinished_movies() -> void;
    auto unfinished_movie(const std::string& movie_path) -> bool;  // true: it has one, now asked about
    auto draw_movie_recovery() -> void;
    auto draw_movie_status() -> void;
    auto movie_badge(int& width, int& height, Corner& corner) const -> std::vector<uint32_t>;
    static void SDLCALL on_movie_chosen(void* userdata, const char* const* files, int filter);

    auto open_rom_dialog() -> void;
    auto scan_roms() -> void;
    auto place_game_window() -> void;
    // Multiple displays: the connected ones (refreshed when one comes or goes), each window's place
    // and size kept in settings_.window, and the display fullscreen goes to.
    auto refresh_displays() -> void;
    auto restore_window(SDL_Window* window, const WindowGeometry& saved) -> bool;
    auto remember_window(SDL_Window* window, WindowGeometry& saved) -> void;
    auto remember_windows() -> void;
    auto toggle_fullscreen() -> void;
    auto draw_fullscreen_menu() -> void;
    auto view_options() const -> ViewOptions;
    auto current_filter() const -> const video::FilterPreset&;
    auto apply_view() -> void;
    auto update_game_title() -> void;
    auto save_settings() -> void;

    static void SDLCALL on_file_chosen(void* userdata, const char* const* files, int filter);

    SDL_Window* main_window_ = nullptr;
    SDL_Renderer* main_renderer_ = nullptr;
    bool imgui_ready_ = false;

    GameWindow game_;
    EmuThread emu_thread_;  // owns the Emulator and drives the AudioOutput
    Bridge bridge_;         // destroyed first (declared after): its thread calls into emu_thread_
    std::vector<DisplayInfo> displays_;
    bool window_moved_ = false;  // a window event since the last remember_windows()
    EmuStatus status_;      // its last published status, refreshed every UI frame
    InputManager input_;
    Settings settings_;
    std::vector<video::FilterPreset> filters_;  // from shaders/presets.ini
    utils::LogView system_log_{utils::LogSink::System};
    utils::LogView emu_log_{utils::LogSink::Emulation};

    // File > Save/Load State: one thumbnail texture (on the main renderer) per slot, reloaded
    // when the slot file changes.
    struct SlotView {
        SDL_Texture* texture = nullptr;
        std::string path;
        std::filesystem::file_time_type mtime{};
        std::string when;  // local time it was saved, empty if the slot is empty
        int64_t timestamp = 0;
        uint64_t frame = 0;
        uint32_t version = 0;
        int thumb_w = 0;
        int thumb_h = 0;
    };
    std::array<SlotView, Emulator::kStateSlots> slots_{};
    // Rewind timeline: one texture per snapshot still in the history, oldest first.
    // Ids come from the rewind buffer and are never reused, so a texture stays with its moment.
    struct TimelineView {
        uint64_t id = 0;
        uint64_t frame = 0;
        SDL_Texture* texture = nullptr;
        int w = 0;
        int h = 0;
    };
    std::vector<TimelineView> timeline_{};
    std::string status_text_;  // shown in the status bar for a few seconds
    uint64_t status_until_ns_ = 0;

    std::string base_dir_;
    std::string settings_path_;
    std::string roms_dir_;
    std::vector<std::string> library_;
    int library_selected_ = -1;

    bool quit_ = false;
    bool stop_requested_ = false;
    bool show_controls_ = false;
    bool show_audio_ = false;
    bool show_speed_ = false;
    bool show_cheats_ = false;
    // The Cheats tab's copy of the running game's list (the emulation thread owns the real one).
    std::vector<bitforge::CheatEntry> cheats_;
    std::string cheats_rom_;
    std::array<char, 128> cheat_code_{};
    std::array<char, 128> cheat_description_{};
    std::string cheat_error_;
    bool show_memory_ = false;
    bool select_memory_ = false;  // bring the Memory tab to the front on the next frame
    bool select_timer_ = false;   // ...and the Timer tab
    enum class RacePrompt : uint8_t { None, TurnOn, TurnOff };
    RacePrompt race_prompt_ = RacePrompt::None;
    uint32_t race_told_ = 0;  // speedrun::guard_bit()s already reported since race mode was switched
    MemoryPanel memory_panel_{emu_thread_};
    TimerPanel timer_panel_{emu_thread_, settings_.timer};
    auto timer_hotkey(SDL_Keycode key, uint64_t when_ns) -> bool;  // main window: a timer key, handled
    // While waiting for a key: index into kPadButtons, or kPadButtons.size() + hotkey; else -1
    // (gamepad binds live in input_).
    int binding_button_ = -1;
    bool shown_pattern_title_ = false;
    // Host mouse over the game window, for the SNES Mouse (captured, relative) and the Super
    // Scope (absolute position, in window pixels).
    bool mouse_captured_ = false;
    bool pointer_inside_ = false;
    float pointer_x_ = 0.f;
    float pointer_y_ = 0.f;
    bitforge::ScopeInput scope_aim_;
    std::vector<uint32_t> overlay_;  // the frame with the crosshair drawn in
    std::string screenshot_path_;  // LaunchOptions: saved when the exit-after-frames count is reached

    // SDL may call the file-dialog callback on another thread.
    std::mutex dialog_mutex_;
    std::optional<std::string> dialog_result_;
    MovieDialog movie_dialog_ = MovieDialog::None;  // the one open (under dialog_mutex_)
    std::optional<std::string> movie_dialog_path_;   // its answer (under dialog_mutex_)
    std::optional<PendingMovie> movie_prompt_;       // waiting on "another ROM?"
    struct UnfinishedMovie {
        std::string journal;    // its path
        speedrun::Journal read; // what it holds
        std::string why;        // why it can't be read ("" when it can)
    };
    std::vector<std::string> unfinished_movies_;     // journals still to ask about
    std::optional<UnfinishedMovie> movie_recovery_;  // the one being asked about
    uint64_t movie_ends_seen_ = 0;
};

} // namespace bitforge::frontend
