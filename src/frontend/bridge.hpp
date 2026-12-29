// SPDX-License-Identifier: MIT
#pragma once
// Opt-in automation bridge: a line protocol on 127.0.0.1 so another program can
// pause, step, read memory, snapshot, and record or play a movie. Off unless a
// port is set. Race mode drops a connected client and stops listening.
//
// The protocol is docs/automation-bridge.md. bridge_execute() is the whole
// command set with no socket, which is what the tests call. Bridge is the
// listener; it runs every command with EmuThread::call, on the emulation thread.
// No socket types and no third-party types live in this header.

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace bitforge::frontend {

class Emulator;
class EmuThread;

inline constexpr int kBridgeProtocol = 2;
// One hour of frames at 60 per second. A single step stays inside this.
inline constexpr int kBridgeMaxStepFrames = 60 * 3600;
inline constexpr int kBridgeMaxRamBytes = 4096;
inline constexpr std::size_t kBridgeMaxSnapshots = 64;
inline constexpr int kBridgeMaxLine = 8192;
inline constexpr int kBridgeMaxId = 32;

// In-memory snapshots for this process. A slot is just an id such as "0" or
// "3": nothing here is written to the save-state files.
struct BridgeMarks {
    std::map<std::string, std::vector<uint8_t>> saved;
    // steady_clock nanoseconds of the last frame whose pixels were drawn. 0: none yet.
    uint64_t last_picture_ns = 0;
};

struct BridgeReply {
    std::string line;  // no trailing newline
    bool close = false;
    bool picture = false;  // a new game picture was drawn; the window should show it
};

// What a recording started from the bridge writes into the movie.
// `cancel` is set for the whole of a long step or playback (race mode); tests leave it null.
struct BridgeEnv {
    std::string version;  // "16bit Forge <version>"
    std::string author;
    const std::atomic<bool>* cancel = nullptr;
    // Emulation thread, after a step draws a frame the window should show before
    // the command returns. Tests leave this null. `show_picture_arg` is the thread.
    void (*show_picture)(void* arg) = nullptr;
    void* show_picture_arg = nullptr;
    // While gameplay is recording, every stepped frame is drawn and captured.
    bool draw_every_frame = false;
    void (*after_frame)(Emulator& emu, void* arg) = nullptr;
    void* after_frame_arg = nullptr;
    // Socket session token. Empty on start: Bridge generates one. Tests of
    // bridge_execute() leave this empty; the listener still requires it.
    std::string token;
    // Folder every path command is confined to. Empty: path commands fail.
    std::string folder;
    // If set, start() writes the session token here (next to the settings file).
    std::string token_file;
};

// True when `line` is HTTP or other traffic that is not this protocol.
auto bridge_foreign_line(std::string_view line) -> bool;

// Resolves `client` under `folder`. Empty result: the path is refused
// (absolute, `..`, a symlink that leaves the folder, or no folder).
auto bridge_confine_path(std::string_view folder, std::string_view client, bool create_parents) -> std::string;

// "" when `line` is a command this bridge understands. Otherwise the reason,
// without an "ERR " prefix (a trailing CR is ignored, as on the socket).
auto bridge_command_error(std::string_view line) -> std::string;

// Runs one command. The caller is the only code touching `emu` (the emulation
// thread, or a test that owns the emulator). An empty game, a bad line, and
// race mode all come back as "ERR ...".
auto bridge_execute(Emulator& emu, BridgeMarks& marks, std::string_view line, const BridgeEnv& env) -> BridgeReply;

// Listens on 127.0.0.1 only. A port of 0 leaves it off.
class Bridge {
public:
    Bridge();
    Bridge(const Bridge&) = delete;
    auto operator=(const Bridge&) -> Bridge& = delete;
    ~Bridge();

    // False when `port` is outside 0..65535 or the socket will not bind.
    // `suspended`: don't listen yet (race mode is already on). `emu` must outlive
    // this bridge; every command is EmuThread::call.
    auto start(EmuThread& emu, int port, BridgeEnv env, bool suspended) -> bool;
    auto stop() -> void;

    // Drop the client and stop listening until resume_after_race(). Safe from
    // the UI thread, including while a command is running.
    auto suspend_for_race() -> void;
    auto resume_after_race() -> void;

    auto listening() const -> bool;
    auto port() const -> int;
    auto client_connected() const -> bool;
    auto suspended() const -> bool;
    auto token() const -> std::string;
    auto folder() const -> std::string;

private:
    struct Server;
    std::unique_ptr<Server> server_;
};

}  // namespace bitforge::frontend
