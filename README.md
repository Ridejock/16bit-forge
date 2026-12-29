# 16bit-forge 

*Forged for the 16-bit era.*

16bit Forge is a Super Nintendo / Super Famicom (SNES) emulator written in C++20, with a Dear
ImGui frontend on SDL3.
It aims for accuracy first: the CPU, PPU and APU are cycle-based, and the enhancement chips
are emulated at the instruction level rather than with game-specific hacks.

> **No games are included.** You need your own legally dumped ROMs (and, for a few
> enhancement chips, firmware dumps). See [Games and firmware](#games-and-firmware).

## Features

- **CPU** - 65C816 with cycle timing, DMA/HDMA, IRQ/NMI timing, the multiply/divide unit.
- **PPU** - all background modes including Mode 7, windows, colour math, hi-res and
  interlace, mid-scanline register effects, offset-per-tile.
- **APU** - SPC700 and S-DSP: BRR decoding, Gaussian interpolation, ADSR/GAIN envelopes,
  noise, pitch modulation, echo with the 8-tap FIR filter.
- **Enhancement chips** - see the table below.
- **MSU-1** - streamed data and CD-quality audio tracks for ROM hacks and homebrew.
- **Frontend**
  - ROM library (a `roms/` folder next to the program) and recent files
  - 10 save state slots with thumbnails (Shift+F1-F10 to save, F1-F10 to load), with a
    short on-screen message in the game window (View > On-screen messages turns it off)
  - rewind and fast-forward (hold or toggle), frame advance, and a timeline of rewind
    snapshots (click one to play from there, right-click to save that moment to a slot)
  - battery saves and real-time-clock saves, written automatically
  - cheats: Game Genie, Pro Action Replay and raw address codes
  - memory watch and RAM search (M, or Debug > Memory watch / RAM search). Watches are saved
    per game. Freeze holds a value until you close the game, and the Cheat button makes a
    normal code (an SRAM watch can't). Each watch has a permanent id and is read once a frame
  - run timer and splits (Speedrun > Run timer). Game time counts emulated frames beside real
    time, with personal-best deltas, a sum of best, and attempt counts. A new personal best
    asks before it is saved. Auto-splits come from memory watches. Rewinding past a split
    undoes it. Splits import and export as LiveSplit `.lss` files, and the overlay can sit in
    any corner of the game picture. A cheat, freeze, or memory edit marks the run "modified".
    Timing is NTSC. Keypad 1/8/2/3/5 are split, undo, skip, reset, and pause
  - race mode (Speedrun > Race mode, or F12) for leaderboard runs. Turning it on asks first,
    then restarts the game from power-on. Until it is off, cheats, memory freezes and edits,
    rewind, the timeline, save states, fast-forward, frame advance, timer pause, and the
    automation bridge are off.
    A run started and finished in race mode, with none of those used, is marked "race
    verified" in the timer and the overlay. Verified attempts are listed in a `.race` file
    beside the `.lss`, which stays a plain LiveSplit file. Each verified finish also writes
    `<splits>.attempt-<n>.verified.json` with the ROM's CRC32 and SHA-1, the emulator version,
    the timing, and the final and split times, for a leaderboard submission
  - input movies (Movie menu): record every frame's controller input, resets and power
    cycles from power-on (or from the current state) into a small `.bfm` file, and play it
    back frame for frame. Playback ignores your input and shows PLAY in the status bar and
    the game window (REC while recording). Loading a state, or rewinding, while recording
    cuts the movie there and counts a rerecord; with Movie > Read-only on, loading a state
    during playback only seeks. A movie recorded in race mode from power-on through a race
    verified run is saved as `movies/<game>/attempt-<n>.bfm`, and its SHA-1 goes into the
    verification `.json`. A replayed run shows REPLAY, is never race verified, and stays out
    of the splits: no attempt count, history, PB or golds. Every movie starts with a blank
    battery save, and the game's `.srm` / `.rtc` are left alone until it is loaded again.
    A recording is saved to `<movie>.bfm.part` about every second (`[movie] flush_frames`),
    so a crash loses at most that much: 16bit Forge offers to recover it or discard it on the
    next start (movies under `movies/`) or when you record to or play that movie. Stop writes
    the `.bfm` whole.
    Playing a movie made with another ROM or another emulator version asks first.
    Playback can also check a SHA-1 of WRAM at the last frame (see the automation bridge):
    the same emulator version, ROM and movie produce the same digest. That is a replay
    check, not a claim about how the console behaves.
  - GPU renderer (Vulkan / Direct3D 12 / Metal through SDL_GPU) with filter shaders:
    nearest, sharp-bilinear, xBR, ScaleFX, CRT scanlines, CRT-Lottes (optional curvature),
    NTSC composite and S-Video signal simulation into a CRT (presets in `shaders/presets.ini`);
    an SDL_Renderer fallback for older systems
  - integer scaling, 8:7 aspect, fullscreen game window
  - audio sync or video sync, volume and MSU-1 volume, WAV recording
  - gameplay recording (Video > Record gameplay): every emulated frame as a PNG, plus
    that frame's audio, in `recordings/<game>_<YYYYMMDD_HHMMSS>/` next to the program.
    The folder holds `frame_000001.png` …, `audio.wav` and `info.txt` with a ready-made
    ffmpeg command for an MP4. Pictures are the core image before filters, at the game's
    own picture size, scaled 2x with nearest-neighbour (Video > Recording scale can pick
    1x: 2x files are large, about 1-3 GB per minute). If the game later switches hi-res
    or interlace on, the recording grows to that larger size and earlier frames are
    padded so every PNG in the folder stays the same size. Fast-forward still records every
    frame at normal playback speed; pause records nothing; rewind is skipped. ffmpeg is
    not required to record
  - input display (View > Input display): the buttons the game received this frame,
    one row per pad (including multitap pads 1-5) plus mouse and Super Scope when those
    are plugged in. Off by default in the window; burned into recordings unless
    Video > Burn input display into recordings is turned off. Place it in any corner
    (default: opposite the timer overlay)
  - log panel with per-component trace channels
  - automation bridge (off unless you ask): `--bridge-port N` or `[bridge] port=` in the
    settings file listens on `127.0.0.1` only. The first command must be `auth` with the
    session token (status bar, Emulation > Copy bridge token, or `16bitForge.bridge-token`
    next to the settings file). Another program can pause, step frames with a held
    controller, read WRAM or SRAM, keep in-memory snapshots, hash WRAM, and record or play
    a `.bfm` inside the bridge folder. Race mode closes it. See
    [docs/automation-bridge.md](docs/automation-bridge.md)
- **Controllers** - keyboard and gamepads (hotplug, press-to-bind), Multitap (up to 5
  players), Mouse and Super Scope.

### Supported enhancement chips

| Chip | Example games | Status | Needs firmware |
|---|---|---|---|
| Super FX (GSU-1 / GSU-2) | Star Fox, Yoshi's Island, Doom | Emulated | No |
| SA-1 | Super Mario RPG, Kirby Super Star | Emulated | No |
| Cx4 | Mega Man X2, X3 | Emulated | No (optional `cx4.data.rom`) |
| S-DD1 | Star Ocean, Street Fighter Alpha 2 | Emulated | No |
| SPC7110 (+ RTC-4513) | Far East of Eden Zero, Momotarou Dentetsu Happy | Emulated | No |
| OBC1 | Metal Combat | Emulated | No |
| DSP-1 / 1B / 2 / 3 / 4 | Pilotwings, Super Mario Kart | Emulated | Yes |
| ST010 / ST011 | F1 ROC II, Hayazashi Nidan Morita Shogi | Emulated | Yes |
| ST018, S-RTC, Super Game Boy | | Detected only (runs as plain ROM) | |

The game names are only there to say which chip is which; none of them come with the
emulator.

## Games and firmware

- **Bring your own legally dumped ROMs.** No game ROMs or chip firmware files are included in
  this repository or in the release downloads, and please don't open issues or pull
  requests that link to them.
- Put games (`.sfc` / `.smc`) in a `roms/` folder next to the program, or open them from
  **File > Open ROM**.
- **Firmware**: the DSP-n and ST010/ST011 chips have a program ROM inside the chip. Games
  that use them need a dump of that firmware in a `firmware/` folder next to the program
  (`dsp1.rom`, `dsp1b.rom`, ... `st011.rom`; see `firmware/README.txt` in the release). The
  Cx4 math tables are generated by the emulator, so no file is needed for it.
- The sound chip's 64-byte boot ROM (IPL) is built in, as in other SNES emulators; see
  THIRD_PARTY_NOTICES.md.
- Saves go next to the program: `saves/` (battery RAM, `.srm`, and clock, `.rtc`),
  `states/` (save states, `.sst`), `cheats/` (`.cht`), `watches/` (`.wch`), `splits/` (`.lss`, with
  `.autosplit`, `.race` and verification `.json` files beside them),   `movies/` (`.bfm`; a
  state saved during a movie gets a small `.bfs` beside its `.sst` naming the movie and its
  frame), `recordings/` (gameplay captures: a folder per recording with PNG frames,
  `audio.wav` and `info.txt`), `logs/`. Settings are in
  `16bitForge.ini`; a `snes_emulator.ini` from before the rename is read once if there is no
  `16bitForge.ini` yet.

## Controls

Default keyboard layout (change it under **Emulation > Controls**; gamepads work out of the
box):

| SNES | Keyboard | Gamepad |
|---|---|---|
| D-pad | Arrow keys | D-pad / left stick |
| B / A / Y / X | Z / X / A / S | South / East / West / North |
| L / R | Q / W | Shoulder buttons |
| Start / Select | Enter / Right Shift | Start / Back |

| Action | Key | Gamepad |
|---|---|---|
| Rewind (hold) | Backspace | Left trigger |
| Fast-forward (hold) | Tab | Right trigger |
| Fast-forward toggle | ` (backtick) | Right stick click |
| Pause / run | Space | |
| Memory watch / RAM search | M | |
| Timer: split / undo / skip / reset / pause | Keypad 1 / 8 / 2 / 3 / 5 | |
| Race mode on / off (asks first) | F12 | |
| Timeline | click a thumbnail; right-click saves that moment to a slot | |
| Save state 1-10 | Shift+F1 ... Shift+F10 | |
| Load state 1-10 | F1 ... F10 | |
| Fullscreen | F11 (Esc leaves) | |

Command line: `16bitForge [rom.sfc] [--renderer gpu|sdl] [--filter <preset>]
[--screenshot out.bmp] [--exit-after-frames N] [--record-audio out.wav]
[--bridge-port N]`. `N` is a port on this computer only (`127.0.0.1`); `0` leaves the
bridge off. A port in the settings file (`[bridge] port=`) does the same when the flag
is not given. `[bridge] folder=` is where movie and screenshot paths land;
`[bridge] token=` pins the session token (empty: a new token each start).

## Building

You need CMake 3.24+, a C++20 compiler and Git. SDL3 and Dear ImGui are downloaded by CMake.

Filter shaders are compiled at build time with
[SDL_shadercross](https://github.com/libsdl-org/SDL_shadercross). By default CMake builds it
once per machine into a cache folder (this includes DirectXShaderCompiler and takes a while
the first time). To use a shadercross you already have, pass
`-DEMERALD_SHADERCROSS_EXECUTABLE=/path/to/shadercross`.

### Windows (Visual Studio 2022, MSVC)

```powershell
cmake -S . -B build -A x64
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
build\Release\16bitForge.exe
```

Tip: if the shadercross build fails on long paths, set the `EMERALD_CACHE_DIR` environment
variable to a short folder such as `C:\emc`.

To make the release zip (`16bitForge-<version>-windows-x64.zip`): `tools\package_windows.ps1`
(or `cd build; cpack -C Release`).

### Linux

```sh
# Debian/Ubuntu packages for SDL3's video/audio backends:
sudo apt install build-essential cmake ninja-build git clang python3 \
  libx11-dev libxext-dev libxrandr-dev libxcursor-dev libxi-dev libxss-dev libxtst-dev \
  libxkbcommon-dev libwayland-dev wayland-protocols libdecor-0-dev libegl-dev libgl-dev \
  libasound2-dev libpulse-dev libpipewire-0.3-dev libdbus-1-dev libudev-dev
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
./build/16bitForge
```

With GCC 14 or newer, install Clang too: the shadercross tool is then built with Clang
(GCC 14 miscompiles DirectXShaderCompiler).

### Tests

`ctest` runs eighteen suites (CPU, PPU, APU, save states, enhancement chips, audio sync, input,
filter presets, memory watches, the run timer, race mode, input movies, frame pacing, threading,
the automation bridge, gameplay recording and the input display). They need no ROM files: they use hand-written instruction tests and
a small test ROM generated in code. To also run free test ROMs (for example PeterLemon's or
gilyon's SNES test suites), point `BITFORGE_TEST_ROMS_DIR` (CMake option or environment variable)
at a folder of `.sfc` / `.spc` files, or pass ROM paths on a suite's command line.

## Credits

This emulator was written from public hardware documentation. Thanks to the people who
researched the SNES and wrote it down:

- Martin Korth - [fullsnes](https://problemkaputt.de/fullsnes.htm) (the main reference for
  the coprocessors, the S-DSP and the timings)
- anomie - S-DSP, timing and register documents
- The [SNESdev wiki](https://snes.nesdev.org/) and its contributors
- Nintendo/NEC/Hitachi/Epson data sheets and manuals for the chips' instruction sets
- Hyllian - the xBR shader (MIT; see THIRD_PARTY_NOTICES.md)
- gilyon - [snes-tests](https://github.com/gilyon/snes-tests) (MIT), whose SPC700 vectors
  are used in the APU tests
- Peter Lemon (krom) - SNES test ROMs used during development (not included)
- The SDL and Dear ImGui projects

Logo and icons: project artwork by Ervin Ashley (`assets/`; the icon files are rebuilt with
`python tools/make_icons.py`, which needs Pillow).

## License

MIT - see [LICENSE](LICENSE). Third-party components and their licenses are listed in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

"Super Nintendo", "Super Famicom", "SNES" and the game titles above are trademarks of their
owners. This project is not affiliated with or endorsed by Nintendo.
