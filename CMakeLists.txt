cmake_minimum_required(VERSION 3.20)
project(shrekxl C CXX)

# The shared recompiler, runtime and frontends; everything game-specific is below and in
# analysis/, recomp/ and src/.
add_subdirectory(gcn-recomp)

gcn_add_game(
  NAME     shrekxl
  TITLE    "Shrek Extra Large"
  LABEL    "Shrek XL Recomp"
  DISC_ID  GS9E6S
  DOL_SHA1 ee002e65d380f4ecfc9e1494487ec44f819ebec1
  SYMBOLS  ${CMAKE_SOURCE_DIR}/analysis/symbols.txt
  TABLES   ${CMAKE_SOURCE_DIR}/recomp
  # The shader keys play-throughs use, with the draw states each is drawn in, built and
  # warmed before a first start (see docs/dev/progress.md, "Shader keys shipped").
  SHADER_KEYS ${CMAKE_SOURCE_DIR}/recomp/shader_keys.bin
  FPS      60  # not yet measured; only the benchmark's percentage uses it
  SOURCES  ${CMAKE_SOURCE_DIR}/src/eh_sjlj.cpp   # C++ exceptions; see analysis/gen_sjlj.py
           ${CMAKE_SOURCE_DIR}/src/restart.cpp   # a restart keeps main RAM
           ${CMAKE_SOURCE_DIR}/src/options.cpp   # this game's switches in the options menu
           ${CMAKE_SOURCE_DIR}/src/widescreen.cpp   # widescreen from the game's camera
           ${CMAKE_SOURCE_DIR}/src/framerate.cpp   # per-frame steps at a raised refresh rate
           ${CMAKE_SOURCE_DIR}/src/physics_steps.cpp   # physics passes of the console's length
)
