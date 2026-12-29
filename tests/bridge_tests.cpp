// SPDX-License-Identifier: MIT
// Automation bridge (frontend/bridge.hpp): command parsing, WRAM SHA-1 (including a movie
// replay that must end on the same digest), in-memory snapshots, and the localhost listener.
// Race mode refuses every command. Starting race mode while a client is connected stops
// listening and drops the client. Headless, no ROM files.
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "test_rom.hpp"
#include "frontend/bridge.hpp"
#include "frontend/emu_thread.hpp"
#include "speedrun/movie.hpp"
#include "utils/logging.hpp"
#include "utils/sha1.hpp"

#include <SDL3/SDL.h>

#include <cctype>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

using namespace bitforge;
using namespace bitforge::frontend;
namespace fs = std::filesystem;

namespace {

int checks_failed = 0;

#define CHECK(cond)                                                           \
    do {                                                                      \
        if (!(cond)) {                                                        \
            std::printf("\n    check failed: %s (line %d)", #cond, __LINE__); \
            checks_failed++;                                                  \
        }                                                                     \
    } while (0)

int scratch_n = 0;

auto scratch_dir() -> fs::path {
    const fs::path dir = fs::temp_directory_path() / ("bitforge_bridge_" + std::to_string(scratch_n++));
    fs::remove_all(dir);
    fs::create_directories(dir);
    return dir;
}

struct Harness {
    fs::path dir;
    Emulator emu;
    BridgeMarks marks;
    BridgeEnv env{"16bit Forge test", "bridge-test"};

    explicit Harness(bool interlace = false) : dir(scratch_dir()) {
        emu.set_data_dir(dir.string());
        env.folder = dir.string();
        CHECK(emu.load(test_rom::write_test_rom(7, interlace)));
    }

    auto run(std::string_view line) -> BridgeReply { return bridge_execute(emu, marks, line, env); }
};

auto hex_of(std::span<const uint8_t> bytes) -> std::string {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(bytes.size() * 2, '0');
    for (size_t i = 0; i < bytes.size(); i++) {
        out[i * 2] = kHex[bytes[i] >> 4];
        out[i * 2 + 1] = kHex[bytes[i] & 0x0F];
    }
    return out;
}

auto digest_of(std::string_view reply) -> std::string {
    constexpr std::string_view kOk = "OK ";
    if (reply.rfind(kOk, 0) != 0 || reply.size() < kOk.size() + 40) return {};
    return std::string(reply.substr(kOk.size(), 40));
}

// ---- parsing --------------------------------------------------------------------------------

auto test_parse() -> void {
    const char* ok[] = {
        "hello",
        "HELLO\r",
        "pause",
        "frames",
        "step 1",
        "step 216000 p1=B+Right p2=0",
        "step 2 p1=b+right p2=0x10",
        "step 1 p1=0 p2=-",
        "ram wram 0 1",
        "ram WRAM 0x10 16",
        "ram sram 0 4096",
        "wram_hash",
        "shot out.png",
        "shot my shot.png",
        "save 0",
        "save door",
        "load attempt-2",
        "free A_B",
        "stop",
        "reset",
        "power",
        "quit",
    };
    for (const char* line : ok) CHECK(bridge_command_error(line).empty());

    CHECK(bridge_command_error("record run.bfm").empty());
    CHECK(bridge_command_error("record_state my run.bfm").empty());
    CHECK(bridge_command_error("play path/to/run.bfm").empty());
    CHECK(bridge_command_error("play hash 0123456789abcdef0123456789abcdef01234567 path/to/my run.bfm").empty());
    CHECK(bridge_command_error("play hash AABBCCDDEEFF00112233445566778899AABBCCDD x.bfm").empty());

    CHECK(bridge_command_error("") == "empty");
    CHECK(bridge_command_error("   ") == "empty");
    CHECK(bridge_command_error("nope") == "unknown command");
    CHECK(bridge_command_error("hello there") == "unexpected argument");
    CHECK(bridge_command_error("step") == "bad frame count");
    CHECK(bridge_command_error("step 0") == "bad frame count");
    CHECK(bridge_command_error("step 216001") == "bad frame count");
    CHECK(bridge_command_error("step -1") == "bad frame count");
    CHECK(bridge_command_error("step 1 p1=Nope") == "unknown button Nope");
    CHECK(bridge_command_error("step 1 p1=") == "bad buttons");
    CHECK(bridge_command_error("step 1 p3=B") == "unknown argument");
    CHECK(bridge_command_error("step 1 p1=B p1=A") == "repeated p1");
    CHECK(bridge_command_error("ram") == "bad region");
    CHECK(bridge_command_error("ram vram 0 1") == "bad region");
    CHECK(bridge_command_error("ram wram 0") == "bad length");
    CHECK(bridge_command_error("ram wram -1 1") == "bad offset");
    CHECK(bridge_command_error("ram wram 0 0") == "bad length");
    CHECK(bridge_command_error("ram wram 0 4097") == "bad length");
    CHECK(bridge_command_error("save") == "bad id");
    CHECK(bridge_command_error("save ../x") == "bad id");
    CHECK(bridge_command_error("save has space") == "unexpected argument");
    CHECK(bridge_command_error("play") == "missing path");
    CHECK(bridge_command_error("play hash zz file.bfm") == "hash must be 40 hex digits");
    CHECK(bridge_command_error("play hash 0123456789abcdef0123456789abcdef01234567") == "missing path");
    CHECK(bridge_command_error("record") == "missing path");
    CHECK(bridge_command_error("shot") == "missing path");
    CHECK(bridge_command_error("shot   ") == "missing path");
}

// ---- commands, hash, movies, race ------------------------------------------------------------

auto test_commands_and_hash() -> void {
    const std::string abc = "abc";
    const auto abc_bytes = std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(abc.data()), abc.size());
    CHECK(utils::sha1_hex(abc_bytes) == "a9993e364706816aba3e25717850c26c9cd0d89d");

    {
        Emulator bare;
        BridgeMarks marks;
        BridgeEnv env{"16bit Forge test", ""};
        CHECK(bare.wram_sha1_hex().empty());
        CHECK(!bare.set_playback_wram_hash("zz"));
        CHECK(bare.set_playback_wram_hash(""));
        CHECK(bridge_execute(bare, marks, "hello", env).line == "OK 16bit Forge test bridge 2");
        CHECK(bridge_execute(bare, marks, "step 1", env).line == "ERR no game");
        CHECK(bridge_execute(bare, marks, "quit", env).line == "OK bye");
        CHECK(bridge_execute(bare, marks, "quit", env).close);
    }

    Harness boot;
    const std::string boot_hash = digest_of(boot.run("wram_hash").line);
    CHECK(boot_hash.size() == 40);
    {
        Harness again;
        CHECK(digest_of(again.run("wram_hash").line) == boot_hash);  // same ROM, just booted
    }

    Harness h;
    CHECK(h.run("").line == "ERR empty");
    CHECK(h.run("   ").line == "ERR empty");
    CHECK(h.run("frames").line.rfind("OK frame=0 ", 0) == 0);
    CHECK(h.run("pause").line.rfind("OK paused frame=0 ", 0) == 0);
    CHECK(h.run("step 30 p1=B").line.find("frame=30 ") != std::string::npos);

    const std::string mid = h.run("wram_hash").line;
    const std::string mid_hash = digest_of(mid);
    CHECK(mid_hash.size() == 40 && mid_hash != boot_hash);
    const std::span<uint8_t> wram = h.emu.memory(debug::Region::Wram);
    CHECK(wram.size() == 128 * 1024);
    CHECK(mid_hash == utils::sha1_hex(wram));  // the whole region, the existing SHA-1

    const auto ram = h.run("ram wram 0 4");
    CHECK(ram.line == "OK " + hex_of(std::span<const uint8_t>(wram.data(), 4)));
    CHECK(h.run("ram wram 0x0 1").line.size() == 5);
    CHECK(h.run("ram wram 0 4097").line == "ERR bad length");
    CHECK(h.run("ram sram 0 1").line == "ERR no sram");
    CHECK(h.run("ram wram 0x1FFF0 32").line == "ERR out of range");

    const std::string saved = h.run("wram_hash").line;
    CHECK(h.run("save door").line == "OK saved door");
    CHECK(h.run("save 1").line == "OK saved 1");
    CHECK(h.run("step 8 p1=Right").line.find("frame=38 ") != std::string::npos);
    CHECK(h.run("wram_hash").line != saved);
    CHECK(h.run("load door").line.rfind("OK loaded door frame=", 0) == 0);
    CHECK(h.run("wram_hash").line == saved);
    CHECK(h.run("free door").line == "OK freed door");
    CHECK(h.run("load door").line == "ERR unknown snapshot");
    CHECK(h.run("load 1").line.rfind("OK loaded 1 frame=", 0) == 0);
    CHECK(h.run("free missing").line == "ERR unknown snapshot");

    CHECK(h.run("step 4").line.find("frame=") != std::string::npos);
    const std::string ram_before_reset = h.run("ram wram 0 1").line;
    CHECK(h.run("reset").line.rfind("OK reset frame=0 ", 0) == 0);
    CHECK(h.run("ram wram 0 1").line == ram_before_reset);  // reset keeps work RAM
    CHECK(h.run("frames").line.rfind("OK frame=0 ", 0) == 0);
    CHECK(h.run("power").line.rfind("OK power frame=0 ", 0) == 0);
    CHECK(h.run("ram wram 0 1").line == "OK 55");  // power-on fill, not the bytes reset kept
    CHECK(h.run("frames").line.rfind("OK frame=0 ", 0) == 0);
    CHECK(h.run("step 3 p1=Start").line.find("frame=3 ") != std::string::npos);
    CHECK(h.run("power").line.rfind("OK power frame=0 ", 0) == 0);

    const fs::path movie_path = h.dir / "my run.bfm";
    CHECK(h.run("record my run.bfm").line == "OK recording my run.bfm");
    CHECK(h.run("step 1 p1=B+Right").line.find("movie=recording") != std::string::npos);
    CHECK(h.run("step 1 p2=A").line.find("movie=recording") != std::string::npos);
    CHECK(h.run("step 20 p1=0").line.find("frame=22 ") != std::string::npos);
    CHECK(h.run("stop").line == "OK stopped frames=22");

    speedrun::Movie movie;
    CHECK(speedrun::read_movie(movie_path.string(), movie).empty());
    CHECK(movie.frames.size() == 22);
    CHECK(movie.start == speedrun::MovieStart::PowerOn);
    CHECK(movie.frames[0].ports[0].words[0] == static_cast<uint16_t>(0x8000 | 0x0100));
    CHECK(movie.frames[0].ports[1].words[0] == 0);
    CHECK(movie.frames[1].ports[0].words[0] == 0);
    CHECK(movie.frames[1].ports[1].words[0] == 0x0080);

    const std::string recorded = digest_of(h.run("wram_hash").line);
    CHECK(recorded.size() == 40);
    const std::string matched = h.run("play hash " + recorded + " my run.bfm").line;
    CHECK(matched.rfind("OK match ", 0) == 0);
    CHECK(matched.find("wram_hash=" + recorded) != std::string::npos);
    CHECK(matched.find("movie=end") != std::string::npos);
    CHECK(h.emu.playback_wram_hash().checked && h.emu.playback_wram_hash().match);

    std::string upper = recorded;
    for (char& c : upper) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    CHECK(h.run("play hash " + upper + " my run.bfm").line.rfind("OK match ", 0) == 0);

    std::string wrong = recorded;
    wrong[0] = wrong[0] == 'a' ? 'b' : 'a';
    const std::string mismatch = h.run("play hash " + wrong + " my run.bfm").line;
    CHECK(mismatch.rfind("ERR mismatch ", 0) == 0);
    CHECK(mismatch.find("wram_hash=" + recorded) != std::string::npos);
    CHECK(mismatch.find("expected=" + wrong) != std::string::npos);
    CHECK(!h.emu.playback_wram_hash().match && h.emu.playback_wram_hash().checked);

    // Past the end of the movie, step does not invent a live frame.
    const uint64_t at_end = h.emu.frame_count();
    CHECK(h.run("step 5 p1=B").line.find("movie=end") != std::string::npos);
    CHECK(h.emu.frame_count() == at_end);
    CHECK(h.run("stop").line.rfind("OK stopped frames=22", 0) == 0);
    CHECK(h.run("play missing.bfm").line.rfind("ERR ", 0) == 0);

    {
        // The previous movie cannot be written (its path is a folder). Recording must not start.
        const fs::path blocked = h.dir / "blocked.bfm";
        CHECK(h.run("record blocked.bfm").line.rfind("OK recording ", 0) == 0);
        CHECK(h.run("step 2 p1=A").line.find("movie=recording") != std::string::npos);
        std::error_code ec;
        fs::remove(blocked, ec);
        fs::create_directories(blocked);
        const BridgeReply again = h.run("record next.bfm");
        CHECK(again.line.rfind("ERR could not write ", 0) == 0);
        CHECK(h.emu.movie_mode() == MovieMode::Off);
        fs::remove_all(blocked, ec);
    }

    const fs::path state_movie = h.dir / "from-state.bfm";
    CHECK(h.run("step 2").line.find("frame=") != std::string::npos);
    CHECK(h.run("record_state from-state.bfm").line.rfind("OK recording ", 0) == 0);
    CHECK(h.emu.movie().start == speedrun::MovieStart::SaveState);
    CHECK(h.run("step 1 p1=A").line.find("movie=recording") != std::string::npos);
    CHECK(h.run("stop").line == "OK stopped frames=1");

    h.emu.set_race(true);
    CHECK(h.emu.frame_count() == 0);  // race mode powers on
    const char* refused[] = {"hello", "pause", "frames", "step 1", "ram wram 0 1", "wram_hash", "shot x.png", "save a",
                             "load 1", "free 1", "record x.bfm", "stop", "play x.bfm", "reset", "power", "quit", "nope"};
    for (const char* line : refused) {
        const BridgeReply reply = h.run(line);
        CHECK(reply.line == "ERR race mode");
        CHECK(!reply.close);
    }
    CHECK(h.emu.frame_count() == 0);  // nothing stepped
    h.emu.set_race(false);
    CHECK(h.run("hello").line == "OK 16bit Forge test bridge 2");
    CHECK(h.run("nope").line == "ERR unknown command");
}

// ---- skipped pictures ------------------------------------------------------------------------

auto steady_now() -> uint64_t {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}

auto hold(Emulator& emu, uint16_t buttons) -> void {
    emu.set_port_device(0, Device::Gamepad);
    emu.set_pad(0, 0, buttons);
    emu.set_port_device(1, Device::Gamepad);
    emu.set_pad(1, 0, 0);
}

// Same presses the bridge steps below use. `draw_tail` 0 draws every frame. 1 draws only
// the last frame of each batch. 2 draws that frame and the one before it.
auto play_batches(Emulator& emu, int draw_tail) -> void {
    const struct {
        int frames;
        uint16_t buttons;
    } batches[] = {
        {30, kPadButtons[0].mask},
        {40, kLeft},
        {25, static_cast<uint16_t>(kPadButtons[0].mask | kRight)},
    };
    for (const auto& batch : batches) {
        hold(emu, batch.buttons);
        for (int i = 0; i < batch.frames; i++) {
            if (draw_tail > 0) emu.set_draw_pixels(i >= batch.frames - draw_tail);
            emu.run_frame();
        }
        emu.set_draw_pixels(true);
    }
}

auto shown_picture(const Emulator& emu) -> std::vector<uint32_t> {
    const uint32_t* px = emu.framebuffer();
    const size_t n = static_cast<size_t>(emu.width()) * static_cast<size_t>(emu.height());
    return px ? std::vector<uint32_t>(px, px + n) : std::vector<uint32_t>{};
}

auto same_state(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) -> bool {
    if (a == b) return true;
    std::printf("\n    snapshots differ: %zu vs %zu bytes", a.size(), b.size());
    const size_t n = std::min(a.size(), b.size());
    for (size_t i = 0; i < n; i++) {
        if (a[i] != b[i]) {
            std::printf(" at %zu (0x%02x vs 0x%02x)", i, a[i], b[i]);
            break;
        }
    }
    return false;
}

// Drawing every frame and skipping pictures must leave the same work RAM and the same
// machine, including the picture of the frame the run stops on.
auto test_draw_skip_matches() -> void {
    Harness full;
    play_batches(full.emu, 0);
    const std::string hash = full.emu.wram_sha1_hex();
    const std::vector<uint8_t> state = full.emu.save_snapshot();
    CHECK(hash.size() == 40);
    CHECK(!state.empty());

    Harness pixels;
    play_batches(pixels.emu, 1);
    CHECK(pixels.emu.wram_sha1_hex() == hash);
    CHECK(same_state(pixels.emu.save_snapshot(), state));

    // A picture was just published, so the 20-times-a-second refresh is not due. The
    // frame each step stops on is still drawn, and the machine matches a full draw.
    Harness bridge;
    const char* lines[] = {"step 30 p1=B", "step 40 p1=Left", "step 25 p1=B+Right"};
    const char* frames[] = {"frame=30 ", "frame=70 ", "frame=95 "};
    for (int i = 0; i < 3; i++) {
        bridge.marks.last_picture_ns = steady_now();
        CHECK(bridge.run(lines[i]).line.find(frames[i]) != std::string::npos);
    }
    CHECK(digest_of(bridge.run("wram_hash").line) == hash);
    CHECK(bridge.emu.wram_sha1_hex() == hash);
    CHECK(same_state(bridge.emu.save_snapshot(), state));
    CHECK(bridge.run("step 1").picture);  // the frame a step stops on is drawn
}

// Interlace weaves two frames. The batch that draws the stopping frame and the one
// before it must match a full draw, including the picture that would be published.
auto test_interlace_weave_matches() -> void {
    Harness full(true);
    play_batches(full.emu, 0);
    CHECK(full.emu.interlace());
    CHECK(full.emu.height() == 448);
    const std::string hash = full.emu.wram_sha1_hex();
    const std::vector<uint8_t> state = full.emu.save_snapshot();
    const std::vector<uint32_t> picture = shown_picture(full.emu);

    Harness tail(true);
    play_batches(tail.emu, 2);
    CHECK(tail.emu.wram_sha1_hex() == hash);
    CHECK(same_state(tail.emu.save_snapshot(), state));
    CHECK(tail.emu.width() == full.emu.width());
    CHECK(tail.emu.height() == full.emu.height());
    CHECK(shown_picture(tail.emu) == picture);

    Harness bridge(true);
    const char* lines[] = {"step 30 p1=B", "step 40 p1=Left", "step 25 p1=B+Right"};
    const char* frames[] = {"frame=30 ", "frame=70 ", "frame=95 "};
    for (int i = 0; i < 3; i++) {
        bridge.marks.last_picture_ns = steady_now();
        CHECK(bridge.run(lines[i]).line.find(frames[i]) != std::string::npos);
    }
    CHECK(bridge.emu.wram_sha1_hex() == hash);
    CHECK(same_state(bridge.emu.save_snapshot(), state));
    CHECK(shown_picture(bridge.emu) == picture);
}

// Commands that replace the machine ask the window to show the new picture.
auto test_republish() -> void {
    Harness h;
    const fs::path movie = h.dir / "republish.bfm";
    const BridgeReply recording = h.run("record republish.bfm");
    CHECK(recording.line == "OK recording republish.bfm");
    CHECK(recording.picture);  // power-on recording boots the machine
    CHECK(h.run("step 4 p1=B").picture);
    CHECK(h.run("stop").line == "OK stopped frames=4");
    const BridgeReply from_state = h.run("record_state from-state.bfm");
    CHECK(from_state.line.rfind("OK recording ", 0) == 0);
    CHECK(!from_state.picture);  // the machine itself did not change
    CHECK(h.run("stop").line == "OK stopped frames=0");

    const BridgeReply playing = h.run("play republish.bfm");
    CHECK(playing.line.rfind("OK playing frames=", 0) == 0);
    CHECK(playing.picture);

    const std::string wrong(40, '0');
    const BridgeReply mismatch = h.run("play hash " + wrong + " republish.bfm");
    CHECK(mismatch.line.rfind("ERR mismatch ", 0) == 0);
    CHECK(mismatch.picture);  // the movie was installed, then the hash failed
    CHECK(h.run("stop").line.rfind("OK stopped ", 0) == 0);

    const BridgeReply powered = h.run("power");
    CHECK(powered.line.rfind("OK power ", 0) == 0);
    CHECK(powered.picture);
    CHECK(h.run("step 2").picture);
    CHECK(h.run("save s").line == "OK saved s");
    CHECK(!h.run("save s").picture);
    CHECK(h.run("step 1 p1=A").picture);
    const BridgeReply loaded = h.run("load s");
    CHECK(loaded.line.rfind("OK loaded s ", 0) == 0);
    CHECK(loaded.picture);
    const BridgeReply reset = h.run("reset");
    CHECK(reset.line.rfind("OK reset ", 0) == 0);
    CHECK(reset.picture);
}

auto read_all(const fs::path& path) -> std::vector<uint8_t> {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

auto be32_at(const std::vector<uint8_t>& bytes, size_t at) -> uint32_t {
    return (static_cast<uint32_t>(bytes[at]) << 24) | (static_cast<uint32_t>(bytes[at + 1]) << 16) |
           (static_cast<uint32_t>(bytes[at + 2]) << 8) | bytes[at + 3];
}

// `shot` writes the current picture and does not run a frame or change the machine.
auto test_shot() -> void {
    {
        Emulator bare;
        BridgeMarks marks;
        BridgeEnv env{"16bit Forge test", ""};
        CHECK(bridge_execute(bare, marks, "shot nowhere.png", env).line == "ERR no game");
    }

    Harness h;
    const fs::path early = h.dir / "early.png";
    const int boot_w = h.emu.width();
    const int boot_h = h.emu.height();
    CHECK(h.run("shot early.png").line ==
          "OK shot early.png frame=0 width=" + std::to_string(boot_w) + " height=" + std::to_string(boot_h));
    CHECK(h.emu.frame_count() == 0);  // shot did not run a frame
    CHECK(fs::is_regular_file(early));

    CHECK(h.run("step 12 p1=B").line.find("frame=12 ") != std::string::npos);
    const uint64_t frame = h.emu.frame_count();
    const std::string hash = h.emu.wram_sha1_hex();
    const std::vector<uint8_t> state = h.emu.save_snapshot();
    const int w = h.emu.width();
    const int height = h.emu.height();
    const uint32_t px = h.emu.framebuffer()[0];

    const fs::path file = h.dir / "my shot.png";
    const std::string reply = h.run("shot my shot.png").line;
    CHECK(reply == "OK shot my shot.png frame=" + std::to_string(frame) + " width=" + std::to_string(w) +
                       " height=" + std::to_string(height));
    CHECK(h.emu.frame_count() == frame);
    CHECK(h.emu.wram_sha1_hex() == hash);
    CHECK(same_state(h.emu.save_snapshot(), state));

    const std::vector<uint8_t> bytes = read_all(file);
    CHECK(bytes.size() > static_cast<size_t>(w) * static_cast<size_t>(height) * 3u);
    CHECK(bytes.size() >= 52);
    CHECK(bytes[0] == 0x89 && bytes[1] == 'P' && bytes[2] == 'N' && bytes[3] == 'G');
    CHECK(be32_at(bytes, 16) == static_cast<uint32_t>(w));
    CHECK(be32_at(bytes, 20) == static_cast<uint32_t>(height));
    // signature, IHDR chunk, IDAT length and type, zlib header, stored-block header, filter byte.
    constexpr size_t kRgb = 8 + 25 + 8 + 2 + 5 + 1;
    CHECK(bytes[kRgb] == static_cast<uint8_t>(px >> 16));
    CHECK(bytes[kRgb + 1] == static_cast<uint8_t>(px >> 8));
    CHECK(bytes[kRgb + 2] == static_cast<uint8_t>(px));

    const fs::path keep = h.dir / "keep.png";
    {
        std::ofstream marker(keep, std::ios::binary | std::ios::trunc);
        marker << "KEEPME";
    }
    const std::string keep_reply = h.run("shot keep.png").line;
    CHECK(keep_reply.rfind("OK shot keep.png frame=", 0) == 0);
    const std::vector<uint8_t> replaced = read_all(keep);
    CHECK(replaced.size() > 8 && replaced[0] == 0x89 && replaced[1] == 'P');
    fs::path keep_tmp = keep;
    keep_tmp += ".tmp";
    CHECK(!fs::exists(keep_tmp));

    const fs::path blocked = h.dir / "blocked.png";
    fs::create_directories(blocked);
    CHECK(h.run("shot blocked.png").line == "ERR could not write blocked.png");
    CHECK(fs::is_directory(blocked));
    fs::path blocked_tmp = blocked;
    blocked_tmp += ".tmp";
    CHECK(!fs::exists(blocked_tmp));
    CHECK(h.emu.frame_count() == frame);
    CHECK(h.emu.wram_sha1_hex() == hash);

    const fs::path cafe = h.dir / fs::path(std::u8string(u8"caf\u00e9.png"));
    const std::string cafe_utf8 = "caf\xc3\xa9.png";
    const std::string cafe_reply = h.run("shot " + cafe_utf8).line;
    CHECK(cafe_reply == "OK shot " + cafe_utf8 + " frame=" + std::to_string(frame) + " width=" + std::to_string(w) +
                            " height=" + std::to_string(height));
    CHECK(fs::is_regular_file(cafe));
    const std::vector<uint8_t> cafe_bytes = read_all(cafe);
    CHECK(cafe_bytes.size() > 8 && cafe_bytes[0] == 0x89 && cafe_bytes[1] == 'P');
    fs::path cafe_tmp = cafe;
    cafe_tmp += ".tmp";
    CHECK(!fs::exists(cafe_tmp));
    CHECK(h.emu.frame_count() == frame);
    CHECK(same_state(h.emu.save_snapshot(), state));
}

// ---- listener --------------------------------------------------------------------------------

#ifdef _WIN32
using Sock = SOCKET;
constexpr Sock kBadSock = INVALID_SOCKET;
#else
using Sock = int;
constexpr Sock kBadSock = -1;
#endif

auto close_sock(Sock fd) -> void {
    if (fd == kBadSock) return;
#ifdef _WIN32
    closesocket(fd);
#else
    ::close(fd);
#endif
}

struct Client {
    Sock fd = kBadSock;

    ~Client() { close_sock(fd); }

    auto connect_to(int port) -> bool {
        close_sock(fd);
        fd = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (fd == kBadSock) return false;
        // Non-blocking connect with a short wait. A blocking connect to a socket
        // that is shutting down can sit until the TCP timeout (long enough to
        // blow the CI limit) instead of refusing.
#ifdef _WIN32
        u_long on = 1;
        ioctlsocket(fd, FIONBIO, &on);
#else
        const int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags >= 0) ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
#endif
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<uint16_t>(port));
        if (inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) != 1) {
            close_sock(fd);
            fd = kBadSock;
            return false;
        }
        const int rc = ::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        if (rc != 0) {
#ifdef _WIN32
            const int err = WSAGetLastError();
            const bool pending = err == WSAEWOULDBLOCK || err == WSAEINPROGRESS;
#else
            const bool pending = errno == EINPROGRESS || errno == EWOULDBLOCK;
#endif
            if (!pending) {
                close_sock(fd);
                fd = kBadSock;
                return false;
            }
            fd_set writable;
            fd_set errors;
            FD_ZERO(&writable);
            FD_ZERO(&errors);
            FD_SET(fd, &writable);
            FD_SET(fd, &errors);
            timeval tv{};
            tv.tv_sec = 0;
            tv.tv_usec = 500000;
#ifdef _WIN32
            const int ready = ::select(0, nullptr, &writable, &errors, &tv);
#else
            const int ready = ::select(static_cast<int>(fd) + 1, nullptr, &writable, &errors, &tv);
#endif
            int so_error = 0;
            socklen_t so_len = sizeof(so_error);
            if (ready <= 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_error), &so_len) != 0 || so_error != 0) {
                close_sock(fd);
                fd = kBadSock;
                return false;
            }
        }
        return true;
    }

    auto send_line(std::string line) -> bool {
        line.push_back('\n');
        size_t sent = 0;
        while (sent < line.size()) {
#ifdef _WIN32
            const int n = ::send(fd, line.data() + sent, static_cast<int>(line.size() - sent), 0);
            const bool blocked = n < 0 && WSAGetLastError() == WSAEWOULDBLOCK;
#else
            const int n = static_cast<int>(::send(fd, line.data() + sent, line.size() - sent, MSG_NOSIGNAL));
            const bool blocked = n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
#endif
            if (n > 0) {
                sent += static_cast<size_t>(n);
                continue;
            }
            if (!blocked) return false;
            fd_set writable;
            FD_ZERO(&writable);
            FD_SET(fd, &writable);
            timeval tv{};
            tv.tv_sec = 2;
#ifdef _WIN32
            if (::select(0, nullptr, &writable, nullptr, &tv) <= 0) return false;
#else
            if (::select(static_cast<int>(fd) + 1, nullptr, &writable, nullptr, &tv) <= 0) return false;
#endif
        }
        return true;
    }

    auto read_line() -> std::optional<std::string> {
        std::string pending;
        while (pending.find('\n') == std::string::npos) {
            fd_set readable;
            FD_ZERO(&readable);
            FD_SET(fd, &readable);
            timeval tv{};
            tv.tv_sec = 2;
#ifdef _WIN32
            const int ready = ::select(0, &readable, nullptr, nullptr, &tv);
#else
            const int ready = ::select(static_cast<int>(fd) + 1, &readable, nullptr, nullptr, &tv);
#endif
            if (ready <= 0) return std::nullopt;
            char buf[512];
#ifdef _WIN32
            const int n = ::recv(fd, buf, static_cast<int>(sizeof(buf)), 0);
#else
            const int n = static_cast<int>(::recv(fd, buf, sizeof(buf), 0));
#endif
            if (n == 0) return std::nullopt;
            if (n < 0) {
#ifdef _WIN32
                const int err = WSAGetLastError();
                if (err == WSAEWOULDBLOCK) continue;
#else
                if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
#endif
                return std::nullopt;
            }
            pending.append(buf, buf + n);
            if (pending.size() > 100000) return std::nullopt;
        }
        std::string line = pending.substr(0, pending.find('\n'));
        if (!line.empty() && line.back() == '\r') line.pop_back();
        return line;
    }

    auto command(std::string line) -> std::string {
        if (!send_line(std::move(line))) return {};
        const auto reply = read_line();
        return reply ? *reply : std::string();
    }
};

auto free_port() -> int {
    const Sock fd = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd == kBadSock) return 0;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        close_sock(fd);
        return 0;
    }
    socklen_t len = sizeof(addr);
    if (getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        close_sock(fd);
        return 0;
    }
    const int port = ntohs(addr.sin_port);
    close_sock(fd);
    return port;
}

auto wait_until(const std::function<bool()>& ready) -> bool {
    for (int i = 0; i < 100; i++) {
        if (ready()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return false;
}

auto test_listener() -> void {
#ifdef _WIN32
    WSADATA data{};
    CHECK(WSAStartup(MAKEWORD(2, 2), &data) == 0);
#endif
    {
        EmuThread idle;
        Bridge off;
        CHECK(off.start(idle, 0, {}, false));
        CHECK(!off.listening());
        CHECK(!off.start(idle, 70000, {}, false));
        CHECK(!off.start(idle, -1, {}, false));
    }

    CHECK(SDL_Init(0));
    const fs::path dir = scratch_dir();
    const std::string rom = test_rom::write_test_rom(8);
    EmuThread thread;
    thread.core().emu.set_data_dir(dir.string());
    CHECK(thread.core().emu.load(rom));
    thread.core().state = RunState::Paused;
    thread.start();

    const int port = free_port();
    CHECK(port > 0);
    Bridge bridge;
    BridgeEnv env{"16bit Forge test", "bridge-test"};
    env.token = "test-token";
    env.folder = (dir / "bridge").string();
    env.token_file = (dir / "16bitForge.bridge-token").string();
    // Race mode already on: the port is configured, but nothing accepts yet.
    CHECK(bridge.start(thread, port, env, true));
    CHECK(bridge.token() == "test-token");
    CHECK(fs::is_regular_file(env.token_file));
    CHECK(bridge.suspended());
    CHECK(!bridge.listening());
    {
        Client early;
        CHECK(!early.connect_to(port));
    }

    thread.call([](EmuThread::Core& core) { core.state = RunState::Running; });
    bridge.resume_after_race();
    CHECK(wait_until([&] { return bridge.listening(); }));
    const uint64_t at_listen = thread.call([](EmuThread::Core& core) { return core.emu.frame_count(); });
    const bool paused_at_listen = thread.call([](EmuThread::Core& core) { return core.state == RunState::Paused; });
    CHECK(paused_at_listen);
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    const uint64_t still_listening = thread.call([](EmuThread::Core& core) { return core.emu.frame_count(); });
    CHECK(still_listening == at_listen);
    Client client;
    CHECK(wait_until([&] { return client.connect_to(port); }));
    CHECK(wait_until([&] { return bridge.client_connected(); }));

    // A command pauses a running core, on the emulation thread.
    thread.call([](EmuThread::Core& core) { core.state = RunState::Running; });
    CHECK(client.command("auth test-token") == "OK authenticated");
    const std::string hello = client.command("hello");
    CHECK(hello == "OK 16bit Forge test bridge 2");
    const bool paused = thread.call([](EmuThread::Core& core) { return core.state == RunState::Paused; });
    CHECK(paused);

    const uint64_t before = thread.call([](EmuThread::Core& core) { return core.emu.frame_count(); });
    const std::string stepped = client.command("step 4 p1=B");
    const uint64_t after = thread.call([](EmuThread::Core& core) { return core.emu.frame_count(); });
    CHECK(after == before + 4);
    CHECK(stepped.find("frame=" + std::to_string(after)) != std::string::npos);
    thread.wait_frame(EmuThread::kFrameNs * 8);
    CHECK(thread.take_frame());
    CHECK(thread.frame().frame == after);
    CHECK(client.command("") == "ERR empty");
    thread.call([](EmuThread::Core& core) { core.state = RunState::Running; });
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    const uint64_t held = thread.call([](EmuThread::Core& core) { return core.emu.frame_count(); });
    CHECK(held == after);
    const std::string hashed = client.command("wram_hash");
    CHECK(hashed.rfind("OK ", 0) == 0 && digest_of(hashed).size() == 40);

    // Race mode drops the client and stops listening. The flag is visible at once;
    // the listen socket closes on the bridge thread, so connect is retried until it fails.
    bridge.suspend_for_race();
    CHECK(bridge.suspended());
    CHECK(!bridge.listening());
    CHECK(!client.read_line());
    CHECK(wait_until([&] { return !bridge.client_connected(); }));
    bool refused = false;
    for (int i = 0; i < 50; i++) {
        Client again;
        if (!again.connect_to(port)) {
            refused = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(refused);

    bridge.resume_after_race();
    CHECK(wait_until([&] { return bridge.listening(); }));
    Client after_race;
    CHECK(wait_until([&] { return after_race.connect_to(port); }));
    CHECK(after_race.command("auth test-token") == "OK authenticated");
    CHECK(after_race.command("hello").rfind("OK ", 0) == 0);
    // Race mode on the core, without going through the UI: the next command is refused
    // and the connection closes. App::set_race does this suspend itself before the restart.
    thread.call([](EmuThread::Core& core) { core.emu.set_race(true); });
    CHECK(after_race.command("frames") == "ERR race mode");
    const uint64_t raced = thread.call([](EmuThread::Core& core) { return core.emu.frame_count(); });
    CHECK(raced == 0);

    bridge.stop();
    thread.stop();
    SDL_Quit();
#ifdef _WIN32
    WSACleanup();
#endif
}

auto test_token_http_and_paths() -> void {
#ifdef _WIN32
    WSADATA data{};
    CHECK(WSAStartup(MAKEWORD(2, 2), &data) == 0);
#endif
    CHECK(bridge_foreign_line("POST / HTTP/1.1"));
    CHECK(bridge_foreign_line("Host: 127.0.0.1"));
    CHECK(bridge_foreign_line("GET /"));
    CHECK(!bridge_foreign_line("hello"));
    CHECK(!bridge_foreign_line("auth test-token"));
    CHECK(!bridge_foreign_line("shot my shot.png"));

    const fs::path dir = scratch_dir();
    CHECK(fs::path(bridge_confine_path(dir.string(), "shot.png", true)) == (dir / "shot.png"));
    CHECK(fs::path(bridge_confine_path(dir.string(), "sub/run.bfm", true)) == (dir / "sub" / "run.bfm"));
    CHECK(bridge_confine_path(dir.string(), "../escape.png", true).empty());
    CHECK(bridge_confine_path(dir.string(), (dir / "abs.png").string(), true).empty());
#ifndef _WIN32
    const fs::path outside = scratch_dir();
    fs::create_directory_symlink(outside, dir / "escape");
    CHECK(bridge_confine_path(dir.string(), "escape/x.png", true).empty());
#endif

    Harness h;
    CHECK(h.run("shot ../escape.png").line == "ERR bad path");
    CHECK(h.run("shot " + (h.dir / "abs.png").string()).line == "ERR bad path");
    CHECK(h.run("record ../x.bfm").line == "ERR bad path");
    CHECK(!fs::exists(h.dir.parent_path() / "escape.png"));

    CHECK(SDL_Init(0));
    const std::string rom = test_rom::write_test_rom(9);
    EmuThread thread;
    thread.core().emu.set_data_dir(dir.string());
    CHECK(thread.core().emu.load(rom));
    thread.core().state = RunState::Paused;
    thread.start();

    const int port = free_port();
    CHECK(port > 0);
    Bridge bridge;
    BridgeEnv env{"16bit Forge test", "bridge-test"};
    env.token = "session-token";
    env.folder = (dir / "bridge").string();
    CHECK(bridge.start(thread, port, env, false));
    CHECK(wait_until([&] { return bridge.listening(); }));

    {
        Client client;
        CHECK(wait_until([&] { return client.connect_to(port); }));
        CHECK(client.command("hello") == "ERR unauthorized");
        CHECK(!client.read_line());
        CHECK(wait_until([&] { return !bridge.client_connected(); }));
    }
    {
        Client client;
        CHECK(wait_until([&] { return client.connect_to(port); }));
        CHECK(client.command("auth wrong") == "ERR unauthorized");
        CHECK(!client.read_line());
        CHECK(wait_until([&] { return !bridge.client_connected(); }));
    }
    {
        Client client;
        CHECK(wait_until([&] { return client.connect_to(port); }));
        CHECK(client.send_line("POST / HTTP/1.1"));
        const auto reply = client.read_line();
        CHECK(reply && *reply == "ERR not a bridge command");
        CHECK(!client.read_line());
        CHECK(!fs::exists("/tmp/evil.bfm"));
        CHECK(!fs::exists(fs::path(env.folder) / "evil.bfm"));
        CHECK(wait_until([&] { return !bridge.client_connected(); }));
    }
    {
        Client client;
        CHECK(wait_until([&] { return client.connect_to(port); }));
        CHECK(client.command("auth session-token") == "OK authenticated");
        CHECK(client.command("hello").rfind("OK ", 0) == 0);
        CHECK(client.command("shot inside.png").rfind("OK shot inside.png ", 0) == 0);
        CHECK(fs::is_regular_file(fs::path(env.folder) / "inside.png"));
        CHECK(client.command("shot ../outside.png") == "ERR bad path");
        CHECK(client.command("quit") == "OK bye");
    }

    bridge.stop();
    thread.stop();
    SDL_Quit();
#ifdef _WIN32
    WSACleanup();
#endif
}

}  // namespace

int main() {
    utils::Logger::set_level(utils::LogLevel::Error);
    const struct {
        const char* name;
        void (*fn)();
    } tests[] = {
        {"Protocol: commands and rejected lines", test_parse},
        {"WRAM hash, snapshots, movies, race mode", test_commands_and_hash},
        {"Skipped pictures match a full draw", test_draw_skip_matches},
        {"Interlaced skip matches a full draw", test_interlace_weave_matches},
        {"State changes republish the picture", test_republish},
        {"shot writes a PNG and leaves the machine", test_shot},
        {"Listener: loopback, pause, race disconnect", test_listener},
        {"Token, HTTP disconnect, path confinement", test_token_http_and_paths},
    };
    int failed = 0;
    for (const auto& t : tests) {
        const int before = checks_failed;
        std::printf("  %-58s", t.name);
        t.fn();
        const bool ok = checks_failed == before;
        failed += ok ? 0 : 1;
        std::printf("%s\n", ok ? " PASS" : "\n  FAIL");
    }
    const int count = static_cast<int>(std::size(tests));
    std::printf("=== Results: %d passed, %d failed ===\n", count - failed, failed);
    return failed == 0 ? 0 : 1;
}
