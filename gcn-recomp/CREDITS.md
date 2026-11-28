# Credits

## Authors

- **Ethan Nicholas**: original author of this toolkit (see `LICENSE`).
- **Thumos96**: later changes in this checkout.

Development was assisted by Anthropic's Claude, which co-authored many of the commits.

## Third-party code

None of it is copied into this repository except glad's generated loader. The rest is
downloaded by CMake at configure time, pinned to a version and checked against a SHA-256.

| Component | Version | How it arrives | License |
|---|---|---|---|
| [SDL2](https://github.com/libsdl-org/SDL) | 2.30.9 | `file(DOWNLOAD)` on Windows, built once into `%LOCALAPPDATA%\gcn-recomp`; pkg-config elsewhere | zlib |
| [Dear ImGui](https://github.com/ocornut/imgui) (Omar Cornut) | 1.91.9 | FetchContent | MIT |
| [Zstandard](https://github.com/facebook/zstd) (Meta Platforms), the decoder only | 1.5.6 | FetchContent | BSD-3-Clause |
| [glad](https://github.com/Dav1dde/glad) (David Herberth), generated loader | 2.0.8 | vendored: `runtime/gx/glad/`, `runtime/gx/glad_es/` | (WTFPL or CC0-1.0) and Apache-2.0 |
| `KHR/khrplatform.h` (The Khronos Group) | | vendored with glad | MIT-style, in the file's header |
| [OpenXR SDK](https://github.com/KhronosGroup/OpenXR-SDK): headers and the desktop loader | 1.1.63 | FetchContent, only with `GCN_OPENXR` | Apache-2.0 |
| [OpenXR loader for Android](https://central.sonatype.com/artifact/org.khronos.openxr/openxr_loader_for_android) (Khronos) | 1.1.63 | FetchContent (the AAR), only for an Android build | Apache-2.0 |

### License texts

Each component's own license, verbatim, is in [`LICENSES/`](LICENSES/):

| File | Covers |
|---|---|
| `Apache-2.0.txt` | glad's generated loader (with the Khronos registry it is generated from), the OpenXR SDK and the Android OpenXR loader |
| `CC0-1.0.txt` | glad's generated loader (licensed "WTFPL or CC0-1.0", here taken under CC0-1.0) |
| `SDL2-zlib.txt` | SDL2, as SDL 2.30.9 ships it (Sam Lantinga) |
| `imgui-MIT.txt` | Dear ImGui, as v1.91.9 ships it (Omar Cornut) |
| `zstd-BSD.txt` | Zstandard, as v1.5.6 ships it (its BSD license; zstd is dual-licensed BSD or GPLv2, here taken under BSD) |

`khrplatform.h` keeps its license in its own header. glad's generated files name no NOTICE
file. The downloaded archives also carry their own license files.

## Written from published work

- **XXH64** (`runtime/gx/texpack.cpp`): from the xxHash specification by Yann Collet,
  <https://github.com/Cyan4973/xxHash/blob/dev/doc/xxhash_spec.md>.
- **Pro Logic II style surround decoder** (`runtime/audio.cpp`): from K. Gundry, "A New
  Active Matrix Decoder for Surround Sound", AES 19th International Conference, 2001.
- **Inflate** (`runtime/gx/png_codec.cpp`): RFC 1951 (DEFLATE), RFC 1950 (zlib) and the PNG
  specification; its canonical-Huffman decoder follows Mark Adler's `puff.c` from the zlib
  distribution (`contrib/puff`, zlib license). A verbatim copy of `puff.c`'s notice is not
  in `LICENSES/` yet.
- **RVZ/WIA** (`recomp/rvz.py`, `runtime/hw/rvz.cpp`): from the format's published description in Dolphin's
  documentation (`docs/WiaAndRvz.md` in Dolphin's repository).

## Behaviour references

Consulted to learn how the hardware behaves; no code from them is in this repository.

- [Dolphin](https://dolphin-emu.org/) (GPL-2.0-or-later): compared against while running,
  and read as a description of the hardware: GX, the command processor, the DSP and AX,
  texture-pack names, its 5.1 output. Where the code says "as Dolphin does", it means the
  behaviour.
- [decomp-toolkit](https://github.com/encounter/decomp-toolkit) (Luke Street): the
  `symbols.txt` format that `recomp/` reads. `tools/fetch_dtk.sh` downloads the tool for a
  game project that uses it; it is not part of this repository.

## Tools

- A C++20 compiler: MSVC (Visual Studio Build Tools) on Windows, Clang on macOS, the NDK's
  Clang for Android
- CMake and Ninja
- Python 3, standard library only (`zstandard` optional, for an RVZ before Python 3.14)
- ffmpeg, run as a separate program by `--record` and for testing; not linked
