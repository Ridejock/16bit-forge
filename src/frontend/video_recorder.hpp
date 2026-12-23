// SPDX-License-Identifier: MIT
#pragma once
// Gameplay recording: every emulated frame as a PNG, plus that frame's mixed audio,
// in a folder next to the program. A writer thread keeps disk I/O off the emulation thread.
#include "frontend/emulator.hpp"
#include "frontend/game_window.hpp"
#include "speedrun/movie.hpp"

#include <cstdint>
#include <memory>
#include <string>

namespace bitforge::frontend {

inline constexpr int kRecordMinScale = 1;
inline constexpr int kRecordMaxScale = 2;
inline constexpr int kRecordDefaultScale = 2;

struct RecordOptions {
    std::string parent;     // recordings/ (or the [record] folder=)
    std::string game;       // ROM stem
    int scale = kRecordDefaultScale;
    bool burn_input = true;
    Corner input_corner = Corner::BottomLeft;
    int volume = 100;
    int msu1_volume = 100;
};

// "<game>_<YYYYMMDD_HHMMSS>", with characters that cannot be a folder name replaced.
auto recording_folder_name(const std::string& game, int64_t unix_seconds) -> std::string;

class VideoRecorder {
public:
    VideoRecorder();
    VideoRecorder(const VideoRecorder&) = delete;
    auto operator=(const VideoRecorder&) -> VideoRecorder& = delete;
    ~VideoRecorder();

    // Creates the folder, opens audio.wav and starts the writer. "" or why it failed.
    auto start(const RecordOptions& options) -> std::string;
    // Drains the writer, closes the WAV and writes info.txt. Safe to call twice.
    auto stop() -> std::string;
    auto active() const -> bool { return active_; }
    auto folder() const -> const std::string& { return folder_; }
    auto frames() const -> uint64_t { return frames_; }
    auto samples() const -> uint64_t { return samples_; }
    auto width() const -> int { return width_; }
    auto height() const -> int { return height_; }

    auto set_volumes(int volume, int msu1_volume) -> void;
    auto set_burn_input(bool on, Corner corner) -> void;

    // One emulated frame at the game's picture size (times scale). If a later frame is
    // larger, the canvas grows and earlier PNGs are rewritten so the recording stays one size.
    // Optional input display is placed on the actual picture. Skipped when not recording.
    auto capture(const Emulator& emu) -> void;

private:
    struct Job;
    auto writer_loop() -> void;
    auto enqueue(Job job) -> void;
    auto wait_idle() -> void;
    auto grow_canvas(int width, int height) -> bool;
    auto rewrite_frame(uint64_t index) -> bool;

    bool active_ = false;
    std::string folder_;
    int scale_ = kRecordDefaultScale;
    bool burn_input_ = true;
    Corner input_corner_ = Corner::BottomLeft;
    int volume_ = 100;
    int msu1_volume_ = 100;
    int canvas_w_ = 0;  // native picture size of this recording so far
    int canvas_h_ = 0;
    int width_ = 0;     // canvas times scale, written to the PNGs
    int height_ = 0;
    uint64_t frames_ = 0;
    uint64_t samples_ = 0;
    std::string error_;

    struct Writer;
    std::unique_ptr<Writer> writer_;
};

}  // namespace bitforge::frontend
