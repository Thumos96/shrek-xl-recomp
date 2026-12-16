# shrek-xl-recomp

A static recompilation of the GameCube game *Shrek Extra Large* to native code, built on
[gcn-recomp](gcn-recomp/). This repository holds what is specific to this game (its
steering tables, its function layout, its hook sources and its notes) and, in
`gcn-recomp/`, the version of gcn-recomp it builds with. That version has changes made for
this game that the [upstream repository](https://github.com/ethannicholas/gcn-recomp)
doesn't have. It contains no game code or data.

## Features

The game runs as a native program for Windows and Linux. No emulator is needed. Press **F1**
at any time for the options menu. On first boot it offers two presets:
- **Original Game:** as on the console.
- **Modern PC:** up to 144 FPS, 16:9, 3x resolution, anti-aliasing and per-pixel lighting.

**Display**
- Windowed, borderless fullscreen or fullscreen.
- Internal resolution from native 640x480 up to 6x (3840x2880).
- Widescreen at 16:9, 16:10 or 21:9, or the original 4:3, or 4:3 stretched. The HUD stays
  4:3 in the middle, and movies stay 4:3.
- V-Sync on or off, and an optional FPS counter.

**Graphics**
- FXAA, and MSAA at 2x, 4x or 8x.
- Anisotropic filtering up to 16x.
- Per-pixel lighting, or flat lighting.
- Shadows and the sun's highlights can each be turned off.
- Shader compilation can use a universal shader while the real ones compile, so there's no
  stutter. Shaders can also be compiled before the game starts.
- Texture packs: dump the game's textures as PNG files, and load replacements in PNG or DDS.

**Frame rate and timing**
- Refresh rate from 60 up to 360 Hz, or unlimited.
- The game's frame-counted timing is corrected above 60 FPS, so it plays at the same speed
  as the original.
- **Physics at 60 FPS steps** keeps the physics at its original step at any frame rate.
  **Smooth physics motion** shows what it moves smoothly in between.
- **Input buffering** keeps jumps, bellyflops and wall jumps as reliable as at 60 FPS. A
  quick press around a landing or at the top of a jump isn't lost.
- An emulated CPU overclock can remove the slowdown where the original drops frames.
- At 60 FPS these corrections change nothing, and the game plays as on the console.

**Sound**
- The console's audio, mixed natively.
- Optional Dolby Pro Logic II decoding to 5.1 surround.

**Controls**
- Keyboard and controller, both fully rebindable from the Controls tab.
- Adjustable stick deadzones and trigger click point.
- Controller rumble.

**Debug**
- Optional input logs, for replaying a session exactly in a bug report. They're off by
  default. **F9** marks a moment in the log.
- Optional saved logs (**Debug > Save logs**), for reporting a crash or a problem. Each launch
  writes a text file to the `logs` folder next to the game. It holds the graphics card and
  driver, the CPU and Windows version, the settings, what the game printed while it ran and,
  if it crashed, where and how. The newest 20 are kept.

**Disc images**
- Plain `.iso` and `.ciso` images, and Dolphin's `.rvz` and `.wia` images.

## Installation

The game is built on your own PC from an image of your own disc. No disc image is
included, and nothing here downloads one. The recompiler, [gcn-recomp](gcn-recomp/), is
included in this repository as files, so there is no submodule to fetch.

### 1. Install the tools

**Windows**
- [Visual Studio Build Tools](https://visualstudio.microsoft.com/downloads/) (or Visual
  Studio itself) with the **Desktop development with C++** workload. That includes CMake and
  Ninja. It was built with Visual Studio 2026 (version 18). The build script finds whichever
  version is installed.
- [Python 3](https://www.python.org/downloads/). Tick "Add python.exe to PATH" in the
  installer.
- Optional: [Git](https://git-scm.com/downloads), to clone the repository.

**Linux** (Debian or Ubuntu; other distributions have the same packages under their own
names)

```sh
sudo apt install git cmake ninja-build clang python3 pkg-config libsdl2-dev libgl-dev
```

### 2. Get the source

Clone the repository:

```sh
git clone https://github.com/Thumos96/shrek-xl-recomp.git
cd shrek-xl-recomp
```

Or, without Git, click **Code > Download ZIP** on the repository's page and extract it.

### 3. Add your disc image

Dump your own disc, for example with CleanRip on a Wii. Put the image in the `rom` folder,
ideally as `game.iso`. Any name with the extension `.iso`, `.ciso`, `.rvz` or `.wia` also
works.
- An `.rvz` compressed with Zstandard, Dolphin's default, needs Python 3.14 or newer, or
  the `zstandard` package (`pip install zstandard`).
- A `.gcz` isn't read. Convert it to `.iso` in Dolphin: right-click the game, then
  **Convert File**.

The build checks the disc's ID and the SHA-1 of its `main.dol`, so only the right disc is
accepted.

### 4. Build

- **Windows:** double-click `build-desktop.cmd`, or run it from a command prompt in the
  folder.
- **Linux:** run `sh build-desktop.sh` in the folder.

The first build needs an internet connection: it downloads Dear ImGui, Zstandard and, on
Windows, SDL2 from their official releases. It takes several minutes. Later builds are much
faster.

The build uses half of your processor's cores and stays off the first one, so the PC stays
usable meanwhile. To run 8 compilers at once instead, add `--jobs 8` to the command.

### 5. Play

Double-click `shrekxl.exe` in the `build` folder. On Linux, run `cd build && ./shrekxl`. On
first boot it asks for the disc image, checks it, and offers the two presets. Press **F1**
at any time for the options.

The game keeps its files in the folder it is started from, which is `build` when started as
above:
- `settings.ini`, your options;
- `controls.txt`, your controls;
- `saves/`, the memory card.

**Updating:** run `git pull` in the repository's folder, then run the build script again.
Your settings and saves stay where they are. If you downloaded a ZIP instead:
1. Extract the new one.
2. Copy your disc image into its `rom` folder, and build.
3. Copy `settings.ini`, `controls.txt` and `saves` from the old `build` folder into the new
   one.

`docs/dev/progress.md` has the development notes: how each part of the game was brought up,
and what each fix in `recomp/` is for.

**Do not distribute a build.** Static recompilation compiles the game's own code into
`shrekxl.exe`, so the executable is derived from the disc. `build\` also holds the
extracted `main.dol`, the generated C and whatever a run dumps. Share this repository,
never a build folder or an executable.

## Legal

This is an unofficial fan project. It is not affiliated with, endorsed or sponsored by
Nintendo, DreamWorks Animation, or the game's developer or publisher. *Shrek* and the
game's title are trademarks of their respective owners, as are GameCube and Nintendo. You
must own a copy of the game to use this project.

## Credits

- **Thumos96**: this project.
- **Ethan Nicholas**: author of [gcn-recomp](https://github.com/ethannicholas/gcn-recomp),
  the recompiler and runtime this builds on, under the MIT license; a copy of its license
  is in [LICENSES/gcn-recomp-LICENSE.txt](LICENSES/gcn-recomp-LICENSE.txt). Its
  third-party code, the published work it was written from and its references are in
  [gcn-recomp/CREDITS.md](gcn-recomp/CREDITS.md).
- Development was assisted by Anthropic's Claude, which co-authored the commits.

## Licenses

This project's own code (the steering tables, the analysis scripts, the hooks in `src/`,
the build scripts and the notes) is under the MIT license: see [LICENSE](LICENSE).
gcn-recomp is under the MIT license by Ethan Nicholas, a copy in
[LICENSES/gcn-recomp-LICENSE.txt](LICENSES/gcn-recomp-LICENSE.txt), and the third-party
parts are under their own licenses, listed below.

**These licenses cover this project's own code only, never the game.** The game, its code
and its data belong to their owners and are not licensed here. A build made from the disc
contains the game's code, so it must not be distributed under any of these licenses or at
all.

The built game includes code under these licenses, each one's text verbatim in
[`LICENSES/`](LICENSES/):

| Component | License | Text |
|---|---|---|
| gcn-recomp (Ethan Nicholas) | MIT | `gcn-recomp-LICENSE.txt` |
| SDL2 2.30.9 (Sam Lantinga) | zlib | `SDL2-zlib.txt` |
| Dear ImGui 1.91.9 (Omar Cornut) | MIT | `imgui-MIT.txt` |
| glad 2.0.8, generated loader | (WTFPL or CC0-1.0) and Apache-2.0 | `CC0-1.0.txt`, `Apache-2.0.txt` |
| `khrplatform.h` (The Khronos Group) | MIT-style | in the file's header, in `gcn-recomp/runtime/gx/glad/` |
| OpenXR loader, only in a `GCN_OPENXR` build | Apache-2.0 | `Apache-2.0.txt` |
| Zstandard 1.5.6 (Meta Platforms), the decoder, for `.rvz` images | BSD-3-Clause (zstd is dual-licensed BSD or GPLv2; taken under BSD) | `zstd-BSD.txt` |

## Tools

Tools used by this project:

- MSVC, CMake and Ninja, from the Visual Studio Build Tools, to build.
- Python 3 (standard library) for the analysis scripts in `analysis/`:
  `find_functions.py` writes `analysis/symbols.txt`, `find_sdk.py` finds the SDK routines,
  `gen_sjlj.py` writes the exception patches.
- [decomp-toolkit](https://github.com/encounter/decomp-toolkit) (Luke Street) was tried
  for the symbols and failed on this DOL (`docs/dev/progress.md`); its config and
  `analysis/dtk_prep.py` are kept, but `symbols.txt` comes from our own finder.
- [Dolphin](https://dolphin-emu.org/), the user's own copy, kept outside git, to compare
  the recompilation's picture, sound and timing against. No Dolphin code is used.
- ffmpeg, for recordings when testing.
