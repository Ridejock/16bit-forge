// SPDX-License-Identifier: MIT
// Localhost automation bridge (frontend/bridge.hpp, docs/automation-bridge.md).
// The line parser and bridge_execute() do not touch a socket. The listener below
// binds 127.0.0.1 only and runs each line with EmuThread::call.

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "frontend/bridge.hpp"

#include "frontend/emu_thread.hpp"
#include "frontend/emulator.hpp"
#include "frontend/png.hpp"
#include "speedrun/movie.hpp"
#include "utils/logging.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <random>
#include <thread>
#include <utility>

namespace fs = std::filesystem;

namespace bitforge::frontend {

namespace {

#ifdef _WIN32
using Sock = SOCKET;
constexpr Sock kBadSock = INVALID_SOCKET;
#else
using Sock = int;
constexpr Sock kBadSock = -1;
#endif

auto sock_ok(Sock fd) -> bool { return fd != kBadSock; }

auto close_sock(Sock fd) -> void {
    if (!sock_ok(fd)) return;
#ifdef _WIN32
    closesocket(fd);
#else
    ::close(fd);
#endif
}

auto shutdown_sock(Sock fd) -> void {
    if (!sock_ok(fd)) return;
#ifdef _WIN32
    shutdown(fd, SD_BOTH);
#else
    ::shutdown(fd, SHUT_RDWR);
#endif
}

auto set_opt(Sock fd, int level, int name, int value) -> void {
#ifdef _WIN32
    setsockopt(fd, level, name, reinterpret_cast<const char*>(&value), sizeof(value));
#else
    setsockopt(fd, level, name, &value, sizeof(value));
#endif
}

auto sock_send(Sock fd, const char* data, size_t size) -> int {
#ifdef _WIN32
    return ::send(fd, data, static_cast<int>(size), 0);
#else
    return static_cast<int>(::send(fd, data, size, MSG_NOSIGNAL));
#endif
}

auto sock_recv(Sock fd, char* data, size_t size) -> int {
#ifdef _WIN32
    return ::recv(fd, data, static_cast<int>(size), 0);
#else
    return static_cast<int>(::recv(fd, data, size, 0));
#endif
}

// shutdown() does not wake a thread blocked in accept() on Windows, so the
// listener never blocks in accept or recv. It waits in select and notices
// stop / race mode on its own.
auto set_nonblocking(Sock fd) -> void {
#ifdef _WIN32
    u_long on = 1;
    ioctlsocket(fd, FIONBIO, &on);
#else
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0) ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
#endif
}

auto io_blocked() -> bool {
#ifdef _WIN32
    const int err = WSAGetLastError();
    return err == WSAEWOULDBLOCK || err == WSAEINPROGRESS;
#else
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINPROGRESS;
#endif
}

// 1 when `fd` is ready, 0 on timeout, -1 on error.
auto wait_socket(Sock fd, bool write, int timeout_ms) -> int {
    if (!sock_ok(fd)) return -1;
    fd_set bits;
    fd_set errs;
    FD_ZERO(&bits);
    FD_ZERO(&errs);
    FD_SET(fd, &bits);
    FD_SET(fd, &errs);
    timeval tv{};
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
#ifdef _WIN32
    const int ready = ::select(0, write ? nullptr : &bits, write ? &bits : nullptr, &errs, &tv);
#else
    const int ready = ::select(static_cast<int>(fd) + 1, write ? nullptr : &bits, write ? &bits : nullptr, &errs, &tv);
#endif
    if (ready < 0) return -1;
    if (ready == 0) return 0;
    if (FD_ISSET(fd, &errs) && !FD_ISSET(fd, &bits)) return -1;
    return 1;
}

auto lower_copy(std::string_view text) -> std::string {
    std::string out(text);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

auto eq_ignore_case(std::string_view a, std::string_view b) -> bool {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++) {
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) return false;
    }
    return true;
}

auto trim_end(std::string_view text) -> std::string_view {
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r')) text.remove_suffix(1);
    return text;
}

// Skips leading spaces. The word is taken out of `line`.
auto next_word(std::string_view& line) -> std::string_view {
    while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) line.remove_prefix(1);
    if (line.empty()) return {};
    size_t n = 0;
    while (n < line.size() && line[n] != ' ' && line[n] != '\t') n++;
    const std::string_view word = line.substr(0, n);
    line.remove_prefix(n);
    return word;
}

auto rest_path(std::string_view line) -> std::string_view {
    while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) line.remove_prefix(1);
    return trim_end(line);
}

auto cancelled(const BridgeEnv& env) -> bool {
    return env.cancel != nullptr && env.cancel->load(std::memory_order_relaxed);
}

auto http_method(std::string_view word) -> bool {
    static constexpr std::string_view kMethods[] = {"GET", "POST", "PUT", "HEAD", "OPTIONS", "DELETE", "PATCH", "CONNECT", "TRACE"};
    for (const std::string_view method : kMethods) {
        if (word.size() >= method.size() && eq_ignore_case(word.substr(0, method.size()), method) &&
            (word.size() == method.size() || word[method.size()] == ' ' || word[method.size()] == '\t')) {
            return true;
        }
    }
    return false;
}

auto looks_like_http_header(std::string_view line) -> bool {
    const size_t colon = line.find(':');
    if (colon == std::string_view::npos || colon == 0) return false;
    for (size_t i = 0; i < colon; i++) {
        const unsigned char c = static_cast<unsigned char>(line[i]);
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
        if (!ok) return false;
    }
    return colon + 1 < line.size() && (line[colon + 1] == ' ' || line[colon + 1] == '\t');
}

auto path_inside(const fs::path& root, const fs::path& candidate) -> bool {
    std::error_code ec;
    const fs::path base = fs::weakly_canonical(root, ec);
    if (ec) return false;
    const fs::path resolved = fs::weakly_canonical(candidate, ec);
    if (ec) return false;
    const fs::path rel = resolved.lexically_relative(base);
    if (rel.empty() || rel.is_absolute()) return false;
    for (const fs::path& part : rel) {
        if (part == "..") return false;
    }
    return true;
}

enum class Cmd : uint8_t {
    Hello, Pause, Frames, Step, Ram, Hash, Shot, Save, Load, Free, Record, Stop, Play, Reset, Power, Quit
};

struct Command {
    Cmd cmd = Cmd::Hello;
    int frames = 0;
    uint16_t pad0 = 0;
    uint16_t pad1 = 0;
    debug::Region region = debug::Region::Wram;
    uint32_t offset = 0;
    uint32_t length = 0;
    std::string id;
    std::string path;
    std::string io_path;
    std::string hash;
    bool from_state = false;
};

auto parse_u32(std::string_view text, uint32_t& out) -> bool {
    if (text.empty()) return false;
    int base = 10;
    if (text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
        text.remove_prefix(2);
        base = 16;
        if (text.empty()) return false;
    }
    uint64_t value = 0;
    for (unsigned char c : text) {
        int digit = -1;
        if (c >= '0' && c <= '9') digit = c - '0';
        else if (base == 16 && c >= 'a' && c <= 'f') digit = c - 'a' + 10;
        else if (base == 16 && c >= 'A' && c <= 'F') digit = c - 'A' + 10;
        else return false;
        value = value * static_cast<uint64_t>(base) + static_cast<uint64_t>(digit);
        if (value > 0xFFFFFFFFull) return false;
    }
    out = static_cast<uint32_t>(value);
    return true;
}

auto parse_frame_count(std::string_view text, int& out) -> bool {
    if (text.empty() || text.size() > 9) return false;
    int value = 0;
    for (char c : text) {
        if (c < '0' || c > '9') return false;
        value = value * 10 + (c - '0');
        if (value > kBridgeMaxStepFrames) return false;
    }
    if (value < 1) return false;
    out = value;
    return true;
}

auto valid_id(std::string_view id) -> bool {
    if (id.empty() || id.size() > static_cast<size_t>(kBridgeMaxId)) return false;
    for (unsigned char c : id) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) return false;
    }
    return true;
}

auto is_sha1_text(std::string_view text) -> bool {
    if (text.size() != 40) return false;
    for (unsigned char c : text) {
        if (!std::isxdigit(c)) return false;
    }
    return true;
}

// Names (any case) joined by '+' or ',', or 0 / 0xHHHH / a decimal mask.
auto parse_buttons(std::string_view spec, uint16_t& out) -> std::string {
    if (spec.empty() || spec == "-" || spec == "0") {
        out = 0;
        return {};
    }
    uint32_t mask = 0;
    if (spec.size() > 2 && spec[0] == '0' && (spec[1] == 'x' || spec[1] == 'X')) {
        if (!parse_u32(spec, mask) || mask > 0xFFFF) return "bad buttons";
        out = static_cast<uint16_t>(mask);
        return {};
    }
    bool all_digits = true;
    for (char c : spec) {
        if (c < '0' || c > '9') all_digits = false;
    }
    if (all_digits) {
        if (!parse_u32(spec, mask) || mask > 0xFFFF) return "bad buttons";
        out = static_cast<uint16_t>(mask);
        return {};
    }
    while (!spec.empty()) {
        const size_t cut = spec.find_first_of("+,");
        const std::string_view name = spec.substr(0, cut);
        if (name.empty()) return "bad buttons";
        const auto found = std::find_if(kPadButtons.begin(), kPadButtons.end(), [name](const PadButton& button) {
            return eq_ignore_case(button.name, name);
        });
        if (found == kPadButtons.end()) return "unknown button " + std::string(name);
        mask |= found->mask;
        if (cut == std::string_view::npos) break;
        spec.remove_prefix(cut + 1);
    }
    out = static_cast<uint16_t>(mask);
    return {};
}

auto parse_pad_arg(std::string_view word, Command& cmd, bool& saw0, bool& saw1) -> std::string {
    const auto eq = word.find('=');
    if (eq == std::string_view::npos || eq == 0) return "bad buttons";
    const std::string key = lower_copy(word.substr(0, eq));
    const std::string_view spec = word.substr(eq + 1);
    uint16_t* pad = nullptr;
    bool* saw = nullptr;
    if (key == "p1") {
        pad = &cmd.pad0;
        saw = &saw0;
    } else if (key == "p2") {
        pad = &cmd.pad1;
        saw = &saw1;
    } else {
        return "unknown argument";
    }
    if (*saw) return "repeated " + key;
    if (spec.empty()) return "bad buttons";
    *saw = true;
    return parse_buttons(spec, *pad);
}

// "" and a filled command, or the reason (no "ERR " prefix).
auto parse_command(std::string_view line, Command& cmd) -> std::string {
    line = trim_end(line);
    const std::string_view word = next_word(line);
    if (word.empty()) return "empty";
    const std::string name = lower_copy(word);
    auto no_more = [&]() -> std::string {
        if (!rest_path(line).empty()) return "unexpected argument";
        return {};
    };
    if (name == "hello") {
        cmd.cmd = Cmd::Hello;
        return no_more();
    }
    if (name == "pause") {
        cmd.cmd = Cmd::Pause;
        return no_more();
    }
    if (name == "frames") {
        cmd.cmd = Cmd::Frames;
        return no_more();
    }
    if (name == "wram_hash") {
        cmd.cmd = Cmd::Hash;
        return no_more();
    }
    if (name == "shot") {
        cmd.cmd = Cmd::Shot;
        const std::string_view path = rest_path(line);
        if (path.empty()) return "missing path";
        cmd.path = std::string(path);
        return {};
    }
    if (name == "stop") {
        cmd.cmd = Cmd::Stop;
        return no_more();
    }
    if (name == "reset") {
        cmd.cmd = Cmd::Reset;
        return no_more();
    }
    if (name == "power") {
        cmd.cmd = Cmd::Power;
        return no_more();
    }
    if (name == "quit") {
        cmd.cmd = Cmd::Quit;
        return no_more();
    }
    if (name == "step") {
        cmd.cmd = Cmd::Step;
        if (!parse_frame_count(next_word(line), cmd.frames)) return "bad frame count";
        bool saw0 = false;
        bool saw1 = false;
        for (;;) {
            const std::string_view arg = next_word(line);
            if (arg.empty()) break;
            if (const std::string why = parse_pad_arg(arg, cmd, saw0, saw1); !why.empty()) return why;
        }
        return {};
    }
    if (name == "ram") {
        cmd.cmd = Cmd::Ram;
        const std::string region = lower_copy(next_word(line));
        if (region == "wram") cmd.region = debug::Region::Wram;
        else if (region == "sram") cmd.region = debug::Region::Sram;
        else return "bad region";
        if (!parse_u32(next_word(line), cmd.offset)) return "bad offset";
        if (!parse_u32(next_word(line), cmd.length) || cmd.length == 0 || cmd.length > static_cast<uint32_t>(kBridgeMaxRamBytes)) {
            return "bad length";
        }
        return no_more();
    }
    if (name == "save" || name == "load" || name == "free") {
        cmd.cmd = name == "save" ? Cmd::Save : name == "load" ? Cmd::Load : Cmd::Free;
        const std::string_view id = next_word(line);
        if (!valid_id(id)) return "bad id";
        cmd.id = std::string(id);
        return no_more();
    }
    if (name == "record" || name == "record_state") {
        cmd.cmd = Cmd::Record;
        cmd.from_state = name == "record_state";
        const std::string_view path = rest_path(line);
        if (path.empty()) return "missing path";
        cmd.path = std::string(path);
        return {};
    }
    if (name == "play") {
        cmd.cmd = Cmd::Play;
        const std::string_view maybe = next_word(line);
        if (eq_ignore_case(maybe, "hash")) {
            const std::string_view hex = next_word(line);
            if (!is_sha1_text(hex)) return "hash must be 40 hex digits";
            cmd.hash = lower_copy(hex);
            const std::string_view path = rest_path(line);
            if (path.empty()) return "missing path";
            cmd.path = std::string(path);
            return {};
        }
        // `maybe` was the first path word. Put the tail back together.
        std::string path(maybe);
        const std::string_view tail = rest_path(line);
        if (!tail.empty()) {
            path.push_back(' ');
            path.append(tail);
        }
        if (path.empty()) return "missing path";
        cmd.path = std::move(path);
        return {};
    }
    return "unknown command";
}

auto err_line(std::string reason) -> BridgeReply { return {"ERR " + std::move(reason), false}; }

auto ok_line(std::string rest) -> BridgeReply { return {"OK " + std::move(rest), false}; }

// The window should show whatever picture this command left behind.
auto show(BridgeReply reply) -> BridgeReply {
    reply.picture = true;
    return reply;
}

constexpr uint64_t kPictureGapNs = 50'000'000;  // show a frame 20 times a second, not once a step

auto steady_ns() -> uint64_t {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                      std::chrono::steady_clock::now().time_since_epoch())
                                      .count());
}

struct FrameRun {
    std::string error;
    bool picture = false;  // at least one frame was plotted
};

// How this run lines up with a movie, before the frame is consumed. `end`: this frame
// is the movie's last. `before`: one frame of the movie remains after this one.
struct MovieEdge {
    bool end = false;
    bool before = false;
};

auto movie_edge(const Emulator& emu) -> MovieEdge {
    if (emu.movie_mode() != MovieMode::Playing) return {};
    const MovieStatus st = emu.movie_status();
    if (st.frames == 0 || st.frame >= st.frames) return {};
    MovieEdge edge;
    edge.end = st.frame + 1 >= st.frames;
    edge.before = !edge.end && st.frame + 2 >= st.frames;
    return edge;
}

// Pixel work is most of a frame. Plot about 20 times a second, and always plot the
// frame the run stops on and the one before it. A picture woven from two fields keeps
// the previous frame's rows, so a heartbeat publishes only after that field was drawn too.
auto run_bridge_frames(Emulator& emu, BridgeMarks& marks, uint64_t frames, const BridgeEnv& env, bool movie) -> FrameRun {
    bool drew = false;
    // The frame already on screen was plotted, unless this is the first picture.
    bool prev_drawn = marks.last_picture_ns != 0;
    bool finish_weave = false;  // this field is drawn; publish the next one with it
    std::string error;
    for (uint64_t i = 0; i < frames && error.empty(); i++) {
        if (cancelled(env)) {
            error = "race mode";
            break;
        }
        if (movie && emu.movie_at_end()) break;
        const MovieEdge edge = movie ? movie_edge(emu) : MovieEdge{};
        const bool end = i + 1 == frames || edge.end;
        const bool before_end = !end && (i + 2 == frames || edge.before);
        const uint64_t now = steady_ns();
        const bool due = marks.last_picture_ns == 0 || now - marks.last_picture_ns >= kPictureGapNs;
        // Keep drawing until a real picture replaces the test pattern, then only on the
        // heartbeat and on the frames the step leaves behind.
        const bool preview = due || emu.showing_test_pattern() || finish_weave;
        bool plot = env.draw_every_frame || end || before_end || preview;
        // A woven heartbeat needs the previous field. Draw this one and publish the next
        // when that field was skipped. The stopping frame is published after the command.
        bool publish = false;
        if (preview && !end) {
            const bool pair_ready = finish_weave || !emu.interlace() || prev_drawn;
            if (!pair_ready) {
                plot = true;
                finish_weave = true;
            } else {
                publish = true;
                finish_weave = false;
            }
        }
        emu.set_draw_pixels(plot);
        emu.run_frame();
        if (env.after_frame) env.after_frame(emu, env.after_frame_arg);
        prev_drawn = plot;
        if (plot) {
            drew = true;
            if (preview) marks.last_picture_ns = steady_ns();
            if (publish && env.show_picture) env.show_picture(env.show_picture_arg);
        }
    }
    emu.set_draw_pixels(true);
    return {std::move(error), drew};
}

auto frame_fields(const Emulator& emu) -> std::string {
    const char* movie = "off";
    if (emu.movie_mode() == MovieMode::Recording) movie = "recording";
    else if (emu.movie_at_end()) movie = "end";
    else if (emu.movie_mode() == MovieMode::Playing) movie = "playing";
    return "frame=" + std::to_string(emu.frame_count()) + " lag=" + std::to_string(emu.lag_frames()) + " movie=" + movie;
}

auto to_hex(std::span<const uint8_t> bytes) -> std::string {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(bytes.size() * 2, '0');
    for (size_t i = 0; i < bytes.size(); i++) {
        out[i * 2] = kHex[bytes[i] >> 4];
        out[i * 2 + 1] = kHex[bytes[i] & 0x0F];
    }
    return out;
}

auto need_game(const Emulator& emu) -> bool { return emu.loaded(); }

auto resolve_command_path(Command& cmd, const BridgeEnv& env, bool create_parents) -> std::string {
    const std::string resolved = bridge_confine_path(env.folder, cmd.path, create_parents);
    if (resolved.empty()) return "bad path";
    cmd.io_path = resolved;
    return {};
}

}  // namespace

auto bridge_foreign_line(std::string_view line) -> bool {
    line = trim_end(line);
    if (line.empty()) return false;
    for (unsigned char c : line) {
        if (c < 0x20 && c != '\t') return true;
    }
    if (looks_like_http_header(line)) return true;
    std::string_view rest = line;
    if (http_method(next_word(rest))) return true;
    return line.find(" HTTP/") != std::string_view::npos;
}

auto bridge_confine_path(std::string_view folder, std::string_view client, bool create_parents) -> std::string {
    if (folder.empty() || client.empty()) return {};
    if (client.find('\0') != std::string_view::npos) return {};
    const fs::path asked{std::string(client)};
    if (asked.empty() || asked.is_absolute() || asked.has_root_name() || asked.has_root_directory()) return {};
    for (const fs::path& part : asked) {
        if (part.empty() || part == "." || part == "..") return {};
    }
    std::error_code ec;
    fs::path root = fs::path(std::string(folder));
    if (create_parents) fs::create_directories(root, ec);
    if (!fs::exists(root, ec) || !fs::is_directory(root, ec)) return {};
    const fs::path dest = root / asked;
    const fs::path parent = dest.parent_path();
    if (create_parents) {
        fs::create_directories(parent, ec);
        if (ec) return {};
    }
    if (!path_inside(root, parent) || !path_inside(root, dest)) return {};
    if (fs::exists(dest, ec) && fs::is_symlink(dest, ec) && !path_inside(root, dest)) return {};
    // Clients may send `sub/file`; return the host's preferred separators.
    return dest.lexically_normal().make_preferred().string();
}

auto bridge_command_error(std::string_view line) -> std::string {
    Command cmd;
    return parse_command(line, cmd);
}

auto bridge_execute(Emulator& emu, BridgeMarks& marks, std::string_view line, const BridgeEnv& env) -> BridgeReply {
    // Race mode refuses the bridge outright, before a bad line gets its own error,
    // so a client that is still connected learns why and nothing else.
    if (emu.race() || cancelled(env)) return err_line("race mode");
    Command cmd;
    if (const std::string why = parse_command(line, cmd); !why.empty()) return err_line(why);

    switch (cmd.cmd) {
    case Cmd::Hello: {
        const std::string version = env.version.empty() ? std::string("16bit Forge") : env.version;
        return ok_line(version + " bridge " + std::to_string(kBridgeProtocol));
    }
    case Cmd::Quit:
        return {"OK bye", true};
    case Cmd::Pause:
        return ok_line("paused " + frame_fields(emu));
    case Cmd::Frames:
        return ok_line(frame_fields(emu));
    case Cmd::Hash: {
        if (!need_game(emu)) return err_line("no game");
        const std::string hex = emu.wram_sha1_hex();
        if (hex.empty()) return err_line("no wram");
        return ok_line(hex + " " + frame_fields(emu));
    }
    case Cmd::Shot: {
        if (!need_game(emu)) return err_line("no game");
        if (const std::string why = resolve_command_path(cmd, env, true); !why.empty()) return err_line(why);
        const uint32_t* pixels = emu.framebuffer();
        const int w = emu.width();
        const int h = emu.height();
        if (!pixels || w < 1 || h < 1) return err_line("no picture");
        // The core's picture for the frame already showing, not the game window
        // (no shader, no overlay). No frame runs, so the machine and its hash stay put.
        if (!write_png(cmd.io_path, pixels, w, h)) return err_line("could not write " + cmd.path);
        return ok_line("shot " + cmd.path + " frame=" + std::to_string(emu.frame_count()) + " width=" + std::to_string(w) +
                       " height=" + std::to_string(h));
    }
    case Cmd::Ram: {
        if (!need_game(emu)) return err_line("no game");
        const std::span<uint8_t> bytes = emu.memory(cmd.region);
        if (bytes.empty()) return err_line(cmd.region == debug::Region::Sram ? "no sram" : "no wram");
        if (cmd.offset > bytes.size() || cmd.length > bytes.size() - cmd.offset) return err_line("out of range");
        return ok_line(to_hex(std::span<const uint8_t>(bytes.data() + cmd.offset, cmd.length)));
    }
    case Cmd::Step: {
        if (!need_game(emu)) return err_line("no game");
        const bool playing = emu.movie_mode() == MovieMode::Playing;
        if (!playing) {
            // Held for every frame of this step. Omitted ports are released.
            // A movie supplies its own input; step does not change it.
            emu.set_port_device(0, bitforge::Device::Gamepad);
            emu.set_pad(0, 0, cmd.pad0);
            emu.set_port_device(1, bitforge::Device::Gamepad);
            emu.set_pad(1, 0, cmd.pad1);
        }
        const FrameRun run = run_bridge_frames(emu, marks, static_cast<uint64_t>(cmd.frames), env, playing);
        if (!run.error.empty()) return err_line(run.error);
        BridgeReply reply = ok_line(frame_fields(emu));
        reply.picture = run.picture;
        return reply;
    }
    case Cmd::Save: {
        if (!need_game(emu)) return err_line("no game");
        if (marks.saved.find(cmd.id) == marks.saved.end() && marks.saved.size() >= kBridgeMaxSnapshots) {
            return err_line("too many snapshots");
        }
        std::vector<uint8_t> snap = emu.save_snapshot();
        if (snap.empty()) return err_line("could not save");
        marks.saved.insert_or_assign(cmd.id, std::move(snap));
        return ok_line("saved " + cmd.id);
    }
    case Cmd::Load: {
        const auto it = marks.saved.find(cmd.id);
        if (it == marks.saved.end()) return err_line("unknown snapshot");
        if (!need_game(emu)) return err_line("no game");
        if (!emu.load_snapshot(it->second)) return err_line("could not load snapshot");
        return show(ok_line("loaded " + cmd.id + " " + frame_fields(emu)));
    }
    case Cmd::Free:
        if (marks.saved.erase(cmd.id) == 0) return err_line("unknown snapshot");
        return ok_line("freed " + cmd.id);
    case Cmd::Record: {
        if (!need_game(emu)) return err_line("no game");
        if (const std::string why = resolve_command_path(cmd, env, true); !why.empty()) return err_line(why);
        const speedrun::MovieStart start = cmd.from_state ? speedrun::MovieStart::SaveState : speedrun::MovieStart::PowerOn;
        const std::string why = emu.record_movie(start, cmd.io_path, {env.version, env.author});
        if (!why.empty()) return err_line(why);
        BridgeReply reply = ok_line("recording " + cmd.path);
        // Power-on recording boots the machine, so the window's old picture is gone.
        if (start == speedrun::MovieStart::PowerOn) reply = show(std::move(reply));
        return reply;
    }
    case Cmd::Stop: {
        if (emu.movie_mode() == MovieMode::Off) return err_line("no movie");
        const uint64_t frames = emu.movie().frames.size();
        const std::string why = emu.stop_movie();
        if (!why.empty()) return err_line(why);
        return ok_line("stopped frames=" + std::to_string(frames));
    }
    case Cmd::Play: {
        if (!need_game(emu)) return err_line("no game");
        if (const std::string why = resolve_command_path(cmd, env, false); !why.empty()) return err_line(why);
        speedrun::Movie movie;
        if (const std::string why = speedrun::read_movie(cmd.io_path, movie); !why.empty()) return err_line(why);
        const uint64_t total = movie.frames.size();
        if (const std::string why = emu.play_movie(std::move(movie), cmd.io_path); !why.empty()) return err_line(why);
        // The movie is installed (a power-on or a saved machine). The window must show it
        // even when the hash check then fails or no frames are run.
        if (cmd.hash.empty()) return show(ok_line("playing frames=" + std::to_string(total)));
        if (!emu.set_playback_wram_hash(cmd.hash)) return show(err_line("hash must be 40 hex digits"));
        const FrameRun run = run_bridge_frames(emu, marks, total, env, true);
        if (!run.error.empty()) return show(err_line(run.error));
        const Emulator::WramHashResult result = emu.playback_wram_hash();
        const std::string fields = frame_fields(emu);
        if (!result.checked) return show(err_line("playback did not reach the end"));
        return show(result.match ? ok_line("match " + fields + " wram_hash=" + result.actual)
                                  : err_line("mismatch " + fields + " wram_hash=" + result.actual + " expected=" + result.expected));
    }
    case Cmd::Reset: {
        if (!need_game(emu)) return err_line("no game");
        if (emu.movie_mode() == MovieMode::Playing) return err_line("a movie is playing");
        emu.reset();
        return show(ok_line("reset " + frame_fields(emu)));
    }
    case Cmd::Power: {
        if (!need_game(emu)) return err_line("no game");
        if (emu.movie_mode() == MovieMode::Playing) return err_line("a movie is playing");
        if (!emu.power_cycle()) return err_line("could not power on");
        return show(ok_line("power " + frame_fields(emu)));
    }
    }
    return err_line("unknown command");
}

// ---------------------------------------------------------------------------------------------

namespace {

auto write_line(Sock fd, std::string_view text) -> bool {
    std::string line(text);
    line.push_back('\n');
    size_t sent = 0;
    int waits = 0;
    while (sent < line.size()) {
        const int n = sock_send(fd, line.data() + sent, line.size() - sent);
        if (n > 0) {
            sent += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && io_blocked() && waits < 10 && wait_socket(fd, true, 100) > 0) {
            waits++;
            continue;
        }
        return false;
    }
    return true;
}

// One line without the newline. nullopt on disconnect, stop, or a line past kBridgeMaxLine.
// `stop` / `suspended` are polled so a blocked read cannot outlive race mode or shutdown.
auto read_line(Sock fd, std::string& pending, bool& too_long, const std::atomic<bool>& stop, const std::atomic<bool>& suspended)
    -> std::optional<std::string> {
    too_long = false;
    for (;;) {
        if (stop.load(std::memory_order_relaxed) || suspended.load(std::memory_order_relaxed)) return std::nullopt;
        const size_t cut = pending.find('\n');
        if (cut != std::string::npos) {
            std::string line = pending.substr(0, cut);
            pending.erase(0, cut + 1);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            return line;
        }
        if (pending.size() > static_cast<size_t>(kBridgeMaxLine)) {
            too_long = true;
            return std::nullopt;
        }
        const int ready = wait_socket(fd, false, 100);
        if (ready == 0) continue;
        if (ready < 0) return std::nullopt;
        char buf[1024];
        const int n = sock_recv(fd, buf, sizeof(buf));
        if (n == 0) return std::nullopt;
        if (n < 0) {
            if (io_blocked()) continue;
            return std::nullopt;
        }
        pending.append(buf, buf + n);
    }
}

auto loopback_only(Sock fd) -> bool {
    sockaddr_in bound{};
    socklen_t len = sizeof(bound);
    if (getsockname(fd, reinterpret_cast<sockaddr*>(&bound), &len) != 0) return false;
    return bound.sin_family == AF_INET && bound.sin_addr.s_addr == htonl(INADDR_LOOPBACK);
}

}  // namespace

struct Bridge::Server {
    EmuThread* emu = nullptr;
    BridgeEnv env;
    BridgeMarks marks;
    int configured_port = 0;
    std::atomic<bool> stop{false};
    std::atomic<bool> suspended{false};
    std::atomic<bool> listening{false};
    std::atomic<bool> client{false};
    std::mutex sock_mu;
    std::mutex wake_mu;
    std::condition_variable wake_cv;
    Sock listen_fd = kBadSock;
    Sock client_fd = kBadSock;
    std::thread thread;
#ifdef _WIN32
    bool wsa = false;
#endif

    auto poke() -> void {
        // The connected client, only. Closing or shutting down the listen socket
        // from this thread races accept(); the listener polls and closes it itself.
        std::lock_guard lock(sock_mu);
        shutdown_sock(client_fd);
    }

    auto close_listen() -> void {
        std::lock_guard lock(sock_mu);
        close_sock(listen_fd);
        listen_fd = kBadSock;
        listening.store(false, std::memory_order_release);
    }

    // Binds 127.0.0.1:<configured_port>. False if that is not where it landed.
    auto open_listen() -> bool {
        Sock fd = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (!sock_ok(fd)) return false;
        set_nonblocking(fd);
        set_opt(fd, SOL_SOCKET, SO_REUSEADDR, 1);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<uint16_t>(configured_port));
        if (inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) != 1) {
            close_sock(fd);
            return false;
        }
        if (suspended.load(std::memory_order_relaxed) || ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
            ::listen(fd, 1) != 0 || !loopback_only(fd)) {
            close_sock(fd);
            return false;
        }
        {
            std::lock_guard lock(sock_mu);
            if (suspended.load(std::memory_order_relaxed)) {
                close_sock(fd);
                return false;
            }
            close_sock(listen_fd);
            listen_fd = fd;
        }
        if (suspended.load(std::memory_order_relaxed)) {
            close_listen();
            return false;
        }
        listening.store(true, std::memory_order_release);
        utils::Logger::info("Automation bridge listening on 127.0.0.1:%d", configured_port);
        return true;
    }

    auto take_client() -> Sock {
        while (!stop.load(std::memory_order_relaxed) && !suspended.load(std::memory_order_relaxed)) {
            Sock listening_fd = kBadSock;
            {
                std::lock_guard lock(sock_mu);
                listening_fd = listen_fd;
            }
            if (!sock_ok(listening_fd)) return kBadSock;
            const int ready = wait_socket(listening_fd, false, 100);
            if (ready == 0) continue;
            if (ready < 0) return kBadSock;
            sockaddr_in peer{};
            socklen_t len = sizeof(peer);
            const Sock fd = ::accept(listening_fd, reinterpret_cast<sockaddr*>(&peer), &len);
            if (!sock_ok(fd)) {
                if (io_blocked()) continue;
                return kBadSock;
            }
            // The listen socket is loopback-only; drop anything that does not look like it.
            if (peer.sin_family != AF_INET || peer.sin_addr.s_addr != htonl(INADDR_LOOPBACK)) {
                close_sock(fd);
                continue;
            }
            set_nonblocking(fd);
            set_opt(fd, IPPROTO_TCP, TCP_NODELAY, 1);
            // Before serve() reads a command: the frame loop must not run another picture.
            emu->set_bridge_client(true);
            std::lock_guard lock(sock_mu);
            client_fd = fd;
            return fd;
        }
        return kBadSock;
    }

    auto clear_client(Sock fd) -> void {
        std::lock_guard lock(sock_mu);
        if (client_fd == fd) client_fd = kBadSock;
    }

    auto dispatch(std::string_view line) -> BridgeReply {
        return emu->call([&](EmuThread::Core& core) {
            // Checked on the emulation thread, before the command, so a race start
            // that is already queued cannot be overtaken by this line.
            if (stop.load(std::memory_order_relaxed) || suspended.load(std::memory_order_relaxed) || core.emu.race()) {
                return BridgeReply{"ERR race mode", true};
            }
            // A connected client holds the game. Frames move only when a command asks.
            core.state = RunState::Paused;
            core.advance_one = false;
            core.fast_forward_toggled = false;
            BridgeEnv run = env;
            run.draw_every_frame = core.video.active();
            run.after_frame = [](Emulator&, void* arg) { static_cast<EmuThread::Core*>(arg)->capture_video(); };
            run.after_frame_arg = &core;
            BridgeReply reply = bridge_execute(core.emu, marks, line, run);
            if (core.emu.race() || cancelled(env)) reply.close = true;
            // run_frame() inside the command does not go through the frame loop, which is
            // what publishes a picture. Only a command that plotted one asks for it.
            if (reply.picture && core.emu.loaded()) core.republish = true;
            return reply;
        });
    }

    auto serve(Sock fd) -> void {
        if (stop.load(std::memory_order_relaxed) || suspended.load(std::memory_order_relaxed)) {
            emu->set_bridge_client(false);
            return;
        }
        client.store(true, std::memory_order_release);
        utils::Logger::info("Automation bridge: client connected");
        // Pause before the first command so the game cannot run ahead of it.
        dispatch("pause");
        std::string pending;
        bool authed = false;
        while (!stop.load(std::memory_order_relaxed) && !suspended.load(std::memory_order_relaxed)) {
            bool too_long = false;
            const std::optional<std::string> line = read_line(fd, pending, too_long, stop, suspended);
            if (too_long) {
                write_line(fd, "ERR line too long");
                break;
            }
            if (!line) break;
            if (bridge_foreign_line(*line)) {
                write_line(fd, "ERR not a bridge command");
                break;
            }
            if (!authed) {
                std::string_view rest = *line;
                while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t')) rest.remove_prefix(1);
                const bool named = rest.size() >= 4 && (rest[0] == 'a' || rest[0] == 'A') && (rest[1] == 'u' || rest[1] == 'U') &&
                                   (rest[2] == 't' || rest[2] == 'T') && (rest[3] == 'h' || rest[3] == 'H') &&
                                   (rest.size() == 4 || rest[4] == ' ' || rest[4] == '\t');
                std::string_view given;
                if (named) {
                    given = rest.substr(4);
                    while (!given.empty() && (given.front() == ' ' || given.front() == '\t')) given.remove_prefix(1);
                    while (!given.empty() && (given.back() == ' ' || given.back() == '\t' || given.back() == '\r')) given.remove_suffix(1);
                }
                bool match = named && given.size() == env.token.size();
                unsigned char diff = 0;
                if (match) {
                    for (size_t i = 0; i < given.size(); i++) {
                        diff = static_cast<unsigned char>(diff | (static_cast<unsigned char>(given[i]) ^ static_cast<unsigned char>(env.token[i])));
                    }
                    match = diff == 0;
                }
                if (!match) {
                    write_line(fd, "ERR unauthorized");
                    break;
                }
                authed = true;
                if (!write_line(fd, "OK authenticated")) break;
                continue;
            }
            const BridgeReply reply = dispatch(*line);
            if (!write_line(fd, reply.line)) break;
            if (reply.close) break;
        }
        clear_client(fd);
        emu->set_bridge_client(false);
        client.store(false, std::memory_order_release);
        utils::Logger::info("Automation bridge: client disconnected");
    }

    auto pause_machine() -> void {
        emu->call([](EmuThread::Core& core) {
            core.state = RunState::Paused;
            core.advance_one = false;
            core.fast_forward_toggled = false;
        });
    }

    auto run() -> void {
        while (!stop.load(std::memory_order_relaxed)) {
            // Close on this thread (it owns the fd). Race mode must not leave the port open.
            if (suspended.load(std::memory_order_relaxed)) close_listen();
            {
                std::unique_lock lock(wake_mu);
                wake_cv.wait(lock, [&] { return stop.load(std::memory_order_relaxed) || !suspended.load(std::memory_order_relaxed); });
            }
            if (stop.load(std::memory_order_relaxed)) break;
            if (!listening.load(std::memory_order_acquire)) {
                // Paused before the port opens, so a client cannot observe frames that
                // ran during the handshake.
                pause_machine();
                if (!open_listen()) {
                    utils::Logger::error("Automation bridge did not bind 127.0.0.1:%d", configured_port);
                    suspended.store(true, std::memory_order_release);
                    continue;
                }
            }
            const Sock fd = take_client();
            if (!sock_ok(fd)) {
                if (stop.load(std::memory_order_relaxed) || suspended.load(std::memory_order_relaxed)) close_listen();
                else std::this_thread::sleep_for(std::chrono::milliseconds(10));
                continue;
            }
            if (stop.load(std::memory_order_relaxed) || suspended.load(std::memory_order_relaxed)) {
                emu->set_bridge_client(false);
                clear_client(fd);
                close_sock(fd);
                close_listen();
                continue;
            }
            serve(fd);
            close_sock(fd);
        }
        close_listen();
        client.store(false, std::memory_order_release);
    }

    auto request_stop() -> void {
        stop.store(true, std::memory_order_release);
        suspended.store(true, std::memory_order_release);
        poke();
        wake_cv.notify_all();
    }
};

Bridge::Bridge() = default;

Bridge::~Bridge() { stop(); }

auto Bridge::start(EmuThread& emu, int port, BridgeEnv env, bool race_suspended) -> bool {
    if (port == 0) return true;
    if (port < 1 || port > 65535 || server_) return false;
#ifdef _WIN32
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return false;
#endif
    server_ = std::make_unique<Server>();
#ifdef _WIN32
    server_->wsa = true;
#endif
    server_->emu = &emu;
    server_->env = std::move(env);
    server_->env.cancel = &server_->suspended;  // stable: server_ is not moved after this
    server_->env.show_picture = [](void* arg) { static_cast<EmuThread*>(arg)->publish_picture(); };
    server_->env.show_picture_arg = &emu;
    if (server_->env.token.empty()) {
        std::array<uint8_t, 16> bytes{};
        std::random_device rd;
        static constexpr char kHex[] = "0123456789abcdef";
        server_->env.token.resize(32);
        for (size_t i = 0; i < bytes.size(); i++) {
            bytes[i] = static_cast<uint8_t>(rd());
            server_->env.token[i * 2] = kHex[bytes[i] >> 4];
            server_->env.token[i * 2 + 1] = kHex[bytes[i] & 0x0F];
        }
    }
    if (!server_->env.folder.empty()) {
        std::error_code ec;
        fs::create_directories(server_->env.folder, ec);
    }
    if (!server_->env.token_file.empty()) {
        std::ofstream out(server_->env.token_file, std::ios::binary | std::ios::trunc);
        if (out) out << server_->env.token << '\n';
        else utils::Logger::error("Automation bridge could not write the session token file");
    }
    server_->configured_port = port;
    server_->suspended.store(race_suspended, std::memory_order_release);
    if (!race_suspended) server_->pause_machine();
    if (!race_suspended && !server_->open_listen()) {
        utils::Logger::error("Automation bridge did not bind 127.0.0.1:%d", port);
        server_.reset();
#ifdef _WIN32
        WSACleanup();
#endif
        return false;
    }
    Server* server = server_.get();
    server->thread = std::thread([server] { server->run(); });
    return true;
}

auto Bridge::stop() -> void {
    if (!server_) return;
    server_->request_stop();
    if (server_->thread.joinable()) server_->thread.join();
#ifdef _WIN32
    if (server_->wsa) WSACleanup();
#endif
    server_.reset();
}

auto Bridge::suspend_for_race() -> void {
    if (!server_) return;
    // The flag is first, so a command already inside call() bails between frames,
    // and the next command is refused. The listener polls its sockets, so it
    // sees this and closes the port itself (closing the fd here would race accept).
    server_->suspended.store(true, std::memory_order_release);
    server_->listening.store(false, std::memory_order_release);
    server_->poke();
    server_->wake_cv.notify_all();
    utils::Logger::info("Automation bridge off: race mode is on");
}

auto Bridge::resume_after_race() -> void {
    if (!server_ || server_->stop.load(std::memory_order_relaxed)) return;
    server_->suspended.store(false, std::memory_order_release);
    server_->wake_cv.notify_all();
}

auto Bridge::listening() const -> bool { return server_ && server_->listening.load(std::memory_order_acquire); }

auto Bridge::port() const -> int { return server_ ? server_->configured_port : 0; }

auto Bridge::client_connected() const -> bool { return server_ && server_->client.load(std::memory_order_acquire); }

auto Bridge::suspended() const -> bool { return server_ && server_->suspended.load(std::memory_order_acquire); }

auto Bridge::token() const -> std::string { return server_ ? server_->env.token : std::string(); }

auto Bridge::folder() const -> std::string { return server_ ? server_->env.folder : std::string(); }

}  // namespace bitforge::frontend
