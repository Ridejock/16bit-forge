// SPDX-License-Identifier: MIT
// Gameplay recording and the input display. Recording writes one PNG per emulated frame plus
// that frame's mixed audio; the count includes fast-forward, frame advance and bridge steps,
// skips pause and rewind, records a normal game at its native size, keeps a constant PNG
// size across a hi-res change, names the folder
// from the game and a timestamp, and still works in race mode. The input display draws the
// input the game received (including a movie's), and sits in the chosen corner.
// Headless, no ROM files.
#include "test_rom.hpp"
#include "frontend/bridge.hpp"
#include "frontend/emu_thread.hpp"
#include "frontend/emulator.hpp"
#include "frontend/game_window.hpp"
#include "frontend/input.hpp"
#include "frontend/input_display.hpp"
#include "frontend/png.hpp"
#include "frontend/settings.hpp"
#include "frontend/video_recorder.hpp"
#include "speedrun/movie.hpp"
#include "speedrun/race.hpp"

#include <SDL3/SDL.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

using namespace bitforge;
using namespace bitforge::frontend;
using namespace bitforge::speedrun;
namespace fs = std::filesystem;

namespace {

int checks_failed = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::printf("\n    check failed: %s (line %d)", #cond, __LINE__);    \
            checks_failed++;                                                     \
        }                                                                        \
    } while (0)

auto scratch_dir() -> fs::path {
    const fs::path dir = fs::temp_directory_path() / "bitforge_record_tests";
    fs::remove_all(dir);
    fs::create_directories(dir);
    return dir;
}

auto png_count(const fs::path& dir) -> int {
    int n = 0;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (entry.path().extension() == ".png") n++;
    }
    return n;
}

auto png_size(const fs::path& path, int& width, int& height) -> bool {
    std::ifstream in(path, std::ios::binary);
    unsigned char hdr[24]{};
    in.read(reinterpret_cast<char*>(hdr), 24);
    if (!in || hdr[0] != 0x89 || hdr[1] != 'P') return false;
    width = (hdr[16] << 24) | (hdr[17] << 16) | (hdr[18] << 8) | hdr[19];
    height = (hdr[20] << 24) | (hdr[21] << 16) | (hdr[22] << 8) | hdr[23];
    return width > 0 && height > 0;
}

auto wav_frames(const fs::path& path) -> uint64_t {
    std::ifstream in(path, std::ios::binary);
    unsigned char hdr[44]{};
    in.read(reinterpret_cast<char*>(hdr), 44);
    if (!in) return 0;
    const uint32_t data = static_cast<uint32_t>(hdr[40] | (hdr[41] << 8) | (hdr[42] << 16) | (hdr[43] << 24));
    return data / 4;
}

auto read_info(const fs::path& path) -> std::string {
    std::ifstream in(path);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

auto info_size_matches(const fs::path& folder, int width, int height) -> bool {
    const std::string info = read_info(folder / "info.txt");
    return info.find("width=" + std::to_string(width)) != std::string::npos &&
           info.find("height=" + std::to_string(height)) != std::string::npos;
}

auto boot(Emulator& emu, const fs::path& dir, uint8_t variant = 1, bool hires = false) -> void {
    emu.set_data_dir(dir.string());
    CHECK(emu.load(test_rom::write_test_rom(variant, false, hires)));
}

auto record_frames(Emulator& emu, VideoRecorder& rec, int frames) -> uint64_t {
    uint64_t samples = 0;
    for (int i = 0; i < frames; i++) {
        emu.run_frame();
        rec.capture(emu);
        samples += emu.audio_samples().size() / 2;
    }
    return samples;
}

auto test_folder_name() -> void {
    const std::string name = recording_folder_name("TEST ROM 1", 0);
    CHECK(name.starts_with("TEST ROM 1_"));
    CHECK(name.size() == std::string("TEST ROM 1_").size() + 15);  // YYYYMMDD_HHMMSS
    const std::string cleaned = recording_folder_name("a/b:c", 0);
    CHECK(cleaned.find('/') == std::string::npos);
    CHECK(cleaned.find(':') == std::string::npos);
}

auto test_record_counts_and_size() -> void {
    const fs::path dir = scratch_dir();
    Emulator emu;
    boot(emu, dir);
    VideoRecorder rec;
    RecordOptions options;
    options.parent = (dir / "recordings").string();
    options.game = emu.rom_stem();
    options.scale = 1;
    options.burn_input = false;
    CHECK(rec.start(options).empty());
    CHECK(rec.active());
    const uint64_t samples = record_frames(emu, rec, 8);
    CHECK(rec.frames() == 8);
    CHECK(rec.samples() == samples);
    const std::string folder = rec.folder();
    CHECK(rec.stop().empty());
    CHECK(!rec.active());
    CHECK(png_count(folder) == 8);
    CHECK(fs::exists(fs::path(folder) / "frame_000001.png"));
    CHECK(fs::exists(fs::path(folder) / "frame_000008.png"));
    CHECK(wav_frames(fs::path(folder) / "audio.wav") == samples);
    int w = 0;
    int h = 0;
    CHECK(png_size(fs::path(folder) / "frame_000001.png", w, h));
    CHECK(w == emu.width() && h == emu.height());
    CHECK(info_size_matches(folder, w, h));
    const std::string info = read_info(fs::path(folder) / "info.txt");
    CHECK(info.find("frames=8") != std::string::npos);
    CHECK(info.find("sample_rate=32040") != std::string::npos);
    CHECK(info.find("ffmpeg ") != std::string::npos);
    CHECK(fs::path(folder).filename().string().starts_with(emu.rom_stem() + "_"));
}

auto test_scale_2x() -> void {
    const fs::path dir = scratch_dir();
    Emulator emu;
    boot(emu, dir, 2);
    VideoRecorder rec;
    RecordOptions options;
    options.parent = (dir / "recordings").string();
    options.game = emu.rom_stem();
    options.scale = 2;
    options.burn_input = false;
    CHECK(rec.start(options).empty());
    record_frames(emu, rec, 1);
    const std::string folder = rec.folder();
    rec.stop();
    int w = 0;
    int h = 0;
    CHECK(png_size(fs::path(folder) / "frame_000001.png", w, h));
    CHECK(w == emu.width() * 2 && h == emu.height() * 2);
}

auto test_native_size() -> void {
    const fs::path dir = scratch_dir();
    Emulator emu;
    boot(emu, dir, 3);
    for (int i = 0; i < 4; i++) emu.run_frame();
    CHECK(emu.width() == 256);
    CHECK(emu.height() == 224 || emu.height() == 239);
    VideoRecorder rec;
    RecordOptions options;
    options.parent = (dir / "recordings").string();
    options.game = emu.rom_stem();
    options.scale = 1;
    options.burn_input = false;
    CHECK(rec.start(options).empty());
    emu.run_frame();
    rec.capture(emu);
    const std::string folder = rec.folder();
    rec.stop();
    int w = 0;
    int h = 0;
    CHECK(png_size(fs::path(folder) / "frame_000001.png", w, h));
    CHECK(w == emu.width() && h == emu.height());
    CHECK(w < 512 && h < 478);  // no black pad on a game that never grows
}

auto test_constant_size_hires() -> void {
    const fs::path dir = scratch_dir();
    Emulator lo;
    boot(lo, dir, 3, false);
    Emulator hi;
    boot(hi, dir, 4, true);
    for (int i = 0; i < 8; i++) hi.run_frame();
    CHECK(hi.width() == 512);

    VideoRecorder rec;
    RecordOptions options;
    options.parent = (dir / "recordings").string();
    options.game = "switch";
    options.scale = 1;
    options.burn_input = false;
    CHECK(rec.start(options).empty());
    lo.run_frame();
    rec.capture(lo);
    CHECK(lo.width() == 256);
    hi.run_frame();
    rec.capture(hi);
    lo.run_frame();
    rec.capture(lo);  // smaller again: padded onto the grown canvas
    const std::string folder = rec.folder();
    rec.stop();

    int w1 = 0, h1 = 0, w2 = 0, h2 = 0, w3 = 0, h3 = 0;
    CHECK(png_size(fs::path(folder) / "frame_000001.png", w1, h1));
    CHECK(png_size(fs::path(folder) / "frame_000002.png", w2, h2));
    CHECK(png_size(fs::path(folder) / "frame_000003.png", w3, h3));
    CHECK(w1 == w2 && w2 == w3 && h1 == h2 && h2 == h3);
    CHECK(w1 == hi.width() && h1 == std::max(lo.height(), hi.height()));
}

auto test_pause_adds_nothing() -> void {
    const fs::path dir = scratch_dir();
    Emulator emu;
    boot(emu, dir, 5);
    VideoRecorder rec;
    RecordOptions options;
    options.parent = (dir / "recordings").string();
    options.game = emu.rom_stem();
    options.scale = 1;
    options.burn_input = false;
    CHECK(rec.start(options).empty());
    record_frames(emu, rec, 3);
    const uint64_t before = rec.frames();
    std::this_thread::sleep_for(std::chrono::milliseconds(40));  // paused: no run_frame, no capture
    CHECK(rec.frames() == before);
    rec.stop();
}

auto pixel_on(const std::vector<uint32_t>& pixels, int width, int height) -> bool {
    for (int i = 0; i < width * height; i++) {
        if ((pixels[static_cast<size_t>(i)] >> 24) != 0) return true;
    }
    return false;
}

auto test_input_display_content() -> void {
    FrameInput in;
    in.ports[0].device = Device::Gamepad;
    in.ports[0].words[0] = 0x8000;  // B
    in.ports[1].device = Device::Gamepad;
    int w = 0;
    int h = 0;
    const auto image = render_input_display(in, w, h);
    CHECK(!image.empty() && w > 0 && h > 0);
    CHECK(pixel_on(image, w, h));

    FrameInput pads;
    pads.ports[0].device = Device::Multitap;
    pads.ports[0].words[0] = 0x0800;  // Up on pad 1
    pads.ports[1].device = Device::Gamepad;
    int pw = 0, ph = 0;
    const auto multitap = render_input_display(pads, pw, ph);
    CHECK(ph > h);  // five pad rows vs two

    FrameInput mouse;
    mouse.ports[0].device = Device::Mouse;
    mouse.ports[0].words[2] = 1;  // left
    mouse.ports[0].words[0] = 4;
    mouse.ports[1].device = Device::None;
    int mw = 0, mh = 0;
    CHECK(!render_input_display(mouse, mw, mh).empty());

    FrameInput scope;
    scope.ports[0].device = Device::None;
    scope.ports[1].device = Device::SuperScope;
    scope.ports[1] = scope_input({10, 20, false, true, false, true, false});
    int sw = 0, sh = 0;
    CHECK(!render_input_display(scope, sw, sh).empty());
}

auto test_movie_playback_input() -> void {
    const fs::path dir = scratch_dir();
    Emulator emu;
    boot(emu, dir, 6);
    Movie movie;
    movie.start = MovieStart::PowerOn;
    FrameInput recorded;
    recorded.ports[0].device = Device::Gamepad;
    recorded.ports[0].words[0] = 0x8000;  // B
    recorded.ports[1].device = Device::Gamepad;
    movie.frames.push_back(recorded);
    movie.rom_crc32 = emu.rom_crc32();
    movie.rom_sha1 = emu.rom_sha1();
    CHECK(emu.play_movie(movie, (dir / "clip.bfm").string()).empty());
    emu.set_joypad(0, 0x0080);  // A, ignored while the movie plays
    emu.run_frame();
    CHECK(emu.last_input().ports[0].words[0] == 0x8000);
    int w = 0, h = 0;
    const auto image = render_input_display(emu.last_input(), w, h);
    CHECK(!image.empty());
}

auto test_corners() -> void {
    CHECK(opposite_corner(Corner::TopRight) == Corner::BottomLeft);
    CHECK(opposite_corner(Corner::TopLeft) == Corner::BottomRight);
    CHECK(opposite_corner(Corner::BottomLeft) == Corner::TopRight);
    CHECK(opposite_corner(Corner::BottomRight) == Corner::TopLeft);

    const auto tl = input_display_origin(20, 10, Corner::TopLeft, 200, 100);
    const auto tr = input_display_origin(20, 10, Corner::TopRight, 200, 100);
    const auto bl = input_display_origin(20, 10, Corner::BottomLeft, 200, 100);
    const auto br = input_display_origin(20, 10, Corner::BottomRight, 200, 100);
    CHECK(tl.first < tr.first && tl.second < bl.second);
    CHECK(br.first == tr.first && br.second == bl.second);

    const video::Viewport picture{10, 20, 256, 224};
    const auto placed = corner_overlay_placement(20, 10, Corner::BottomLeft, picture, kInputDisplayHeightShare);
    CHECK(placed.opacity > 0.f);
    CHECK(placed.rect.x >= picture.x);
    CHECK(placed.rect.y + placed.rect.h <= picture.y + picture.h);
}

auto test_settings_round_trip() -> void {
    const fs::path dir = scratch_dir();
    const std::string path = (dir / "settings.ini").string();
    Settings settings;
    settings.record.folder = "clips";
    settings.record.scale = 1;
    settings.record.burn_input_display = false;
    settings.input_display.show = true;
    settings.input_display.corner = Corner::TopLeft;
    CHECK(settings.save(path));
    Settings loaded;
    loaded.load(path);
    CHECK(loaded.record.folder == "clips");
    CHECK(loaded.record.scale == 1);
    CHECK(!loaded.record.burn_input_display);
    CHECK(loaded.input_display.show);
    CHECK(loaded.input_display.corner == Corner::TopLeft);
}

auto wait_running(EmuThread& thread, uint64_t frames) -> void {
    const auto start = std::chrono::steady_clock::now();
    while (thread.status().frames_run < frames) {
        if (std::chrono::steady_clock::now() - start > std::chrono::seconds(5)) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

auto test_thread_fast_forward_pause_rewind_race() -> void {
    const fs::path dir = scratch_dir();
    EmuThread thread;
    thread.core().emu.set_data_dir(dir.string());
    CHECK(thread.core().emu.load(test_rom::write_test_rom(7)));
    thread.core().speed.rewind = true;
    thread.core().speed.fast_forward_speed = 4;
    thread.core().apply_speed();
    thread.core().record_scale = 1;
    thread.core().record_burn_input = false;
    thread.core().record_folder = (dir / "recordings").string();
    thread.core().state = RunState::Running;
    thread.start();

    CHECK(thread.call([](EmuThread::Core& c) { return c.start_video_recording(); }).empty());
    wait_running(thread, 6);
    thread.call([](EmuThread::Core& c) { c.state = RunState::Paused; });
    const uint64_t paused_frames = thread.call([](EmuThread::Core& c) { return c.video.frames(); });
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    CHECK(thread.call([](EmuThread::Core& c) { return c.video.frames(); }) == paused_frames);

    thread.call([](EmuThread::Core& c) {
        c.state = RunState::Running;
        c.advance_one = false;
    });
    const uint64_t before_ff = thread.status().frames_run;
    thread.set_speed_input(false, true);
    wait_running(thread, before_ff + 8);
    thread.set_speed_input(false, false);
    thread.call([](EmuThread::Core& c) { c.state = RunState::Paused; });
    const uint64_t after_ff_run = thread.call([](EmuThread::Core& c) { return c.emu.frame_count(); });
    const uint64_t after_ff_rec = thread.call([](EmuThread::Core& c) { return c.video.frames(); });
    CHECK(after_ff_rec >= paused_frames + 8);
    CHECK(after_ff_rec <= after_ff_run + 2);  // every emulated frame, not one per displayed batch

    thread.call([](EmuThread::Core& c) { c.state = RunState::Paused; });
    thread.call([](EmuThread::Core& c) { c.advance_one = true; });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const uint64_t after_advance = thread.call([](EmuThread::Core& c) { return c.video.frames(); });
    CHECK(after_advance >= after_ff_rec + 1);

    thread.call([](EmuThread::Core& c) { c.state = RunState::Running; });
    wait_running(thread, thread.status().frames_run + 12);
    thread.call([](EmuThread::Core& c) { c.state = RunState::Paused; });
    const uint64_t before_rewind = thread.call([](EmuThread::Core& c) { return c.video.frames(); });
    thread.set_speed_input(true, false);
    thread.call([](EmuThread::Core& c) { c.state = RunState::Running; });
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    thread.call([](EmuThread::Core& c) { c.state = RunState::Paused; });
    thread.set_speed_input(false, false);
    const uint64_t after_rewind = thread.call([](EmuThread::Core& c) { return c.video.frames(); });
    CHECK(after_rewind == before_rewind);  // rewind frames skipped

    const std::string folder = thread.call([](EmuThread::Core& c) { return c.video.folder(); });
    CHECK(thread.call([](EmuThread::Core& c) { return c.stop_video_recording(); }).empty());
    CHECK(png_count(folder) == static_cast<int>(after_rewind));
    CHECK(wav_frames(fs::path(folder) / "audio.wav") > 0);

    // Race mode still allows recording.
    thread.call([](EmuThread::Core& c) {
        c.set_race(true, EmuThread::timer_clock());
        c.state = RunState::Running;
        c.record_folder = (c.emu.data_dir().empty() ? std::string(".") : c.emu.data_dir()) + "/race_rec";
    });
    CHECK(thread.call([](EmuThread::Core& c) { return c.start_video_recording(); }).empty());
    wait_running(thread, thread.status().frames_run + 4);
    thread.call([](EmuThread::Core& c) { c.state = RunState::Paused; });
    const uint64_t race_frames = thread.call([](EmuThread::Core& c) { return c.video.frames(); });
    CHECK(race_frames >= 1);
    const std::string race_folder = thread.call([](EmuThread::Core& c) { return c.video.folder(); });
    thread.call([](EmuThread::Core& c) { return c.stop_video_recording(); });
    CHECK(png_count(race_folder) == static_cast<int>(race_frames));
    thread.stop();
}

auto test_bridge_steps() -> void {
    const fs::path dir = scratch_dir();
    Emulator emu;
    boot(emu, dir, 8);
    VideoRecorder rec;
    RecordOptions options;
    options.parent = (dir / "recordings").string();
    options.game = emu.rom_stem();
    options.scale = 1;
    options.burn_input = false;
    CHECK(rec.start(options).empty());

    BridgeMarks marks;
    BridgeEnv env;
    env.draw_every_frame = true;
    env.after_frame = [](Emulator& e, void* arg) { static_cast<VideoRecorder*>(arg)->capture(e); };
    env.after_frame_arg = &rec;
    const BridgeReply reply = bridge_execute(emu, marks, "step 5", env);
    CHECK(reply.line.starts_with("OK"));
    CHECK(rec.frames() == 5);
    const std::string folder = rec.folder();
    rec.stop();
    CHECK(png_count(folder) == 5);
    CHECK(emu.showing_test_pattern() || emu.width() > 0);
}

}  // namespace

auto main() -> int {
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_EVENTS)) {
        std::printf("SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    test_folder_name();
    test_record_counts_and_size();
    test_scale_2x();
    test_native_size();
    test_constant_size_hires();
    test_pause_adds_nothing();
    test_input_display_content();
    test_movie_playback_input();
    test_corners();
    test_settings_round_trip();
    test_thread_fast_forward_pause_rewind_race();
    test_bridge_steps();
    SDL_Quit();
    if (checks_failed) {
        std::printf("\n%d check(s) failed\n", checks_failed);
        return 1;
    }
    std::printf("record_tests: all checks passed\n");
    return 0;
}
