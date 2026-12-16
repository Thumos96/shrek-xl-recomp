#!/bin/sh
# Configure and build the desktop executable (SDL2 window, OpenGL renderer, audio,
# controllers) into build/ on Linux; build-desktop.cmd is the Windows one. Needs CMake,
# Ninja, Python 3, a C/C++ compiler (Clang preferred), pkg-config and the SDL2 and OpenGL
# development files; see README.md. Uses half the CPU's cores and not the first one
# (build_cores.py); --jobs N for another number.
set -e
cd "$(dirname "$0")"

missing=""
for tool in cmake ninja python3 pkg-config; do
    command -v "$tool" >/dev/null 2>&1 || missing="$missing $tool"
done
pkg-config --exists sdl2 2>/dev/null || missing="$missing SDL2(dev)"
if [ -n "$missing" ]; then
    echo "Missing:$missing" >&2
    echo "On Debian/Ubuntu: sudo apt install cmake ninja-build clang python3 pkg-config libsdl2-dev libgl-dev" >&2
    exit 1
fi

# Clang where installed: the generated C is large, and Clang builds it faster and in less
# memory than GCC. CC/CXX set by the caller win.
if [ -z "$CC" ] && command -v clang >/dev/null 2>&1 && command -v clang++ >/dev/null 2>&1; then
    export CC=clang CXX=clang++
fi

python3 build_cores.py "$@" -- cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DGCN_OPENXR=OFF -DGAME_ISO=rom/game.iso
python3 build_cores.py "$@" -- cmake --build build --target shrekxl
