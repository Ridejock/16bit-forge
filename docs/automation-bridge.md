# Automation bridge

The automation bridge lets a program on this computer drive a game that 16bit Forge
already has loaded. It is off unless you turn it on. Nothing listens on any address
except `127.0.0.1`.

The first line on a connection must be `auth <token>`. Any other first line, a wrong
token, or traffic that looks like HTTP closes the connection. After that, the bridge
sends one reply for every line, including a blank one. While a client is connected the game stays paused between
commands, and the window's Run / Pause control (Space) does not start frames. Frames
move when the client says `step`, or when a movie is played through to the end. A step
does not draw every frame it runs, so a client is not held to the speed of the picture.
While a step runs, the picture is refreshed about 20 times a second, and the frame the
step stops on is always drawn. A picture made of two fields is shown only once both
of those fields have been drawn. When the step finishes, the window shows that frame.
`record` from power-on, `play`, `load`, `reset` and `power` put a new picture in the
window as well.
Skipping a picture does not change anything the game can read.

Race mode closes the bridge. Turning race mode on drops a connected client and stops
listening. Turning it off lets a bridge you configured listen again. A command that was
already running finishes first; race mode then powers the game on, so that command is
not part of the race run.

This is a replay tool. A WRAM hash says that the same emulator version, the same ROM
and the same movie ended with the same work RAM. It does not say anything about how a
console behaves.

## Trying it

Start 16bit Forge with a ROM and a port:

```text
16bitForge path/to/game.sfc --bridge-port 45454
```

Or set it in `16bitForge.ini`, next to the program, so it listens every time you start
(still only on this computer):

```ini
[bridge]
port=45454
folder=bridge
token=
```

`--bridge-port` wins over the file for that run. `--bridge-port 0` leaves it off.
The status bar shows `Bridge 127.0.0.1:45454` while it is listening.

When the bridge starts it needs a session token. If `[bridge] token=` is empty, 16bit
Forge makes a new token for that run. The token is written to `16bitForge.bridge-token`
next to the settings file, and Emulation > Copy bridge token (or a click on Bridge in
the status bar) copies it. Set `token=` in the ini if a client should use the same
token every time.

`folder` is the only place the bridge reads or writes files. Paths in commands are
relative to that folder (default `bridge/` next to the program). Absolute paths,
`..`, and a symlink that leaves the folder are refused.

Load the ROM from the command line or from File > Open ROM before you rely on memory
or movies. The bridge does not open ROM files itself.

With a ROM on the command line and the bridge on, nothing runs until a command asks
for it. The first `frames` reply is `frame=0`. `power`, `record`, and `play` of a
power-on movie start the machine over, which is what a careful run wants: `reset`
does not. See below.

## Protocol

- TCP to `127.0.0.1` only. One client at a time.
- UTF-8 text. One command per line, ending in `\n` (`\r\n` is fine).
- The first command must be `auth <token>`. Success is `OK authenticated`. A missing
  or wrong token, a blank first line, or a line that is not a bridge command replies
  `ERR unauthorized` or `ERR not a bridge command` and closes the connection.
- After auth, one reply line, also ending in `\n`. A blank line is `ERR empty`, not silence.
- A reply is `OK` plus the rest, or `ERR` plus a short reason.
- Command words and button names ignore case. Paths and snapshot ids do not.
- While race mode is on, every command replies `ERR race mode` and the connection closes.
- A line that looks like HTTP (a request such as `POST / HTTP/1.1`, or a header such as
  `Host: ...`) closes the connection, including after auth.

Limits: a step is at most one hour of frames (216000). A `ram` read is at most 4096
bytes. An id is at most 32 characters, from `A-Z`, `a-z`, `0-9`, `_` and `-`. At most
64 snapshots are kept. A line longer than 8192 bytes closes the connection.

### Commands

| Command | Reply |
|---|---|
| `auth <token>` | `OK authenticated` (must be first) |
| `hello` | `OK 16bit Forge <version> bridge 2` |
| `pause` | `OK paused frame=<n> lag=<n> movie=<off\|recording\|playing\|end>` |
| `frames` | `OK frame=<n> lag=<n> movie=<...>` |
| `step <n> [p1=<buttons>] [p2=<buttons>]` | `OK frame=<n> lag=<n> movie=<...>` |
| `ram wram\|sram <offset> <len>` | `OK <hex>` |
| `wram_hash` | `OK <40 hex digits> frame=<n> lag=<n> movie=<...>` |
| `shot <path>` | `OK shot <path> frame=<n> width=<w> height=<h>` |
| `save <id>` | `OK saved <id>` |
| `load <id>` | `OK loaded <id> frame=<n> lag=<n> movie=<...>` |
| `free <id>` | `OK freed <id>` |
| `record <path>` | `OK recording <path>` |
| `record_state <path>` | `OK recording <path>` |
| `stop` | `OK stopped frames=<n>` |
| `play <path>` | `OK playing frames=<n>` |
| `play hash <40 hex digits> <path>` | `OK match ...` or `ERR mismatch ...` |
| `reset` | `OK reset frame=0 ...` |
| `power` | `OK power frame=0 ...` |
| `quit` | `OK bye` and the connection closes |

`quit` closes the bridge connection, not 16bit Forge. The game stays paused. After the
client has disconnected, Space runs it again. While a client is connected, Space and
Emulation > Run / Pause do not move the game.

`reset` is the reset button. The processors restart, and the frame count and lag go
back to 0 (frames since this reset). Work RAM is left as it was, so a hash after
`reset` still depends on the earlier play. `power` turns the machine off and on: work
RAM is the power-on fill, and the frame count is 0. Use `power`, `record`, or `play`
when a run has to start from a known memory state.

### Buttons

`p1` is controller port 1, `p2` is port 2. A missing port is all buttons released.
The same buttons are held for every frame of that `step`.

A spec is button names joined by `+` or `,`, or a mask: decimal, or hex with `0x`.
Names: `B Y Select Start Up Down Left Right A X L R`. The mask bits are the same
ones the emulator already uses for a gamepad (`B` is `0x8000`, `Y` is `0x4000`,
`Select` `0x2000`, `Start` `0x1000`, `Up` `0x0800`, `Down` `0x0400`, `Left` `0x0200`,
`Right` `0x0100`, `A` `0x0080`, `X` `0x0040`, `L` `0x0020`, `R` `0x0010`).

```text
step 1 p1=B+Right
step 10 p1=0x8000 p2=A
step 1 p1=0
```

While a movie is playing, `step` advances the movie and ignores `p1` / `p2`. It stops
at the movie's last frame instead of running on with live buttons.

### Memory

`ram wram <offset> <len>` and `ram sram <offset> <len>` return lowercase hex, two
digits per byte, with no spaces. Offsets and lengths are decimal, or hex with `0x`.
WRAM is the whole work RAM the core exposes (128 KiB). SRAM is the cartridge battery
RAM, when the game has any.

The bridge does not write memory.

### Picture

`shot <path>` writes a PNG of the emulator's own picture: the pixels the core
produced for the frame the machine is already on. It is not a capture of the game
window. There is no border, no scaling, no shader and no text drawn over the
picture. `width` and `height` are that picture's own size.

The path is the rest of the line, so it may contain spaces. It is relative to the
bridge folder. The command does not run any frames. The machine and the work-RAM
hash are unchanged. It is refused in race mode, like every other command.

```text
OK shot path/to/my shot.png frame=120 width=256 height=224
```

`frame` is the frame already showing. The command does not advance it.

### Snapshots

`save`, `load` and `free` use an in-memory snapshot of the running machine. An id
such as `0` or `3` is a slot; any other id (`door`, `attempt-2`) is a name. They are
the same kind of snapshot. They are not the F1-F10 save-state files, and they are
forgotten when 16bit Forge exits.

`load` puts the machine back, including the frame count. It is refused in race mode,
as every other bridge command is.

### Movies

`record <path>` starts a `.bfm` from power-on (the game restarts, battery RAM is left
alone). `record_state <path>` starts from the current moment. `stop` writes the file.

`play <path>` starts playback and leaves the game paused on the first frame. Use
`step` to move, or:

```text
play hash 0123456789abcdef0123456789abcdef01234567 path/to/run.bfm
```

That plays the movie to its last frame on the emulation thread and compares SHA-1 of
WRAM with the hex you gave.

```text
OK match frame=1234 lag=10 movie=end wram_hash=0123456789abcdef0123456789abcdef01234567
ERR mismatch frame=1234 lag=10 movie=end wram_hash=<actual> expected=<what you sent>
```

`wram_hash` alone hashes WRAM at the current frame, without playing a movie. Hash the
frame you care about after you have stepped to it. For a movie, hash once `movie=end`
and before another `step`, or use `play hash`.

## Example

Python's standard library is enough. The program below expects 16bit Forge to be
running with `--bridge-port 45454` and a ROM already loaded. It reads the session
token from `16bitForge.bridge-token` next to the program (or paste the token from
the UI). Paths are relative to the bridge folder.

```python
import socket
from pathlib import Path


def command(sock, line):
    sock.sendall((line + "\n").encode("utf-8"))
    data = b""
    while b"\n" not in data:
        chunk = sock.recv(4096)
        if not chunk:
            raise ConnectionError("bridge closed")
        data += chunk
    return data.split(b"\n", 1)[0].decode("utf-8")


def main():
    token = Path("16bitForge.bridge-token").read_text(encoding="utf-8").strip()
    with socket.create_connection(("127.0.0.1", 45454)) as sock:
        print(command(sock, "auth " + token))
        print(command(sock, "hello"))
        print(command(sock, "power"))
        print(command(sock, "step 60 p1=Right"))
        print(command(sock, "wram_hash"))
        print(command(sock, "save practice"))
        print(command(sock, "quit"))


if __name__ == "__main__":
    main()
```

The client that plays a game lives in its own project. This snippet is only to show
the bytes on the wire.
