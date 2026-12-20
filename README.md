# FrameTee-BR

A TAS editor for Bike Race by spooklol, built on [FrameTee](https://github.com/Teero888/frametee) by Teero888.

It's based on the Android version of Bike Race and supports all main and modded bikes and levels.

It also supports UCLs (user created levels): every UCL map on the breaddev server can be opened in FrameTee and ridden with all bikes, including almost all bikes from modded versions of the game added with apks.

For a full overview, look at the original repo.

> **Note:** This project is a work in progress.

## Getting started

1. Get the Bike Race APK (**8.32.0 or newer**) from your own phone (the start screen explains how, with an APK
   extractor app or `adb`). FrameTee-BR ships no game files: it reads the levels, bikes and art from
   your copy of the game.
2. Start FrameTee-BR, pick Bike Race, and drop the APK onto the window (or click **Choose APK...**).
   The import takes a few seconds.
3. Pick a level from the **Tracks** tab, or a user created level from the **UCLs** tab.

Bikes from other versions of the game and from mods can be added afterwards with **Add bikes from
APK...**; they go at the end of the bike list.

## Using it

Each track's inputs are throttle, brake and tilt, one set per tick at 60 ticks per second, the game's
own frame rate. Record them live or edit them on the timeline.

| Key | Input |
|-----|-------|
| D | throttle (held) |
| A | brake (held) |
| K / L | tilt left / right by 30° (holds until the next press) |
| `;` / `'` | tilt left / right by 5° |
| mouse left / right | while recording: tilt left / right, by how far the mouse moves (about 1.4° per 100 px, full tilt at about 2100 px) |
| Mouse X2 (forward side button) | savestate: remember where the playhead is |
| Mouse X1 (back side button) | load savestate: jump back there; while recording, clear the track after it and keep recording |

Tilt is the phone's angle in degrees, `+` to the left (front wheel up); the game's tilt stops at ±30°.

- **Savestate** / **Load savestate** (the mouse's side buttons, rebindable in Controls under
  Recording): save a spot, and while recording load it to retry from there. Loading while recording
  jumps back to the spot and clears the track's inputs after it, so the timeline ahead is empty;
  outside recording it only jumps there. A green flag on the timeline's ruler marks the spot, and a small green square on the track marks where the bike was.
- **Bike Race Player** panel: the selected track's bike. Click a bike in the list to start the track
  on it.
- **Render** settings: the bike, background and track art, the hitboxes, and a tilt indicator, each
  on or off.
- **File > Save As** names a project after the level, the time and the bike
  (`Desert 1 1 - 6.850s - Regular Bike`), so saved runs sort themselves.
- **Bike Race > Export TAS playback (.brtas)...** writes a run's inputs, tick by tick, for playing it
  back in the game.
- **UCLs** tab: featured levels from the level server, or open any level by its 6-character share
  code. Downloaded levels still open offline.

## Building

Clone the repository with its submodules:

```bash
git clone --recursive https://github.com/spooklol/br-frametee.git
cd br-frametee
```

Configure and build with CMake:

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release -j
```

FrameTee-BR requires CMake, a C/C++ compiler, Vulkan development libraries, `glslangValidator`, and libcurl (for downloading UCLs).

On Linux, the bundled GLFW builds with both native Wayland and X11 support. Install the Wayland and xkbcommon development packages (`libwayland-dev` and `libxkbcommon-dev` on Debian/Ubuntu).

Windows and Linux are currently supported. On Windows, build with MinGW (MSVC is not supported).

## Credits

FrameTee-BR is a fork of [FrameTee](https://github.com/Teero888/frametee) by Teero888. The core editor is their work; this fork adds Bike Race support. Other game modules from the original project have been removed.

The Bike Race implementation was made by spooklol.

Bike Race is a game by Top Free Games. This project is not affiliated with or endorsed by them.

## License

Licensed under the [AGPL-3.0](LICENSE)
