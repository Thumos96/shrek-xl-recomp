# Bring-up progress

## The disc

- Disc ID `GS9E6S`; `main.dol` SHA-1 `ee002e65d380f4ecfc9e1494487ec44f819ebec1`.
- 39 files: no `.rel` modules, no symbol map. Single DOL, so no `RELS` and no `DOL_FIXUP`.
- Section layout is the usual one (`.init`, `.text`, three data sections, `.bss` with
  `.sdata`/`.sbss`/`.sdata2` inside its range).

## Symbols: our own finder, not dtk

dtk 1.9.1 (`gcn-recomp/tools/dtk.exe`) is not what produces `analysis/symbols.txt`:

- Its analysis first failed at three kinds of function end it cannot see.
  `analysis/dtk_prep.py` handles these by making an analysis-only copy of the DOL,
  driven by `analysis/dtk_patches.txt`. With that copy, the analysis succeeds
  (13,276 functions).
- It then crashes in the split step ("memory allocation of 103079215104 bytes failed").
  Split is the only step that writes `symbols.txt`. Turning off `detect_objects`,
  `detect_strings` and `fill_gaps` did not help.
- Releases 1.8.0, 1.6.2 and 1.4.1 fail earlier, at other boundaries.

`analysis/find_functions.py` writes `symbols.txt` instead:

- It finds 13,274 functions in about 10 s.
- It finds all 23 jump tables, which matches the 23 `lwzx`-loaded `bctr` dispatches in
  the code.
- Regenerate with:

```bash
python -I analysis/find_functions.py build/main.dol analysis/symbols.txt
```

The dtk config and prep script are kept in case a later dtk fixes the split crash.

## SDK routines (analysis/find_sdk.py)

| Address | Routine | Evidence |
|---|---|---|
| 8003E460 | OSSaveContext | stores r13-r31 as one block at 0x34 of the context, reads GQR1-7 |
| 8003E4E0 | OSLoadContext | loads r13-r31 as one block from 0x34, writes GQRs and SRR0/1, returns from interrupt |
| 8003EB80 | OSReport | varargs, 0x80 bytes, only call is `vprintf` (801A9D9C) |
| 8003EC00 | OSPanic | varargs, loads `" in "%s" on line %d."`, calls OSReport x3, then PPCHalt |
| 8003ED48 | __OSUnhandledException | same string, calls OSLoadContext, many OSReports |
| 80040324 | OSDisableInterrupts | 0x14 bytes, 308 callers |
| 8003B2C0 | PPCHalt | OSPanic's last call |
| 80044324 | SelectThread | the only function calling both save and load |
| 80044464 | idle spin | 3-instruction backward loop in SelectThread |

| 80041D60 | OSResetSystem | calls Reset; loops over the reset callbacks |
| 80041C40 | Reset | writes the PI reset register as (0xCC00:0x3000) + 0x24 |
| 80041D18 | __OSDoHotReset (probably) | 0x48 bytes; its callers are reached only from OSResetSystem, or are an interrupt handler |

The SDK prints no string that would name `OSResetSystem`, so `find_sdk.py` finds it
through the hardware `Reset` it calls. The routine at **8002CABC**, which writes the
register as `lis 0xCC00` + `0x3024` and then spins, is the game's own crash path and is
reached only by pointer.

## Game code that needs care

- **Exception handler at 8002D338**: hand-written. It saves r3/SRR0/SRR1 to low memory
  and `rfi`s to 8002D38C. Its `bl` to the next instruction is patched in
  `recomp/patches.txt`.
- **C++ exception throw at 80039FA0 (and probably a rethrow at 8003A320).** This is
  a setjmp/longjmp-style scheme:
  - It opens a 1848-byte frame and saves r14-r31, f14-f31, CR and LR.
  - It calls a hook held in the global at 0x8039D71C.
  - It walks a cleanup chain, calling each entry's destructor (function at +4,
    object at +8, `r4 = 2`).
  - It restores the catching frame's stack pointer (from +12 of the catch record) and
    jumps to the catch handler through the count register (from the record at 1620(frame)).
  - A `throw` never returns, so each call site ends its function with a call to 80039FA0:
    7 sites, plus 8 calls to 8003A320.
  - **Why it matters:** recompiled, each guest call is a C call and each `blr` a C
    return. A throw is a non-local jump, so the catch handler would run as a nested
    C call. When it returned, execution would continue after the `throw` as if it had
    returned normally. Also, `call_indirect` stops on a handler that is not a function
    start.
  - **Fix if it ever fires:** the runtime's existing `OSSaveContext` pattern. A host
    `setjmp` where the `try` registers its record, and a `longjmp` in an HLE of the
    throw. That is a generic "setjmp-like routine" mechanism for gcn-recomp, with this
    game's addresses in its tables. Exceptions look rare here (error paths), so first
    see whether normal play throws at all.

## First crash, and how it was found (2026-11-18)

**Symptom.** The benchmark died at 68 s of virtual time:
`MMU: access to 20000004 with no page table`. The game's main loop at 8000A5B4 had
`this` = 0 and junk in r24-r31.

**Cause.** The game resets the console about a minute into its attract loop, by
calling `OSResetSystem`. On hardware that never returns. Recompiled, the hardware
`Reset` "returned", and execution ran on with another frame's stack pointer and saved
registers.

**Fix.** List `OSResetSystem` in `recomp/hle.txt`. The runtime's replacement prints
`[reset] ...`. The desktop build restarts the game; the benchmark exits 0.

**Method: walking a corrupted return down to its source.** Use the trace build.
1. In `recomp/patches.txt`, replace each `bl`/`blrl` of a suspect function with: save
   r1 and r14-r31, make the same call, then report if any of them changed.
2. Each round recompiles one generated file and runs in under a minute.
3. The first function to return with r1 or a callee-saved register changed points one
   level down. Five rounds led from the main loop to `OSResetSystem`.
4. The helper code is not committed; it is easy to rewrite from this description.

## Build

- `build-bench.cmd` configures and builds `shrekxl_bench` into `build-bench/` from the
  VS 18 Build Tools environment (MSVC 14.51, with its own CMake and Ninja).
- `build-trace.cmd`: the same with `GCN_TRACE_CALLS=ON` into `build-trace/`, so fatal
  errors print the guest call stack (see gcn-recomp commit "fatal() prints the guest
  call stack"). `rebuild-trace.cmd` rebuilds it without reconfiguring.
- `build-desktop.cmd`: the SDL/OpenGL executable `shrekxl` into `build/`, OpenXR off.
- Every build script runs its steps through `build_cores.py` (`build_cores.cmd` finds a
  Python for it): half the CPU's cores, the last ones, so not core 0; `--jobs N` for
  another number. It limits by process affinity, not only by the number of compilers,
  since one `cl.exe` runs several threads (four kept nearly 7 cores busy). A full build
  took 211 s before that limit.
- `build/` also holds the analysis scratch: `main.dol`, `main_dtk.dol`, dtk logs.

## Status

- Benchmark: boot screens, the intro movie (CPU-decoded HVQM; no GX frames, audio at
  32 kHz) and the title/attract loop at 60 fps. Then the game resets itself at 68 s and
  the benchmark exits 0. No unimplemented instructions and no call_indirect failures so
  far.
- C++ exceptions: handled (see "C++ exceptions" below). Nothing up to the menus throws,
  so the path has not run yet.

## C++ exceptions (GCC SJLJ), 2026-11-18

- The game was built with a GCC-based compiler, almost certainly SN Systems ProDG; that
  also explains why dtk could not find `_rom_copy_info`. Its C++ exceptions use
  `__builtin_setjmp`/`__builtin_longjmp`:
  - A function with a try block or cleanups builds a record R on its frame and pushes it
    on the thread's chain. R holds R+0 previous, R+8 frame value, R+12 landing label,
    R+16 back chain and R+20 r1.
  - The throw (80039FA0) runs the cleanups, pops R and jumps to its label (the `bctr`
    at 8003A150).
- `analysis/find_functions.py` (`sjlj_labels`) finds the 61 label stores: a code address
  stored at off(base) next to a store of the stack pointer at off+8(base). It keeps those labels inside their
  functions; they were splitting 9 functions before.
- `analysis/gen_sjlj.py` writes the patch block in `recomp/patches.txt`. Each label store
  becomes the store plus a host setjmp keyed by R (`src/eh_sjlj.cpp`), which goes to the
  label on a longjmp. The throw's `bctr` becomes a longjmp to the popped record's setjmp.
  An unregistered record, or a landing that disagrees with the registered one, stops
  the run with a message.
- Run `python -I analysis/gen_sjlj.py build/main.dol recomp/patches.txt` again after the
  symbols change.

## New Game restarts the console, 2026-11-18

- To start a new game (and at the end of the attract loop) the game copies 376 bytes of
  state to 0x810FFE88 (800048B4) and calls `OSResetSystem(restart)`.
- At boot, 800047B4 asks `OSGetResetCode` (80041FD8). If that returns 0x80000000, which
  it does while the SDK's reboot flag at 0x800030E2 is set, the game copies the state
  back.
- gcn-recomp now supports this as an opt-in (`set_restart_keeps_ram`, turned on by
  `src/restart.cpp`). A restart writes main RAM to `restart_ram.bin` with the reboot flag
  set, and the relaunched process restores it.
- Verified: the relaunched game reads `OSGetResetCode -> 80000000`.
- **Not yet verified:** that it then resumes into the new game. In the test it came
  back through the logos and menus and restarted again about three minutes later.
  Part of every run is invisible to the tests, because of the gap below.

## Movies: fixed in gcn-recomp (c7e0f47), 2026-11-18

A CPU-drawn framebuffer is now presented from RAM when GX is idle and its contents
change (`render_present_cpu_xfb`, gcn-recomp `docs/graphics.md`). The TDK logo, the intro
and the story book now show.

## New Game reaches the first level (2026-11-18)

The restart after the story book came back to the title because `OSInit` (8003B508)
clears the whole arena at boot unless the SDK's save region at 0x812FDFF0/0x812FDFEC
spares part of it. `__OSReboot` writes that region just before rebooting; the HLE
replaced `OSResetSystem` before it could. The game sets its region,
`OSSetSaveRegion(0x810FFE88, 0x81100000)` at 8000D620, at every boot.

gcn-recomp 7da7ed7 adds `set_restart_save_region`, and `src/restart.cpp` gives it the
SDK's variables (0x80480F00/04). After the story-book restart the game now loads
straight into the first level (the swamp) and renders it correctly: terrain, alpha-tested
foliage, sky, the character. It ran three minutes there with no fault and no exception.

## Lighting and shadows: fixed in gcn-recomp 4da42b0 (2026-11-18)

How the game lights a level:
- Draws 21-22 are the level's shadow volumes and 23-34 are each object's pair. They
  count in the red channel around 0x80, with lit vertex alpha telling front faces from
  back.
- The frame is then copied as RG8 (texture 2).
- Every lit world draw compares the count with 0x80 in an A8_EQ TEV stage, through swap
  table 2 (intensity into alpha). If equal it adds K x texture x the lit vertex alpha
  (N.L against the sun, light 0); otherwise nothing.

The renderer read RG8 back as (I = G, A = R), so the comparison always saw 0x80 and
every pixel was lit. Corrected to (I = R, A = G), and GB8 to (I = G, A = B). Shadows of
the stump, trees and Shrek now fall on the ground and sunlit areas are brighter.

Tools that found it: `GCN_DRAWLOG` + `GCN_DRAWLOG_VERBOSE` (TEV registers), `GCN_PIXEL`
probes (the count before and after each volume draw), `GCN_COPYDUMP` (the copies).
`build/level1_restart_ram.bin` boots straight into level 1: copy it to
`build/restart_ram.bin` and start the game.

## Earlier notes on the flow (superseded by the section above)

- Title -> GAME FILE -> NEW GAME -> ENTER NAME -> OK creates and saves a profile
  (`build/saves`). It then plays the story-book movie (about 2 min) and restarts the
  console.
- After the restart (RAM kept, `OSGetResetCode` = 0x80000000) the game shows the logos,
  the intro and the title again.
- Loading a 0.0% profile from GAME FILE (START, DOWN, START) plays the story book again.
- The handover block (376 bytes at 0x810FFE88) carries the profile and game data
  (800048B4 fills offsets 340-372 from 800104D4). Its offset 344, which becomes the
  global at r13-32760, is set only when 80004850 reports the reset button pressed and
  released (80042170, probably `OSGetResetButtonState`). It is not a "start level 1"
  flag.
- Unknown: whether the console also returns to the title after the story-book restart,
  or goes into the first level. Next step: follow what the boot does with offsets
  340/360/368/372 of the restored block (the global at r13-31168, 800104D4's struct)
  between `OSGetResetCode` and the title.
- No exception has been thrown up to here.

Test tooling, in `build/` (not committed):
- `restart-test.cmd` runs the game hidden with dumps and appends every relaunch to
  `run5.log`.
- Scripted input: `GCN_INPUT="1000:START:8,1100:START:8,1200:A:8"`. Frames count GX
  submissions, so movies do not advance them.
- To test the second boot by hand, capture `restart_ram.bin` as soon as it reaches
  25165840 bytes, then stop the process before the relaunch consumes it.

## Image instructions: done (gcn-recomp 78300c4, 2026-11-18)

A missing, unreadable or wrong-disc image gets instructions before boot: game, region,
disc ID, formats and the `rom/` folder, then "start the game again". A console window of
the game's own stays open until Enter. Confirmed by the user.

## Restart in the same window: done (gcn-recomp 2e07a9a, 2026-11-19)

The desktop now restarts the console inside the process (`set_restart_in_process`, see
gcn-recomp `docs/diagnostics.md`), so the window stays open through New Game and level
changes. Tested with the scripted New Game run (`GCN_INPUT` above, 420 s): one
`[reset] restarting in this process, with main RAM as the game left it`, then the first
level, lit and shadowed, until the timeout, with no fault. `GCN_RESTART=relaunch` brings
back the old behaviour if a restart ever misbehaves. Scripted input and frame counts now
run on across the restart, so a script's frames count from the first boot.

## Playtest fixes (2026-11-19)

The user finished the game in the recomp and listed four differences from Dolphin.
- **Pad input while unfocused:** fixed in gcn-recomp 1feedac (the window needs focus;
  `GCN_BACKGROUND_INPUT=1` restores the old behaviour).
- **Shadows on the mission book:** fixed in gcn-recomp 9e163d2.
  - Each world frame copies the light counts as RG8 to 006CE980. The book's draws read
    the same address as an IA8 texture (texmap 1).
  - When the book opens, the game fills that buffer with 0x8080 ("fully lit").
  - The copy was never in RAM, so the fill from the first opening stayed there, and every
    later fill matched it. The texture cache then kept the last world copy, with its
    shadows. Copies now mark their memory.
  - Repro: `build/farm_restart_ram.bin` (the farm world, captured with
    `play-capture.cmd`) copied to `build/restart_ram.bin`, then
    `GCN_INPUT="900:START:8,960:DOWN:8,1020:A:8,1100:START:8,1200:START:8,1260:DOWN:8,1320:A:8"`
    opens the book twice; frame 1400 is the second opening.
- **Lighting (gcn-recomp 0237fb5, 1c19548):**
  - Lit draws add a sphere-map highlight (texture 66), offset by a 320x240 screen-position
    map (texture 67) through an indirect stage that halves its coordinate. The game scales
    that coordinate 640x480 by hand, and the renderer was using the map's own size, so
    the shine was missing. Lit grass is now (100,109,34); Dolphin gives (95,103,31).
  - Shrek's ambient ramp (texture 68, 32x32) is looked up through a normal texgen whose
    matrix has a zero q row. On the console q = 0 means s and t are halved and clamped;
    read undivided, his sleeves and sides came out dark.
  - The willow behind the wheat field and the glowing-eyed creatures behind the farm
    fence now look like Dolphin's (checked by replaying the user's farm run,
    `saves/inputs/20261119-033636`, from `farm_restart_ram.bin`).
- Shadow volumes: the level's pair (z-fail, GEQUAL with no depth write, add and
  reverse-subtract) and one pair per object, draws 21-34 in the swamp.
- **Options menu** (gcn-recomp f6b9c66, b773c4b): F1. It has window mode, internal
  resolution, V-Sync and an FPS counter, plus this game's "Shadows" switch
  (`src/options.cpp`, a draw filter on the volume passes). Settings go in
  `build/settings.ini`.
  - Added since: aspect ratio (4:3 or stretched to the window), and the emulated CPU's
    speed (1x/1.5x/2x).
  - 30 FPS drops: the swamp's start is 65% of a field's work at 1x and 33% at 2x
    (`GCN_CLOCKLOG`). The game waits for the next refresh when a frame overruns one, so
    heavy scenes drop to 30, in Dolphin too. To do: measure a heavy scene at 1x and 2x.
  - To do:
    - Widescreen. The lit draws read the light-count copy and the bump map through
      screen-space texgens (texture matrix 33: the 4:3 projection folded in), so widening
      the 3D projection alone would move every shadow and highlight sideways. Those
      texgens' x row has to be widened with it, which is this game's own work.
    - Turning off the sun highlight (a TEV stage inside the lit draws, so it can't be a
      draw filter).
    - Anti-aliasing, per-pixel lighting.

## Widescreen (2026-11-19)

Done generically in gcn-recomp 9c78f03 (graphics.md "Widescreen"): the menu's aspect ratio
has 16:9, 16:10 and 21:9; `GCN_ASPECT=16:9` for one run. Checked from the swamp start
(level1_restart_ram.bin) against a 4:3 run:
- the middle of the 16:9 frame matches the 4:3 frame, shadows included: the light-count
  copy's lookup (texture matrix 33) is recognised as a screen-space texgen and moved;
- the tutorial text and the radar keep their shape in the middle 4:3 (text 440 px wide
  against 443 at 4:3);
- the pause menu is fine; the title screen's background is full-width and stretches,
  while its logo and PRESS START keep their shape;
- logo movies stay 4:3.

It does cull at the sides: the user's playtest (forest path past the signpost) showed
scenery missing at 16:9, less at 16:10. Fixed by widening the game's own camera
(src/widescreen.cpp, two patches in recomp/patches.txt; gcn-recomp 86d65e0 lets the game
take the projection while the renderer keeps moving the shadow lookup):
- the camera block at 8048A9E8 (view matrix, fov 90 at +0x30, aspect 4/3 at +0x34, near,
  far, culling planes at +0x40) gets its planes from 80074F18 via 800760A8(planes, hfov,
  vfov, near, far); the hfov argument is widened at 80074F54. At 16:9 the side planes go
  from 45 to 53.1 degrees, against a picture 49.9 degrees to each side;
- MTXPerspective is 80048D68 (MTXFrustum 80048CCC, MTXLightPerspective 800484EC, never
  called); its four callers pass fov * h/w and w/h. A full-frame call (aspect 4/3) gets
  the shown aspect at 80048D88; the vertical field is untouched (P11 1.4966, P00 0.8418);
- the first try changed the block's fov and aspect from a frame hook. The block's aspect
  is used only for the culling, not the projection, and the game builds the shadow-count
  lookup (texture matrix 33) from the fov at 4:3 outside MTXPerspective, so the ground
  shadows came out a fifth too big. Leaving the block alone keeps that lookup 4:3, which
  the renderer recognises and moves.
- the drop to ~26 FPS seen while testing was GCN_MTXLOG itself; GCN_CLOCKLOG shows both
  aspects at 34% of a field.
Possible later: an option to put HUD elements at the frame's edges rather than in the
middle 4:3.

## CPU speed past 2x (2026-11-19, gcn-recomp d7287b3)

The user saw 2x still dip to ~57 FPS on the treehouse bridges. The farm walk to the wheat
field (farm_restart_ram.bin + saves/inputs/20261119-033636, GCN_CATCHUP=0, GCN_CPU_SCALE):
1x ran 30-45 FPS for much of it (heaviest second 160% of a field), 2x averaged 50% with
its heaviest frames near the limit, 4x 27%, 8x 14%. Seconds of 59 frames at every speed
are the 59.94 Hz retrace, not drops. The clock's ticks per edge are now fixed point and
the menu offers 3x, 4x and 8x. Live at 8x the clock catches up with the host about once a
frame (the work's virtual time is shorter than the host's), sound stays at 32000/s and
frames at 60; the host's speed is then the only limit. Above 60 FPS needs a frame-rate
unlock (the game steps its simulation per frame), not a CPU speed.

## Above 60 FPS: the refresh rate (2026-11-19, gcn-recomp 06ed0ae)

The user raised Dolphin's VBI frequency (300%, CPU 500%) and got ~145 FPS. The game times
itself by the clock, not by frames: from the swamp start at 120 Hz (GCN_VI_SCALE=2, CPU 8x)
the tutorial text box lasted 7.7 s of virtual time against 8.1 s at 60 Hz (dumps 0.1 s
apart), and on a cold boot the logo movies ended (title at 38.2 s) at the same virtual time
at both rates. So the menu's Refresh rate setting runs it faster at its own speed.
On this PC: 60 and 120 Hz hold exactly; 144 Hz gives ~80, 240 Hz ~90. A frame here takes
6.5-7 ms of host time (the clock catches up ~5 ms every frame even at 60 Hz), so a 6.9 ms
field is missed about half the time and the game waits for the next one. Measured along
the way: the vertex transform took 8.7 ms on 2 threads, 5.0 on 4 (now the desktop
default), and late wake-ups from host sleeps cost 120 Hz two frames and 144 Hz ten (fixed).
Going past ~120 here needs the per-frame host cost down (where the guest thread's time
goes: not yet profiled).

## Credits, drift and the first optimisation pass (2026-11-19, gcn-recomp fcbcfa3, 2c13600)

- Credits ran fast at a raised refresh rate (Dolphin's VBI override too). Found with the
  GCN_WATCH build (build-watch.cmd): GCN_STORE_HIST over the credits against the title
  screen left 72 sites; the scroll is 802080E8 (an add of -2 to the line offset at
  +0x2C of the credits object; past -740 it adds 23 and moves to the next line). Listed in
  recomp/steps.txt; src/framerate.cpp sets the step scale to 1/vi_rate_scale() and counts
  frames. gcn_step_int now spreads integer steps by floor(frame*s) (it used round(1/s),
  72/s at 144 Hz). Measured: 60 rows of 240 per second of game time at 60 and 120 Hz.
- The main loop (8000A738..8000A78C) measures the frame, clamps it, scales it and passes it
  to every system; the game's clocks (0x8048ACFC, 0x8048AD10, 0x807C5AC8) advance by the
  measured time at 120 Hz.
- Shrek creeping at 144 Hz is uneven frame times, not the rate: at 144 Hz with CPU 1x (a
  steady 72 FPS) his position (0x80459CC0 and copies, the real one further up) did not move;
  at CPU 8x (71-77 FPS, frames of one and two fields) it moved ~0.35 units in x and z and
  rose 0.12 in 600 frames. At any rate the PC holds steadily he stands still.
- Profile (build-prof.cmd, GCN_PROFILE on Windows, unpaced swamp start, ~156 FPS): the
  guest thread is 99% busy (fn_80008E98, CPU skinning, 14%; fn_8002A660 6%), the GX front
  end 86% (decode_vertex and read_n ~60% of it), the transform threads 55-70% each. Forcing
  the memory helpers inline and options.txt no_fprf took ST32/LD32/LDF32 out of the profile
  but did not move the unpaced rate measurably. What would: guest registers kept in C
  locals within a function instead of c->r[]/c->f[] (recompiler), and vertex decoding
  specialised per vertex format (front end).

## Optimisation step 1: the recompiled code (2026-11-19, gcn-recomp b0785bd)

options.txt `regcache` (registers in C locals), guest memory at a fixed address on Windows,
and one inline test per guest access. Exact: a --fast replay of the farm walk gave the same
RAM at submitted frames 300, 900, 1800 and 3000 as the build before. Unpaced swamp start
154-155 -> 159-160 FPS; fn_80008E98 (CPU skinning) 14% -> 8% of the guest thread, which is
no longer the slowest stage: the GX front end is (94% busy, decode_vertex and read_n), so
step 2 (vertex decoding) is next. Paced at 144 Hz with CPU 8x the game now holds 144 (it gave
~80 before).
No idle loops to remove: the SDK's idle spin is already skipped (recomp/idle.txt) and nothing
in the profile is a busy-wait.

Shrek at a steady 144 still slides slowly (x -55.584 -> -55.489, y 40.006 -> 39.777 over
submitted frames 900-2100); at a steady 120 he does not move at all (all three dumps the
same). The main loop's frame clamp is only a cap (1/15 s, 0x8031ADB0; the floor test is
against a register the loop never sets), so something in the movement code changes at
1/144 s frames. Not found yet: the position at 0x80459CC0 is a copy (collision query at
8008F9F8, from 8017B8EC, via static 0x8045B9EC); the real one is further up.

## Held buttons repeating above 120 FPS (2026-11-19)

The SI polled at a fixed 120 Hz; above 120 FPS the game read its pad between polls, PADRead
reported a transfer error, the game saw nothing pressed and a held Start toggled the pause
menu. Reproduced at 144 Hz (steady 144) holding Start from the swamp start: the old build's
menu flickered, the fixed one (polls twice a field at any refresh rate) stays open. No cost:
both hold 144 in play and in the pause menu.

## Optimisation step 2 (in progress, 2026-11-19)

Done (gcn-recomp, "Vertex decode a draw at a time, deferred..."): per-attribute decode
loops, only present/read fields written, decode deferred to the front end's next idle or
guest wait and spread over a pool. Exact (12 frame dumps of the farm replay identical to
GCN_DECODE_OLD=1). Unpaced swamp start +5% (134 -> 140 back to back; this PC's absolute
numbers drift between sessions, compare only back to back).
The profile showed the cost is mostly first writes to the ~136-byte InVertex records (50 MB
a frame), not the decode arithmetic. Next ideas: a smaller InVertex (tex[8][2] and
bin/tan out of the common record), or fusing decode with the transform on the XF workers
(the decode is now already deferred to sync points, which is what fusing needs). Then
re-profile which thread limits.

Re-profiled after the deferred decode (gcn-recomp 6dabd56): the front end fell to 37% busy;
no thread is saturated (guest 78%, four transform threads ~70%, renderer 34%); the stall
counters show the guest waiting ~1.3 ms a frame at draw-done and the front end ~1.3 ms on
the transform queue. MSVC's lrintf was a sixth of the transform (replaced, +1%). A deeper
transform queue (GCN_XF_DEPTH=2) was slower (147 -> 138): the threads' busy time adds up to
~30 ms of CPU a frame on 8 hardware threads, so the machine is the limit near 150 FPS
unpaced, and only less work helps. The largest is the vertex transform and lighting on the
CPU (four threads); moving it into the vertex shader would free them, and is also where
per-pixel lighting (the next feature) would live.

## Lighting on the GPU and per-pixel lighting (2026-11-20, gcn-recomp 23d195b)

The colour channels are lit in the vertex shader for every draw without a colour texgen
(graphics.md "Lighting on the GPU, and per pixel"). Farm replay at the user's settings
(3x, 240 Hz, CPU 8x, 16:9): GPU against CPU lighting within 1/255 on a few pixels in all
six frames; unpaced swamp start 133 -> 166 FPS. Per-pixel lighting (Graphics menu) changes
1-2% of pixels, Shrek's shading (smoother across the arms). Note for tests: the replay
depends on settings.ini's refresh rate and CPU speed, so reference frames must be made in
the same session with the same file.
Next possible CPU savings: texgens and the position/normal transform in the vertex shader
too (the CPU still needs positions for zfreeze, widescreen's ortho test and the eye paths).

## Late frames shown at once (2026-11-20, gcn-recomp 58067b7)

At 240 Hz the user saw the best rate at CPU 3x (2x ~125, 3x ~155, 4x ~147, 8x ~138): the
game waits for the retrace after one it missed, so frames landed on multiples of the field.
Emulation > "Show late frames at once" (vi_set_rush) gives the next idle wait after a missed
retrace a retrace at once. Swamp start at 240 Hz: CPU 2x 119 -> 159, 3x 140 -> 163, 8x 112
-> 160 FPS. Shrek stood still through it (position at submitted frames 900, 2100, 3300 the
same). src/framerate.cpp now scales the per-frame steps (the credits) by each frame's
measured guest time against a 59.94 Hz field, capped at one step a frame.

## Options menu in tabs, refresh slider, anti-aliasing (2026-11-20)

gcn-recomp dab7727: Display / Graphics / Emulation tabs, Shadows moved into Graphics (game
toggles take a section), refresh rate a 60-360 Hz slider, Unlimited framerate (1000 Hz;
~150 FPS at the user's 3x settings with late frames shown at once).
gcn-recomp a42d99d: Graphics > Anti-aliasing: FXAA on the frame as it goes to the window
(mild at 3x internal resolution, which already supersamples). Not done: MSAA on the EFB,
which would need a resolve at every EFB copy and depth read.

## Shading and sun highlights switches (2026-11-20, gcn-recomp 3d335da)

Graphics > Shading (gx::set_shading: the colour channels ignore their lights; Shrek goes
flat, scenery with baked vertex colours barely changes) and Sun highlights (src/options.cpp:
texture 593d22acf8ddc09c, the sphere map the TEV adds on lit grass and scenery, ~150 draws a
frame at the swamp start, drawn black via render_set_texture_override; the sunlit grass's
mean colour drops ~5 per channel, the yellow sparkle goes).

Idle loops: none to remove. Profiling the guest thread unpaced (build-prof, swamp start)
shows no time in MMIO reads, the slow memory path, the time base or the idle hint; its time
is the game's own work. But `fma` appears as a function and `_NLG_Return2` (code without
symbols) is ~11% of the guest thread: the recompiler emits fma() for every fmadd/fmsub, which
MSVC makes a call into the C runtime. Next optimisation: an inline FMA (on x64 the FMA3
instruction, _mm_fmadd_sd, behind a CPU check; same rounding, so replays stay exact).

## Baked shading switch (2026-11-20, gcn-recomp ddc523e)

Graphics > Baked shading off: 3D vertex colours count as white (alpha kept) where a channel
takes them, removing the shade painted into the map. Built but NOT yet linked/tested: the
link failed because the user had shrekxl.exe open; run build-desktop.cmd with the game
closed, then compare swamp-start captures with GCN_BAKED=0/1.
Shading off turns Shrek white (user's screenshot): his colour comes partly from the
ambient/light colours, which the switch drops. Proposed: a "flat light" mode keeping the
lights' colours without direction/distance falloff, so tints survive.

## Next

Nothing requested. Open: the sun highlight and shading switches the user mentioned for
later; Shrek's slow slide at an uneven 144 Hz without late frames shown at once; texgens and
the position transform on the GPU for more CPU headroom; MSAA.

1. **RVZ read by the runtime itself:**
   - port `recomp/rvz.py` to C++ in `hw/di.cpp`, decoding 128 KiB groups on demand with
     a small cache;
   - use Zstandard through a pinned FetchContent of facebook/zstd (decompress sources
     only, `ZSTD_DISABLE_ASM`);
   - then let the instructions offer `.rvz`.

## Next (user, 2026-11-20)

1. Done (Flat lighting, Graphics tab): lights at full strength from every side; Shrek stays green.
2. Done (gcn-recomp, FMA3 for fma(); RAM identical on replay; unpaced 178 -> 180).
3. Texgens done (gcn-recomp 9a06a64, below); the position/normal transform next.
4. Rapid fire: fixed (gcn-recomp 26a43ad, below).

Vertex work, measured (gcn-recomp profiler GCN_PROFILE_ADDR): the transform threads' "_NLG_Return2" share is ntdll waits (idle), not work. Their busy time: normal transform/normalise ~11%, texgens ~25% (loop, texture and post matrices, q), position ~5%. Next: texgens on the GPU for GPU-lit states (regular texgens from position/normal/texcoord, per-draw texture matrices; emboss, colour texgens and the widescreen correction stay on the CPU or move with them).

## Texgens on the GPU (2026-11-19, gcn-recomp 9a06a64)

graphics.md "Texgens on the GPU". Every texgen of the farm walk and the swamp start now runs
in the vertex shader (GCN_XFSTATS: ~276k texgens a frame, all "on the GPU"; all are regular
with a post matrix, no emboss or colour texgens, no per-vertex texture matrix indices).
What it took for this game:
- At 16:9, ~40% of vertices carry a texgen from position that widescreen moves (a lookup
  into the frame, the shadow-mask kind). Rejecting those kept only 5% of texgens on the GPU,
  so the move is done in the shader with the draw's B.
- One texgen from position is a projector (world position to s, t, q; q row about
  (-0.34, 0.39, -0.86, 9.97), q crossing 0 over the scenery). Without `precise` the GPU's
  fused multiply-adds put whole triangles of the blue window-mesh pattern at the right of
  the farm view (frames ~900, 1500, 1800) in different places, up to 0.12% of pixels. With
  the CPU's summation order and `precise`, identical.
Test: farm replay (farm_restart_ram.bin + saves/inputs/20261119-033636, user's settings.ini:
3x, 16:9, CPU 8x, 360 Hz, late frames at once), GCN_DUMP_RANGE dumps of 3 frames at 300, 900,
1500 and 1800 with GCN_GPU_TEXGEN=0 and 1: identical to the bit. Note for tests: the dump's
frame numbering can shift by one between runs at the start (frame N of one run = N+1 of
another, also between two CPU runs), so compare against neighbouring frames too; and the
desktop build ignores --frames, so a script has to stop the game itself.
Swamp start, unpaced (GCN_TIMESCALE=0), back to back: 158.3 FPS either way (the guest and
the front end set the pace), process CPU time per frame 35.4/35.9 -> 33.0/33.6 ms.

Profile after it (build-prof, swamp start unpaced, GCN_PROFILE_LINES, 15 s): guest thread
90% busy (recompiled code), GX front end 36%, renderer 34%, the four transform threads 15%
each. transform_vertex is ~3.3 ms of CPU a frame across them: the normal transform and
normalise ~0.6 ms, the position ~0.4 ms, the first read of each InVertex ~0.6 ms, the rest
colours, packing and the input-row copies. So moving the rest of the transform cannot raise
the frame rate here; the guest thread is the limit. Positions must stay on the CPU anyway
(zfreeze, widescreen's ortho test, the eye paths read them). Normals could move for GPU-lit
draws (a per-draw normal matrix, as the texgen sets) for ~0.6 ms of CPU a frame -- worth it
mainly on a headset, whose CPU is the tighter budget. Not done: put to the user first.

Correction, same day (gcn-recomp 25995cb): that profile misled. Per-thread CPU times
(PowerShell, swamp start at the user's settings: CPU 3x, 360 Hz, late frames at once) put
the process at 5.1-5.6 of 8 cores (Task Manager's ~65%), the transform threads at 0.6-0.7
each. "_NLG_Return2" is VCRUNTIME140's memcpy (GCN_PROFILE_CALLER=1): on the transform
threads the per-vertex copy into Batch::packed, their largest cost; on the guest thread
skim's insert per command, ~21% of it. Both fixed; replayed frames identical. 168-173 ->
176-179 fps, ~31 -> ~29 ms of CPU a frame, total CPU about the same: the guest thread
(0.97 cores, recompiled code) sets the pace, the clock skips ~8.7 s of every 27 s at 3x
(the host cannot hold 3x at 360 Hz), and any saving becomes frames.
CPU by refresh cap, same scene and build: 60 Hz 1.31 cores, 120 Hz 2.46, 144 Hz 3.77,
360 Hz ~5.1. The cap is what decides the CPU use.

## Recompiled code: register cache dataflow (2026-11-20, gcn-recomp 8fc9a24)

Guest thread by construct (build-prof, unpaced, GCN_PROFILE_LINES + _CALLER, samples in
recompiled code): loads 30%, register write-backs around calls 16%, stores 15%, float 10%,
integer 10%, back-edge checks 6%, compares 6%. The flat profile (top function
fn_80008E98 9%, then a long tail) favours the code generator over per-function work.
The write-back and reload around each call now cover only what dataflow says is needed
(e.g. at the indirect call in fn_80008E98's preceding loop, 29 -> 5 stores and 31 -> 9
loads). Exact: guest RAM at submitted frames 300, 600, 900, 1100 and 1300 of the farm
replay identical to the build before. Unpaced swamp start at CPU 3x: 0.674 -> 0.745 game
seconds per host second, 175 -> 194 fps. Paced at the user's settings the clock skips
~7.2 s of every 27 s instead of ~8.9 s (CPU 3x is still more than this PC's guest thread
holds in real time).
Test notes: with the current settings.ini the farm replay parts from its recording at
poll 687 (frame 30), the same way in every build, and finishes at frame 1314; RAM after
that differs between two runs of one build, so compare only frames before it. A full
rebuild of the generated code takes ~3.5 minutes and every core (the user saw 95% CPU).
Next candidates in the generated code: the compares (CR fields built and then tested bit
by bit), the back-edge interrupt check, loads and stores of the stack frame.

## Rapid fire (2026-11-20, gcn-recomp 26a43ad)

The user's video (19:34 on 11-19, 240 Hz, after the SI-poll fix): the pause menu opens and
closes about every half second (presses), and once is on screen for a single video frame
-- one press opened and closed it within ~4 game frames. Cause: a PADRead that found no SI
poll since the last (SISR RDST clear) gets PAD_ERR_TRANSFER, which the game takes as
nothing pressed, so a held button reads released for a frame and comes back as a new
press. Counted with a temporary SISR counter: none standing still at any rate (60-1000 Hz,
CPU 3x and 8x, with heavy clock catch-up), ~2 per 30 s in the farm replay at 240 Hz and
CPU 8x; reads at start-up before polling is enabled are normal. Fix: a status read that
finds no new poll latches one. Same replay afterwards: one read helped, none stale.
Held Start (10 s at 1000 Hz) keeps the menu open; scripted taps toggle once each. The
game has no repeat of its own on a held Start. The video's session was not logged (no
input log covers 19:34), so its reads could not be checked directly; the next time it
happens, the session's saves/inputs log shows whether Start ever read released while held.

## Short hops at Unlimited (2026-11-20, fixed in gcn-recomp b2f89b3)

The user sees Shrek often make a short hop instead of a full one at the unlocked frame rate
(video 00:59, ~264 fps). Measured with scripted A presses from the swamp start, Shrek's height
being the position copy's z (0x80459CC8; printed per frame with GCN_MTXLOG=99999999
GCN_WATCH=0x80459CC8): the jump is variable-height by how long A is held (60 Hz: 50 ms 1.48,
150 ms 1.87, 250 ms 2.17, 400 ms 2.40 units). The same presses at Unlimited give the same
or slightly higher hops at CPU 3x and 8x, 20 in a row each (2.28-2.40 for 28-frame holds),
with A held through landing (one hop, no repeat), with presses timed at landing, and with
24 MB RAM dumps as stalls forcing the clock to catch up. No short hop with scripted input in
over 80. So with the same input the jump does not depend on the frame rate; a short hop
means the game read A released early. The host refreshes the pad 200-260 times a second
(longest gap 29 ms in 30 s of play), and SI reads are no longer stale (26a43ad).
None of the user's sessions could be checked: the input log ended at the first in-process
restart, which this game does on every level load (and quitting to the title). gcn-recomp
49d4775 logs on past restarts (a new log per restart, with its RAM) and F9 writes a mark.
Next: the user plays at Unlimited and presses F9 after a short hop; the log then shows how
long A read as held for that jump.

Found with the user's log saves/inputs/20261120-015900 (F9 mark at poll 43847, frame 8733;
a log started at the restart at frame 1625). A was read held continuously for every press
(146-232 frames), so the input was whole. Replayed (deterministic, though it parts from the
recording at poll 14, see gcn-recomp diagnostics.md) and measured per frame: at the user's
settings (CPU 8x, Unlimited, late frames at once) every held hop 1.22-1.32 units; the same
replay at 60 Hz, at 360 Hz with the rush, or at Unlimited without the rush: 2.38-2.44. In
that area the game runs ~650 frames per second of guest time (~1.4 ms frames) and the
presses lasted 225-375 ms of game time. Not caused by short frames alone (unpaced 700 fps
scripted hops were full) nor by CPU speed alone. The fix rushes late frames only at 400 Hz
and below (Unlimited loses ~5%: 192 -> 182 fps paced in the swamp). The jump code itself
was not found; why the rush at a 1 ms field halves the jump is open.

## Short hop right after landing (2026-11-20, fixed in recomp/steps.txt)

The user still saw "rapid fire" short hops at 360 Hz with Unlimited and late frames off
(video 09:17, logs 20261120-091620 with an F9 mark, -091435). Input whole again (every A
press one solid hold). Replayed (deterministic; parts at poll 742): 2 of 22 hops short (1.20,
1.18), both pressed as Shrek touched down from the previous hop. Scripted, swamp start, CPU
8x, unpaced, second press timed around the first hop's landing:
- 60 Hz (landing ~frame 647): before landing no jump (held through landing does not jump);
  at 648 and after, full (2.41). No short hop at any timing.
- 360 Hz (landing ~1488): before landing no jump; 1488-1512 (0-24 frames, up to ~67 ms
  after landing) short, 1.22-1.24, however long held; 1520 on (32+ frames, ~89 ms) full 2.40.
So after landing some state takes far longer to settle at 360 Hz than at 60 Hz -- longer in
frames and in time -- and a jump during it is the short kind. Probably a per-frame step or
threshold not covered by steps.txt. Next: find the landing state (RAM diff between a press at
landing+10 and landing+40 at 360 Hz, then GCN_STORE_HIST in the watch build for its writers),
and list the step in recomp/steps.txt.

Traced further (2026-11-20; swamp start, CPU 8x, unpaced, 360 Hz, first press 1200 held 180,
landing ~1488; watch build in build-watch is older but the game code is the same):
- Store histograms 1490-1512 against 1525-1547: 52 sites run on 19 straight frames after
  landing and never after, mostly fn_8018A3A8 (called from the list walk in fn_80185398 at
  8018542C when an element's virtual "active" call returns non-zero), plus 80188E34..54,
  801A71B4..CC, 801B34A8/B4. The landing state ends ~1509-1515.
- Short (second press 1490) against full (1520) jump start, histograms over the press +6
  frames: they split in fn_80189E74 (start-animation/blend decision). It calls a virtual
  returning f1, compares with 0.2 (0x80383134); then r9 = obj[0x1C]: if r9 == 0 or
  r9[0x20] != 0 it calls fn_8018A168 (blend from the current animation; the short-hop path:
  8018A168.., 80189F0C/F10/F18/F1C), else if r9[0][0x146] == 0 it stores obj[0x14] = 1
  (80189EE8, the full-hop path). fn_801887C8 (play animation; r4 == -1 allocates a new id
  from obj[0x10]) is called with -1 on the short path. Working idea: the jump's height
  comes from the animation, and blending it with the landing animation halves it.
- Values in a per-frame scratch block (0x81261160/64 in the release build; allocated and
  freed each frame, so different in the watch build) decay ~2.3% a frame from the landing
  (2.11 -> 1.127) and stop changing at 1515 with the landing state.
Still to find: what keeps the landing state (the list element whose "active" virtual makes
fn_8018A3A8 run) alive ~27 frames at 360 Hz and under a frame at 60 Hz -- likely a test on
a per-frame quantity (a displacement or speed per frame against a fixed threshold, which
frames six times shorter cross later) -- then scale it (steps.txt, or a patch). Measure
the window at 120 and 240 Hz to see how it grows with the rate.

Found and fixed (2026-11-20). The animation trail above was a consequence, not the cause:
those list elements are animation requests (vtable 803BF948; "active" is fn_80189FB8,
true while the request's node is playing), and fn_80189E74 is the start of every new
request, which always builds its node with fn_8018A168. The short hop is the character
state machine (fn_802A073C, current state at +0x2AC of the character's object; each
state's update returns the next state, the machine calls the old one's exit and the new
one's enter). States seen: ground (vtable 803B2C20, update fn_80294628), jump (803B2B90,
update fn_80294E94, enter fn_80294D50), fall (803B2B30, update fn_80297824, which plays
the landing animation through fn_801DF1B0 when it lands).
- Full hop: ground -> jump, and the jump state stays until its rise is over.
- Short hop: ground -> jump, and on the jump's second update jump -> fall -> ground in the
  same frame; the fall state's landing starts the landing animation over the jump's (the
  extra animation request seen in the trail) and the hop keeps only the rise it had.
- The jump update counts its own updates twice (+8 of the state, incremented at
  80294EE0, and +0x18, at 80295EE8). From a count past 1 it checks the character's physics
  contacts (list at +0x90 of the character): an upward-facing one (normals summed, length
  against a threshold) sends it to the fall state, the way a jump into a low ledge ends.
  The +8 count gates two more checks of the same kind. At 60 Hz the first check comes one
  frame, 16.7 ms, after takeoff; counted per frame, at 360 Hz it comes after 2.8 ms, when
  the character has risen ~0.03 units.
- After a landing the character goes on sinking slowly into the ground (z 1488 -26.463,
  1494 -26.495, 1528 -26.508, then still) and the contact stays meanwhile. A rise of 2.8 ms
  does not clear it; once the settling is over (~35 frames, ~100 ms) it does, which is the
  window. Before the fix (the two sites left unscaled with GCN_STEP_SKIP), pressing from the
  first frame after landing on: 120 Hz (landing ~496) and 240 Hz (~592) full hops at every
  press; 360 Hz short to +27 frames, full from +32. 4.2 ms of rise is enough, 2.8 ms not.
- Fix: both increments listed in recomp/steps.txt (`A`), so the counts go up on the frames
  a 60 Hz frame ends (gcn-recomp step.cpp's integer steps) and the check comes 17-33 ms
  after takeoff at any rate. Both counts are only ever compared with 1.
Checked (swamp start, CPU 8x, unpaced):
- 360 Hz, second press at landing +0, +2, +7, +12, +17, +22, +27, +32, +42 frames: all full, 2.42-2.44
  (before: 1.24-1.26 up to +27). Pressed before landing and held: no jump, as at 60 Hz. A
  50 ms tap: 1.48 (60 Hz: 1.47).
- 60 Hz: identical with and without the two sites (press at landing -2..+2: 2.33, 2.41 x4).
- The user's log 20261120-091620 replayed at their settings (360 Hz, CPU 8x, late frames
  off): with the fix 24 hops, none short (lowest 2.31); with the sites skipped 3 of 25 short
  (1.24-1.26).
Other states may count updates the same way (the ground state counts frames off the
ground at 80294790, but leaves for the fall state by time); not looked at.

## Recompiler step 2 (2026-11-20, gcn-recomp f26b467)

Three changes to the generated code, all exact (farm replay, RAM at submitted frames 300,
600, 900, 1100, 1300 identical to the build before):
- conditional branches test the compare that set their field (56,463 branches here);
- the back-edge count in a local per function, stored before any access outside main RAM;
- `stack_in_ram` (recomp/options.txt): r1 loads and stores without the range test (about
  108,000 lines of the generated code). Checked with the trace build, which stops on an r1
  access outside cached RAM: cold boot to the attract reset, New Game to the story-book
  restart, farm 90 s, swamp 60 s, none.
Swamp start unpaced (CPU 3x, GCN_VI_SCALE=6), old and new back to back twice: 0.764/0.767
-> 0.836/0.831 game s per host s, 203 -> 220 fps.

Profile after it (build-prof, same scene, 20 s): the guest thread is ~73% recompiled code;
fn_80008E98 (CPU skinning) 7.7%, fn_8002A660 3.6%, the rest a long tail. Replacing the
skinning function with native or GPU code was not done: it means rewriting the game's own
function from its code, which this project does not commit. The largest single item is now
not the game's: with GCN_PROFILE_CALLER=1 + _LINES, 8.8% of the guest thread is a memcpy
from a std::vector insert (<vector> line 1247), with gx cmd.cpp:273-278 and fifo.cpp:575-589
next to it -- the GX command path on the guest thread. Next lead there.

Rush at Unlimited retested with the jump fix (log 20261120-015900, CPU 8x, GCN_VI_SCALE
16.6834): with the rush, hops 0.61, 1.29, 2.28, 2.20; with the rush and the two jump steps
skipped, 0.61, 1.32, 1.23, 1.22, 1.23; rush off, 2.38-2.44 (6 hops); 360 Hz with the rush,
2.43-2.44. The jump fix covers part of it, but ~1 ms frames still shorten or lower hops, so
gcn-recomp's rush limit (400 Hz and below) stays. (Count hops from rest to apex, as
hoplist.py did; a per-frame-rise detector misses them at ~650 fps.)

## The GX vector copy (2026-11-20)

The 8.8% "vector insert" on the guest thread (above) is mostly display lists. A temporary
counter in gx::skim at the swamp start: per frame ~2,216 display-list calls, 2.1 MB, against
168 KB written through the FIFO. The skim inlines each list into the batch for the front end
(the list's memory may be rewritten before the front end reads it), so the guest thread copies
~450 MB/s at ~215 fps; GCN_PROFILE_ADDR puts that at one instruction in VCRUNTIME140's memcpy
(rva 1c460), ~6% of the thread. Tried and reverted, both exact (farm replay RAM and 11 frames
identical): multi-line draws passed straight to the batch, and an append buffer for the
skim's output. Four alternating 45 s runs: 216.4 against 214.3 fps, within run-to-run spread.
The real fix needs knowing a list is unchanged since its last copy (page write tracking, or a
hash) so the front end can reuse it; documented in gcn-recomp docs/graphics.md, not built.

## Display-list cache (2026-11-20, gcn-recomp in "GX: a display-list cache in the skim")

Built with the check at each call by hash (default), byte compare, and (measurement only, not
committed) none. Swamp start: all 2,216 list calls a frame hit. Farm replay with hash and with
compare: RAM at five frames and 11 frames identical to the build before. Guest thread
(build-prof, 20 s): the batch copy 472 -> 136 samples of ~4,400, skim 134 -> 70, the hash 56,
the map lookup 48; its wait time 15% -> 33%. Frame rate unchanged: off/hash 208.8/208.8 and
208.2/208.2 fps in two rounds (the clock log's resolution is ~0.3%), compare and no-check
196-207. GCN_STALLS: the guest's wait at draw-done 0.6-0.7 -> 0.9-1.05 ms a frame. So the
guest is no longer what sets the pace here; the front end is (its thread ~76% busy, top
gx::draw_impl), with the guest waiting for it to drain at every draw-done. Write tracking
would have no more to give than the no-check run, which gained nothing, so the cache hashes.
Next lead for frames: the front end's work per frame (draw_impl, the decode) and the
draw-done wait.

## Front end (2026-11-20, gcn-recomp 0cb4077)

Front end thread (build-prof, swamp start unpaced, CPU 3x, 360 Hz): 77% busy; draw_impl 888,
hash_bytes 688, decode_draw 633 samples of 4,420. The hot line in draw_impl was the triangle
strip index loop (xf.cpp, 404 samples), and hash_bytes is the texture cache's per-frame check
of every texture. Strips now take two triangles a step; the texture check is bytes_check
first, the FNV hash only on a change (its values must not change: src/options.cpp's Sun
highlights switch matches texture 593d22acf8ddc09c). After: front end 66% busy (draw_impl
217, hash_bytes 3, the CRC 133). Replays exact. Frame rate within noise (~205-212 either way).

Why: nothing is the limit on its own. At ~210 fps (4.75 ms a frame) guest, front end,
transform and renderer are each ~3 ms busy; 1x and 3x internal resolution give the same
rate (208/210), so not the GPU; the process uses ~5 of 8 cores. One draw-done a frame (4,854
for 4,663 frames) holds the guest ~1.1 ms while the front end drains (GCN_STALLS), and each
stage waits on the next. Slower: GCN_XF_DEPTH=2 (191-193 fps), GCN_XF_THREADS=6 (198), 3
threads the same as the default, GCN_DECODE_DEFER=0 (164), and flushing the deferred decode
every 8k-130k vertices (179-206; tried as a temporary switch, removed). What would help is
the guest not waiting at the draw-done, which needs the front end to take everything it
reads from guest memory (vertex arrays, textures, indexed loads) at skim time.

## Where the CPU goes, and what next (2026-11-20)

Swamp start at the user's settings.ini (paced; 3x, 360 Hz, CPU 8x, late frames at once), 15 s,
per-thread CPU by thread name: process 5.9 of 8 cores (Task Manager ~74%; GPU ~23%).
gx-transform x4 2.64 cores (real work in transform_vertex/transform_draw, not spinning),
gx-decode x3 0.85, gx-frontend 0.79, guest 0.73, an unnamed thread (renderer/GL) 0.66.
CPU use scales with the frame rate cap (60 Hz ~16%, 144 Hz ~47%).
Recommended order for moving work to the GPU and for frames:
1. Position/normal transform and packing in the vertex shader (as the texgens were:
   CPU summation order + `precise` for exact frames). The CPU still needs positions for
   zfreeze, widescreen's ortho test and the eye paths: transform on the CPU only the draws
   that need them, decide the ortho test per draw from its projection, keep the CPU path
   for VR. Removes most of the transform stage (2.6 cores) and one stage of the chain.
2. Vertex decode in the shader from raw records (the decode pool, 0.85 cores).
3. Fewer GL calls on the renderer thread (batching, persistent mapped buffers).
4. The guest not waiting at draw-done: the front end takes what it reads from guest RAM at
   skim time.
5. More recompiler work on the guest's 0.73 cores.

## The transform on the GPU (2026-11-22, gcn-recomp, "GX: the position transform on the GPU")

Note: settings.ini now has cpu_speed=4.0 (changed 2026-11-21), so replays and baselines from
before differ; retake baselines with the previous build before comparing.
Positions of qualifying draws are transformed in the vertex shader. Farm replay at the user's
settings (per-pixel lighting on): RAM and 11 frames identical to the previous build, on a warm
shader cache (the first run after the vertex shader changed rendered differently, ~60% of
pixels by a few levels, in two different builds alike; the next run matched). Unpaced swamp
start (CPU 3x, 360 Hz): 194 -> 251-255 fps over three rounds. Paced at the user's settings:
process 6.2 -> 5.3 cores (77% -> 67%), gx-transform x4 2.9 -> 1.6 cores. The normal on the GPU
as well: same rate, a few pixels 1/255 off, so it stays on the CPU.

Indices (gcn-recomp 408b694): strips/quads/lists written with SSE2, no zero-fill first. Swamp start
unpaced 253 -> 263-265 fps; RAM and frames identical. Front end and guest now ~a core each.

## Next (2026-11-22)

Unpaced swamp start (CPU 3x, 360 Hz) is now ~264 fps (194 before the GPU transform). The front
end (~0.9 cores) and the guest (~0.9) set the pace; renderer ~0.7, transform x4 ~1.5, decode x3
~1.1; draw-done wait ~0.3 ms a frame. Front end profile after the index change: decode_draw's
default-filling loop (first writes of each 136-byte InVertex, xf.cpp ~609-621) ~18% of its busy
time, the texture bytes_check ~8%, the record copy into g_defer_recs ~5%.
1. Done: see the next section.
2. Fewer GL calls on the renderer thread.
3. The guest not waiting at draw-done (now only ~0.3 ms a frame).
4. Recompiler work on the guest (~0.9 cores, now a limiter).

## Decoding into the packed vertex (2026-11-22, gcn-recomp e8b82b0)

Item 1 above, done the first way: a draw the GPU transforms, with its texgens on the GPU or
none, is decoded straight into its packed vertices (`decode_packed`) at draw time or in the
deferred decode, with no InVertex. The transform threads only take a lit draw's normals to
view space and the flat pass's five view positions. `Batch::packed` is now laid out in draw
order by the front end (each command at a multiple of its stride) and grows without zeroing.
The layout change alone (new build, `GCN_PACKED_DECODE=0`) is the old frame rate (267-273).
Decoding in the vertex shader was not needed.

Exact: farm replay RAM at 300/600/900/1100/1300 and frames 895-905 identical to 408b694
with the deferred decode, with `GCN_DECODE_DEFER=0`, and with the switch off. On that
replay the transform takes 0.15 ms a frame with the packed decode against 0.81 without, so
the check covers the new path.

Swamp start, alternating builds:
- Unpaced (CPU 3x, 360 Hz), three rounds: 262-267 -> 322-324 fps; 30 s runs 312-314.
  Process 5.8 -> 2.9 cores.
- Paced at the user's settings.ini (360 Hz, CPU 4x, 3x, 16:9, per-pixel lighting, late
  frames at once), two rounds: 264-266 -> 323-343 fps at 1.00 game s per host s. Process
  5.7 -> 3.0 cores of 8.
- Per thread, paced: gx-transform x4 1.74-1.84 -> 0.20-0.24, gx-decode x3 1.02-1.13 ->
  0.59-0.64, gx-frontend 0.88 -> 0.55, unnamed (renderer/driver) 1.04 -> 0.63, guest 0.90
  -> 0.98.

The driver threads fell too. The likely reason is memory bandwidth: ~50 MB of InVertex a
frame at ~265 fps was ~13 GB/s written and read back.

## Next (2026-11-22, after the packed decode)

The guest (~1.0 core) now sets the pace; the front end is ~0.55 and the decode pool ~0.6.
1. Recompiler work on the guest: see the next section.
2. The guest not waiting at draw-done.
3. Fewer GL calls on the renderer thread (~0.6 with the driver).
4. A profile of the front end and the decode pool after this change: not taken yet.

## Recompiler step 3 (2026-11-22, gcn-recomp 1280d4d)

Guest thread profile (build-prof, swamp start unpaced, GCN_PROFILE_LINES + _CALLER, 20 s,
classed by a script from each sampled line's instruction word, totals only): 80% generated
code. Loads 25% (17 through non-stack registers, 5 through r1), stores 13%, calls 17% (call
lines with flush/reload ~10%, callee prologue/epilogue/entry loads ~7.5%, of which calls to
leaves of <=32 instructions ~3%), branches 8%, compares 5%, float arithmetic 9%. No r2 loads.
The GX command path on the guest thread is ~13% (cmd.cpp skim and display-list cache,
fifo.cpp gather-pipe lines and the partial-command buffer, std::vector inserts,
unordered_map hashing). The flat function profile is a long tail, as before.

Done, all exact (farm replay RAM at five frames and frames 895-905 identical to e8b82b0):
- `inline_leaves` in recomp/options.txt: 13,026 calls to leaves of <=32 instructions inlined
  (151k instructions; generated C 97 -> 109 MB, shrekxl.exe 36 -> 42 MB). Unpaced, three
  alternating rounds: 326.0-326.3 -> 329.9-331.1 fps.
- Indirect calls look the table up inline (call_fn), FCTIWZ without branches, the
  display-list map with a multiplicative hash: 329.9-331.1 -> 332.3 fps (three rounds).
- Tried and reverted: inline_leaves=64 (18,445 calls, 143 MB of C, a 63 MB exe):
  332.5-334.9 against 332.3-333.5 fps, within noise.
Total 326 -> 332 fps unpaced (+1.9%). The guest is still ~0.98 cores, so it still sets the pace.
Test note: the first speed run after each build came out ~235 fps with ~2.2 cores on
unnamed threads, whichever exe it ran; the runs after it were steady. Discard it.

## Next (2026-11-22, after recompiler step 3)

1. The GX command path on the guest thread (~13%): see the next section.
2. The guest not waiting at draw-done.
3. Generated code: no construct left above a few per cent. Loads through data registers
   are the game's own memory access. The call overhead that is left is in non-leaf calls
   (flush/reload and prologues), which inlining does not reach.

## The GX path on the guest thread (2026-11-22, gcn-recomp 53f42a7)

Profile of the guest thread after recompiler step 3 (build-prof, swamp start unpaced, 20 s,
8,031 samples): GX code ~15%. Largest items: the display-list map's lookup (xhash bucket
walk) 140 samples, bytes_check over the lists 92, the gather pipe's line copy into the FIFO
in RAM 62, the partial-command buffer's inserts and erase ~150 together, add_ref 46, the
skim's command loop ~150, the hand-over lock and condition variable ~140.

Done, exact (farm replay RAM at five frames and frames 895-905 identical, with GCN_DL_CACHE
hash and compare):
- each cache entry guesses the next list called (DlEntry::next), and the map is searched
  only when the guess is wrong;
- SkimOut::Ref holds a plain pointer instead of a shared_ptr copied per call; lists the
  cache drops go into the current chunk's keep list.
Unpaced, three alternating rounds: 331.1-333.5 -> 338.6-339.8 fps (+2%).

Tried and reverted:
- counting a referenced list as 16 bytes towards the 4 KB hand-over: 333.7-336.1 against
  338.6-339.8, with the guest waiting more (0.95-0.97 cores);
- notifying after the unlock in fe_submit and the front end's chunk-done: 338.6-339.8 both
  ways.
Not tried: a read offset for the partial-command buffer instead of erase. Its leftover is
under a line, and the cost seen is the per-completion calls, not the move. The FIFO copy
and bytes_check are work the hardware model needs.

## Next (2026-11-22, after the GX path)

Unpaced swamp start ~339 fps (264 this morning). The guest is ~0.98 cores and still sets
the pace. Its GX share is now mostly the per-command skim and the per-line FIFO work, which
must stay per line. Generated code has no construct above a few per cent.
1. The guest not waiting at draw-done (0.09 ms a frame now: small).
2. Fewer GL calls on the renderer thread (~0.6 cores with the driver): not the limit now.
3. Call overhead between generated functions: designed, not built (next section).

## Guest registers in C arguments: designed, not built (2026-11-22, gcn-recomp ada32d2)

The design: keep `fn_X(CPU* c)` for every entry that is not a direct call, and add an internal
entry per regcache'd function that takes and returns the registers crossing the call. Why it
was not built (numbers from the guest-thread profile after recompiler step 3, direct calls only):
- call lines with flush/reload were 3.2% of the guest thread, the callees' entry/exit 5.4%;
- a callee whose call tree can reach the interrupt poll, a helper or an indirect call needs
  every dirty register in the structure first, because an interrupt saves the context to
  guest RAM. That is 5.6% of the 8.6%, and no convention changes it while staying exact;
- the other 3.2% (callees whose whole tree is barrier-free, 5,182 of 13,265 functions) would
  gain less than inlining them, and raising inline_leaves from 32 to 64 (5,400 more such calls,
  1.6% of the thread by attribution) measured within noise;
- Win64 passes four arguments and returns one value in registers. A call crosses 11-17
  registers each way, so most would still go through memory.
Scripts: callkinds.py in the session scratchpad (totals only). Write-up in gcn-recomp
docs/diagnostics.md, "The recompiled code's speed".

## Universal shader (ubershader): done (2026-11-22, gcn-recomp 6707982)

One fragment shader draws any TEV key from a uniform, in the way Dolphin's ubershaders
work. A draw whose program is not built yet uses it, and the program is built in the
background (KHR_parallel_shader_compile, or a `gx-shaders` thread with a shared context).
Write-up: gcn-recomp docs/graphics.md, "The universal shader". Switches:
GCN_UBERSHADER=0|1|force, GCN_SHADER_THREAD, GCN_SHADER_DEFER, GCN_SHADER_NONCE (makes
the driver's own shader cache cold), GCN_GPUTIME.
- Exact with GCN_UBERSHADER=force against 53f42a7, on warm runs:
  - farm replay: RAM at 300/600/900/1100/1300, frames 895-905 and every 5th frame to 1300;
  - swamp start (level1_restart_ram, no replay, deterministic): every 10th frame to 900,
    and RAM at 300/600/900.
  The farm replay with an empty cache (draws switching from the universal shader to their
  programs mid-run) is exact too, on both the GL path and the thread path.
- This game's 134 cached keys use indirect stages (88), compare-mode combiners, EFB copies
  and 1-10 stages. None uses z freeze, a Z texture, dst alpha or palettes, so the
  depth/dual-source variants are built but not drawn.
- The desktop is an AMD RX 9070 XT. Its GL driver cannot build in the background: the
  completion query builds the program there and then, about 375 ms each when cold, and a
  shared context blocks the renderer while it builds. So when a query takes over 30 ms the
  renderer stops asking, draws the missing keys with the universal shader for the rest of
  the run, and the next start builds them.
- Frames over 50 ms, cache file aside:
  - driver cache warm: 0 before and 0 after, in both scenes (16 programs at the farm, 14
    at the swamp);
  - driver cache cold (GCN_SHADER_NONCE=1): farm 3 frames, longest 5.4 s, before; 2 frames,
    longest 3.5 s, after; swamp 3 frames, longest 4.5 s, before; 2 frames, longest 3.4 s,
    after.
  What is left is the driver building the universal shader for its first draw states,
  3.4 s once. Priming it at startup took 20.6 s and did not remove it, so it was dropped.
- GPU time at the user's 3x resolution: 1.36-1.39 ms a frame normal, 2.84 forced.
  Unpaced swamp fps is unchanged (base 336-337, normal 336-339, forced 338-339) because the
  guest sets the pace.
- Test notes: a cold or first run shifts the frame dumps by one after a seconds-long stall
  (frame 895 holds 896). RAM is unaffected. Compare warm runs.

## Fewer GL calls on the renderer thread (2026-11-22, gcn-recomp 8914de6)

Measured at the swamp start, unpaced, with GCN_GLSTATS (new: GL calls counted by entry
point, =2 timed). Write-up: gcn-recomp docs/graphics.md, "The renderer's GL calls".
Switches: GCN_GL_BATCH=0 (old path), GCN_GL_UPLOAD=0|1|2|3.
- Before: 328 draws and 3,118 GL calls a frame. 0.8 of the 0.9 ms in them was the two
  glBufferData uploads: 17.6 MB of packed vertices and 3.3 MB of indices. Every other call
  together came to about 0.1 ms.
- After: 2,009 calls a frame. The texture and sampler binds went from 1,475 to 344: the
  active unit is shadowed, units are bound in runs (ARB_multi_bind), and an empty unit
  keeps its sampler.
- The upload is now an unsynchronised map of a buffer kept at its largest size, with a fence
  per set. The copy runs at memory speed (about 28 GB/s) whichever way it is made, so the
  renderer thread stays at 0.37 cores. The driver's threads went from 0.24 to 0.21 cores
  (nine pairs of runs). The process went from 2.94 to 2.89 cores.
- Unpaced fps unchanged: 333-336 before, 332-335 after (the guest sets the pace). GPU time
  1.33-1.36 ms a frame in every mode.
- Not done, because the counts don't justify it: merging draws (one draw a frame follows
  another with no state change) and a uniform buffer (about 900 uniform calls, 40-50 us).
- Exact against 6707982 on warm runs: farm replay RAM x5 and every 5th frame to 1300, with
  GCN_UBERSHADER=force, and with GCN_GL_BATCH=0.
- Test note: a fence at the start of the frame made GCN_GPUTIME read 2.4 ms for 1.35, because
  AMD's driver submits at a fence. The fence now goes after the set's last draw.
- Left for later: the 0.75 ms copy only goes away if the decode writes into a mapped buffer
  or the GPU decodes from guest arrays. Also, gx::xfb_ram_hash is 7% of the renderer thread
  (it hashes the XFB at each present), which is not GL work.

## Vertex decode on the GPU (2026-11-23, gcn-recomp edf735a)

Write-up: gcn-recomp docs/graphics.md, "Vertex decode on the GPU". Switch: GCN_GPU_DECODE=0
(CPU decode as before), =1 (lit draws with normals stay on the CPU).
- Counts at the swamp start: 368k vertices a frame, all through the packed decode, 62% of
  them lit with normals. Their records were 2.2 MB a frame; the vertex arrays they index,
  merged by address per flush, 1.4 MB. The packed vertices uploaded were 17.6 MB.
- Now every such draw's records and array spans go to the GPU as raw bytes (3.5 MB a frame)
  and the vertex shader decodes them, lit normals included. The view positions for the
  z freeze plane, the first and last vertex, and the index lists stay on the CPU.
- Swamp start, unpaced, three alternating rounds: process 2.82-2.89 -> 2.01-2.04 cores;
  gx-decode 0.55-0.58 -> 0.06-0.07; gx-frontend 0.53 -> 0.42; renderer (main) 0.37 -> 0.23;
  gx-transform ~0.2 -> 0.06; driver threads 0.20 -> 0.27; guest 0.98 either way. fps
  336-339 -> 335-336 (guest-bound). Upload 0.74 -> 0.24 ms. GCN_GPUTIME 1.33 -> 1.56 ms.
  Draws 328 -> 828 a pass: 415 splits where the next model's arrays are elsewhere, 85
  where the vertex format differs.
- Decode paths this game uses: float positions (direct and idx16), s8 normals (shift 6,
  idx16), RGBA8 colour 0 (direct and idx8), s16/u8/s8 texture coordinates (direct and
  idx16), texgen rows from the position, the normal and coordinates 0-3. No colour 1, no
  binormals or tangents.
- Exact against 8914de6 on warm runs: farm replay RAM x5 and every 5th frame to 1300 (three
  runs; and with GCN_UBERSHADER=force, GCN_GX_SYNC=1, GCN_DECODE_DEFER=0, GCN_GPU_DECODE=0
  and =1); swamp start every 10th frame to 900 with RAM x3.
- Lessons: lit normals need sqrtf and 1/l rounded as the CPU rounds them. Plain GLSL put 30
  of 260 frames off. Midpoint tests in double precision were right in most frames, but on
  this AMD driver a few frames in a thousand (small 8x8-pixel blobs) came out otherwise, and
  different ones each run. 64-bit integer tests (umulExtended) are exact and the same every run.
- Test notes: the front end now idles and flushes ~32 times a frame (it was ~5), so the
  index scan is SIMD and the pool is woken only for big flushes. GX_SYNC runs write no RAM
  dumps, so exact.ps1 needs -until frame_01300.png there. A renamed exe has a cold driver
  shader cache.
- Left for later: one descriptor per draw inside a command (chosen by gl_VertexID) would
  take the draws back to 328 and likely most of the GPU time increase.

## Disable shading and Flat lighting (2026-11-23, gcn-recomp a9ea182)

The user asked whether Graphics > Flat lighting only turned off shading rather than the
models' changing brightness. It did: it counted every light at full strength from every
side. What lights a model here: GCN_LIGHTLOG over the farm replay shows one lit setup in the
whole run, colour channel 0 with material FFFFFFFF, ambient 0 and light 0 (the sun,
DBB628FF, clamped diffuse, no attenuation); the game never changes the light's colour. So a
model's brightness is N.L against the sun, which changes as it turns and moves, and with
every light at full strength each vertex got the sun's whole colour: Shrek as bright all over
as on his sunlit side, and yellow (frame 900 of the farm replay).
- Renamed Disable shading (same behaviour; settings.ini `lighting=no_shading`, and the old
  `flat_lighting=1` still loads as it).
- New Flat lighting (`lighting=flat`, GCN_FLAT_LIGHT=1): each light at 0.5, the middle of
  N.L's range. Shrek is evenly lit at about the average of his lit and dark sides, and his
  light no longer changes as he turns. Generic in gcn-recomp (gx::set_flat_light_level), so
  nothing here sets it.
- Not affected by either: the shadow-volume test (Shadows switch) and the sun-highlight
  sphere map (Sun highlights switch), which the game adds on top.
Farm replay with both off: RAM at 300, 600, 900, 1100, 1300 identical to before.

## Disable input buffering (2026-11-23, gcn-recomp 5f6390d)

Emulation > Disable input buffering (src/options.cpp, key `disable_input_buffering`, off by
default). On, it leaves the jump state's two update counts (80294EE0, 80295EE8, recomp/
steps.txt) unscaled with step_set_site_scaled, so the jump checks for the ground on its next
frame as the game counts it, and above 60 FPS a jump pressed just after landing is cut to a
short hop again ("Short hop right after landing" above). The 400 Hz limit on late frames
shown at once is unchanged either way. The user recommends leaving it off.
- It is a logged switch: its state is in the input log (`option <poll> disable_input_buffering
  <0|1>`) and a replay sets it from there. A log without the line (all logs before today)
  replays with it off whatever settings.ini says.
- Level 1 start (level1_restart_ram.bin), 360 Hz, CPU 8x, unpaced, A held 180 frames at 1200,
  1495 (just after the first landing, ~1488) and 1800: off 2.44, 2.44, 2.44; on 2.44, 1.26,
  2.44.
- A run recorded with it on (GCN_OPTIONS=disable_input_buffering=1) replays the 1.26 hop and
  RAM identical at frame 2200, with GCN_OPTIONS=...=0 at replay time too (the log wins). A
  copy of that log changed by hand to start off and switch on at poll 9000 gives the same.
- Farm replay (no option lines) with it off, and with it forced on: RAM at 300, 600, 900, 1100,
  1300 identical to before.

## Cheat menu scrolling at high frame rates (2026-11-23, recomp/steps.txt)

The user: at the top or bottom of the cheat menu (pause menu > Cheat Menu, 7 entries shown 4 at
a time) the list scrolls far faster above 60 FPS. Found with the watch build from the farm
(farm_restart_ram.bin; GCN_INPUT 600 START, 660 SU, 720 A, 800 SD held): GCN_STORE_HIST over the
slide (832-848) against the still list (862-878), then GCN_STORE_HIST_PCS. The menu object
(0x8137BB40 in that run at 60 Hz, 0x8137B960 at 360 Hz) holds:
- +0x20 the cursor, +0x2C the top row shown, +0x3C the slide's direction (-1 or 1), +0x40
  the slide's offset in pixels;
- 80202260/80202268 start a slide at -17; 80202BEC (an integer add of 17 * direction)
  steps it each frame, and it wraps at a row (51) as the top row moves on. Held at the end of
  the list it keeps sliding: three rows in 9 frames at 60 Hz.
- The cursor's repeat was already timed: first step at the press, the next 20 frames later,
  then every 6 (at 360 Hz 120 and 36). Only the slide counted frames, so at 360 Hz it ran six
  times as fast.
Fix: 80202BEC listed in steps.txt (`A`, an integer step taken on the frames a 60 Hz frame
ends). At 360 Hz the three rows now take 54 frames (60 Hz: 9), 17 pixels every 6 frames; the
cursor from the 4th entry to the 7th 31 frames (60 Hz: 6). The step is in the list code, so any
menu that slides with it is covered; the pause menu and its Options (two entries) do not slide.
Farm replay: RAM at 300, 600, 900, 1100, 1300 identical to before.
Test note: menu navigation from a save state can save to the memory card (a cold boot run
pressing START through Game File made a new file and saved it). Run such tests from a scratch
working directory with its own saves/ and settings.ini, never build/.

## First-boot screen and presets (2026-11-23, gcn-recomp fdacc72)

The first launch (no settings.ini yet, or no usable disc) shows a screen before the game: the
disc (file dialog, typed path or dropped file, checked against GS9E6S, saved as
`[general] image=`), a note that F1 opens the options menu, and the presets below or Custom.
The options menu has the same choice above its tabs. This game's presets (src/options.cpp):

| Setting | Original Game | Modern PC |
|---|---|---|
| Internal resolution | 1x (640x480) | 3x (1920x1440) |
| Aspect ratio | 4:3 | 16:9 |
| Per-pixel lighting | off | on |
| Anti-aliasing | off | FXAA |
| Flat lighting | off | off |
| CPU speed | 1x | 4x |
| Refresh rate | 60 Hz | 144 Hz |
| Unlimited framerate | off | off |
| Show late frames at once | off | on |
| Shadows, Sun highlights | on | on |
| Input buffering | off | on |

Window mode, V-Sync and Show FPS are left to the player. Any other combination is Custom
(the user's own settings.ini, at 360 Hz and CPU 8x, reads as Custom).
Tried from empty scratch folders, never build/: the screen found rom/game.iso and marked it
right; clicking Modern PC applied it (the window took the 16:9 shape) and saved it; Start
saved the image and booted the game; the next start went straight to the game with the
options menu showing Modern PC. A settings file naming a file that is not the disc showed the
screen with the reason and Start disabled, and GCN_PPL=0 there made it Custom. Browse opens
Windows' file dialog filtered to disc images. Farm replay: RAM at 300, 600, 900, 1100, 1300
identical to before.

## Flat lighting only, and Input buffering turned round (2026-11-23, gcn-recomp 8e1c51c)

After trying them the user asked for two changes.
- Disable shading removed: Flat lighting is the one switch. settings.ini files with
  `flat_lighting=1` (before today) or `lighting=no_shading` (today) load as Flat lighting;
  frame 900 of the farm replay is identical to the bit from either and from GCN_FLAT_LIGHT=1.
- "Disable input buffering" is now **Input buffering** (key `input_buffering`), the other way
  round: on (the default, and Modern PC) applies the steps.txt jump fix; off counts the jump
  per frame as the game does and brings back the short hops above 60 FPS (Original Game, at
  60 FPS where the two are the same). The user meant it this way from the start.
- The old key is an inverted alias (menu::add_toggle_alias in src/options.cpp), for both
  settings.ini and input logs: `disable_input_buffering=1` saved today loads as Input
  buffering off -- what it did when saved -- and a log line `option <poll>
  disable_input_buffering 1` replays as `input_buffering 0`. A file with both keys keeps
  `input_buffering`. Logs from before today have no line and replay with the default, on: the
  fix, as they always did.
- Note: the user's build/settings.ini has `disable_input_buffering=1` (saved 07:56 today), so
  it now opens with Input buffering **off**, the short-hop behaviour it had today. Turn it on in
  Emulation to get the fix. The file was left as it is.
Checked (level 1 start, 360 Hz, CPU 8x, A held at 1200, 1495, 1800): no key 2.44 x3; the
user's settings 2.44, 1.26, 2.44; both keys 2.44 x3; today's log recorded with Disable input
buffering on replays the 1.26 hop to the same RAM (D9946276...), as does the copy switched at
poll 9000; a new log records `option 0 input_buffering 0` and replays to the same RAM. A
settings file saved yesterday as Modern PC (`disable_input_buffering=0`) still shows Modern PC.
Farm replay RAM x5 identical, with the user's settings and with none of the keys.

## Stutter while running round a level, and a Shader compilation option (2026-11-23, gcn-recomp 7f9761c)

The user saw obvious stutter running round each map on the RX 9070 XT and asked whether it
happens with no shaders, and for a choice of shader compilation in the options menu.

**What it was.** Their video (Replay 2026-11-23 07-58-45, the swamp's level entered from the
map and run through) has four freezes of 266-800 ms and about 30 of 17-50 ms; the window's
title stopped updating through each, so nothing was presented. Replaying the logs recorded
with it (saves/inputs/20261123-0758*, from a scratch folder) paced at their 360 Hz: with the
driver's own shader cache warm there is no stutter at all; with it cold (GCN_SHADER_NONCE=1,
as after an update that changes the shaders -- edf735a changed the vertex shader, which every
program links with, so their first runs today were cold) there were 11 freezes of 290-920 ms
in play, each at the first draw of a program, even though shaders.bin had all 36 and they had
been compiled at the start. AMD's GL driver builds a program again at its first draw in each
draw state: vertex layout and primitive, colour mask, blend. Compiling at the start did not
cover that. Details in gcn-recomp docs/graphics.md, "Warming programs".

**What changed (gcn-recomp).**
- shaders.bin keeps each program's draw states (record revision 1; the old file is converted
  in place on first start, keeping its keys). Compile shaders at start builds every program
  and then *warms* it in each state with an empty draw, with a progress screen ("Compiling
  shaders, N of M") if it takes more than a quarter of a second.
- On a driver that builds where a program is used (learned once and kept in shaders.bin's
  header), Hybrid draws a program only in states it was warmed for; anything else goes to the
  universal shader for the session and is warmed at the next start.
- Options menu, Graphics tab: **Shader compilation** -- Synchronous, Hybrid (universal
  shader; default), Exclusive (universal shader) -- and **Compile shaders at start** (on).
  Not in the Original Game or Modern PC presets: neither changes the picture, and the
  user's settings.ini, which has neither key, keeps the defaults. GCN_UBERSHADER overrides
  the mode for a run.
- Paced replays of a log that starts at an in-process restart (every log after a level
  load) used to sit for minutes before the first frame; they now pace from the restart.

**Measured** (the video's route, paced at 360 Hz with the user's settings, frames over 20 ms in
play; the start is the time before the first frame):

| run | frames over 20 ms in play | start |
|---|---|---|
| before, driver cold, the user's 36-key shaders.bin | 11, each 290-920 ms | 15 s |
| after, driver cold, the same keys with their 51 draw states | none | 34 s (progress shown) |
| after, driver warm | none | 85 ms |
| no shaders.bin, driver cold (before and after) | none in play; 3.3 s under the loading screen | 1.7 s |
| no shaders.bin, driver warm | one of 56 ms as the level starts | 15 ms |
| the start after that | none | 82 ms |

The loading screens (1-2 s guest frames) and one 58 ms guest frame on the way to the waterfall
are the game's own: in every run, warm or cold, before and after.

Exact: farm replay RAM at 300, 600, 900, 1100, 1300 and frames 895-905 identical to the build
before in Synchronous, Hybrid (with and without the driver flag, from an empty cache, from the
user's old-format file), Exclusive (by GCN_UBERSHADER and by settings.ini), with Compile shaders
at start off, and with the driver cold.

Note for the user: the first start after this update (or after a graphics driver update) shows
the compile screen for as long as the driver takes (about 0.4 s per program and per draw state
cold: 34 s for 36 programs and 51 states); later starts take well under a second. Their current shaders.bin
is the old format and is converted on the first start; it holds no draw states yet, so that
start warms nothing and the run records them.

## The controller read nothing after the shader compile screen (2026-11-23, gcn-recomp 228af7e)

After 7f9761c the user's pad did nothing; only the keyboard worked. SDL reports a pad
plugged in before the start as an arrival event at the start, and the frontend opens the
controller on it; the new compile screen polled SDL's queue first and dropped it. With
Compile shaders at start off the pad still worked, which is what showed it. The compile and
first-boot screens now queue such events again when they end. Checked with the Xbox 360
controller plugged into this PC (`[input] controller: ...` in the log): opened after a warm
start, after a 35 s cold compile screen, and with Compile shaders at start off. Farm replay
RAM x5 and frames 895-905 identical.

## Anisotropic filtering (2026-11-23, gcn-recomp 3f2225e)

Graphics tab, Anisotropic filtering: Off (the default), 2x, 4x, 8x, 16x; `GCN_ANISO=<level>`
for one run. It goes on the samplers the game minifies linearly; point-sampled textures and
EFB copies are left alone (gcn-recomp `docs/graphics.md`).

Presets: Modern PC now names 16x and Original Game names off. A settings.ini saved as Modern PC
before this has no `anisotropic_filtering` line; such a file takes the value of the preset it
matches in everything else, so it still reads as Modern PC (now with 16x) and not as Custom.
Checked with a copy of a Modern PC file without the line: the menu shows Modern PC and 16x.
The user's own settings.ini (8x CPU, 360 Hz) is Custom and stays Off.

Looked at in the farm replay at frame 900 (3x internal resolution): at 16x the far path,
grass and the cobbled wall seen edge-on keep their detail where Off blurs them; elsewhere the
picture is the same. Exact: farm replay RAM at 300, 600, 900, 1100, 1300 and frames 895-905
identical to 228af7e with the default (Off); at 16x the RAM is identical too and the frames
differ, as they should.

## A cheaper check of the XFB in RAM (2026-11-23, gcn-recomp 299667b)

At every GX present the render thread checks the framebuffer's RAM, so that a frame the CPU
drew there later (a movie) can be told from the stale bytes a load leaves (gcn-recomp
`docs/graphics.md`, Frames the CPU draws). The runtime records no guest stores to RAM, so every
byte must still be read; the hash is now `bytes_check` (CRC32C lanes) instead of a serial
multiply-xor. Timed alone on 614 KB frames out of cache: 93 us -> 12 us a present, about 0.03
-> 0.004 cores at the swamp start's 321 presents a second. The whole-thread figure on the swamp
start (GCN_TIMESCALE=0, CPU 3x, VI 6x, 28 s) is within run-to-run noise: gx-frontend 0.45 cores
before, 0.44 and 0.45 after; fps 325 before, 321 and 321 after.

Exact: farm replay RAM at 300, 600, 900, 1100, 1300 and frames 895-905 identical to 228af7e.

## A Controls tab in the options menu (2026-11-23, gcn-recomp ab29cb4)

F1, Controls: one binding per GameCube input for the keyboard and for the controller, deadzone
sliders for both sticks, the trigger click point, and Reset to defaults (gcn-recomp
`docs/diagnostics.md`, Controls). The defaults are the mapping the frontend always had, so
nothing changes for a player who never opens the tab; this project gives no defaults of its
own. Saved under `[controls]` in settings.ini, only what differs from the defaults, and left
out of the presets, so rebinding never turns Original Game or Modern PC into Custom. The menu
is now navigable with the controller (D-pad or left stick, A, B), and Back+Start opens and
closes it.

Checked here, in a scratch working folder with its own settings.ini and saves/ (the real card
and settings.ini unchanged, card sha1 974c05fd...): the tab drawn with the Xbox 360 controller
named; keyboard A rebound to V by clicking the cell and pressing V, written as
`keyboard_a=V`; in the game X then pressed nothing and V pressed A (the input log shows one A
press, during the V); after a restart the tab still showed V; Esc during a capture left the
binding as it was; Reset to defaults brought back X and removed the section. Not checked by
hand: pressing the controller itself (rebinding one of its buttons, moving through the menu
with it, Back+Start) and unplugging it, which need someone at the pad. The controller mapping
was checked instead on an SDL virtual controller: the defaults give the old mapping's pad state
over 200,000 random states, and swapped buttons, a reversed stick, a shoulder button on L, a
moved trigger click and a key on the C-stick each did what they should.

Exact: farm replay RAM at 300, 600, 900, 1100, 1300 and frames 895-905 identical to 299667b,
with the default bindings and with a settings.ini that moves many of them (the input log
records the pad after the bindings).

## Parts of a GPU-decoded command (2026-11-23, gcn-recomp 055614f)

Write-up: gcn-recomp docs/graphics.md, "Parts of a command". Switch: GCN_GPU_DECODE_MERGE=0
(one part a command, as in edf735a).
- A command can now hold draws that decode alike but read other arrays (the next model
  under the same state): the shader finds each vertex's part in a table in Batch::raw.
- Swamp start, unpaced, the same exe with and without the switch, three alternating rounds:
  draws a pass 828 -> 413 (the 85 left are vertex-format changes), glUniform4iv 938 -> 523,
  process 1.98-2.01 -> 1.92-1.95 cores, renderer 0.18-0.21 -> 0.17-0.18, driver threads
  0.22-0.26 -> 0.21, fps unchanged (guest-bound).
- GCN_GPUTIME unchanged, 1.57-1.60 vs 1.57-1.67 ms: the draws were not what cost the GPU.
  The decode's extra GPU time is the lit normal's exact sqrt and reciprocal: 1.38 ms with
  the CPU decode, 1.37 with GCN_GPU_DECODE=1 (lit normals on the CPU), 1.58 with all on
  the GPU. A cheaper exact test (an fma residual instead of integer products) is the place
  to win it back.
- Exact against ab29cb4 (warm): farm RAM x5 and every 5th frame to 1300, twice, with
  GCN_UBERSHADER=force and =0 (Synchronous), GCN_GPU_DECODE_MERGE=0, GCN_GX_SYNC=1; swamp
  start every 10th frame to 900 with RAM x3.

## MSAA (2026-11-23, gcn-recomp 84316a2)

Write-up: gcn-recomp docs/graphics.md, "MSAA"; diagnostics.md for GCN_MSAA and GCN_MSAA_AT.
- Graphics tab: **MSAA** (Off, 2x, 4x, 8x) under Anti-aliasing (FXAA), saved as
  `graphics.msaa`. The two combine: MSAA smooths geometry edges in the EFB, FXAA then works
  on the resolved frame on its way to the window and softens alpha-tested edges MSAA misses.
- Presets (src/options.cpp): Original Game off, Modern PC 4x (its help text says so). A
  settings.ini without the line takes the preset it otherwise matches: a Modern PC file
  loads as 4x and still shows Modern PC; a Custom one (the user's: CPU 8.0) stays off.
- What this game copies from the EFB: three full-frame copies a frame, the shadow counts as
  RG8 and GB8 (colour, averaged at edges by the resolve) and the display copy. No depth
  copies and no copy write-backs, so the depth resolve (nearest sample) and the write-back
  resolve (sample 0) are not exercised here.
- GPU (GCN_GPUTIME, level start, 3x internal resolution, unpaced): off 1.58 ms, 2x 2.12,
  4x 2.45-2.75, 8x 3.0; fps ~320-326 in all (guest-bound).
- Shader stutter: AMD's driver builds again per sample count, so the cache records it per
  draw state and the start warms each state at its count. Driver cold (GCN_SHADER_NONCE=1),
  the swamp route paced: no renderer frame over 20 ms in play, off or 4x (the 9 over 20 ms in
  each are the guest's: two level loads and the game's own 58 ms frame); start 47 s off, 69 s
  with the route's 4x states as well; driver warm, 227 states in 75 ms. A first-ever switch
  to 4x mid-run with the driver cold holds the window 12.8 s (the universal shader's 16
  states); warm, milliseconds.
- Exact: farm replay RAM x5 and frames 895-905 identical to 055614f with the user's settings
  (MSAA off). With 4x: RAM identical on the farm replay (x5), the swamp route (x8) and a
  route from 20261119-000232 with the pause book and a level transition (x5); frames differ
  only along edges (0.4-0.55% of pixels by more than 32 at most). A switch at frame 600, off
  to 4x and 4x to off (GCN_MSAA_AT), gives the frames and RAM of a run at the new setting.
- Screenshots (not committed): off against 4x at the farm, frame 900, arch, fence and the
  shadows on the deck; the pause book and a transition frame, the same but for edges.

## GL ES checked on the desktop (2026-11-23, gcn-recomp 20ca4e5)

Write-up: gcn-recomp docs/graphics.md, "GL ES"; diagnostics.md, "GL ES on the desktop".
- `ninja shrekxl_gles` builds the desktop exe with the GL ES renderer (Android's), on the
  RX 9070 XT's ES 3.2 context. Run it from its own working folder: its shader cache holds ES
  programs and binaries.
- Farm replay (`farm_restart_ram.bin`, 20261119-033636), warm caches, against the desktop
  build: RAM x5 identical. Frames 895-905 had differed on 41% of pixels (ES left out the
  sampler LOD bias, so other mips on the walls and grass); with the bias in the shader they
  differ on 0.01-0.26%, sparse dots where the beam at the right edge and the surface behind
  it are at nearly one depth (ES makes depth from the scaled z). A desktop build given ES's
  depth path and no bias drew the ES frames exactly.
- The same on ES as on desktop, apart from those dots: MSAA 4x, anisotropic 16x, the
  universal shader, all four upload modes. With GCN_GL_NO_EXT hiding dual-source, clip
  distances, anisotropy, buffer storage and parallel compile: same RAM and frames.
- A cold first ES run at a new MSAA count does not match a warm one (as on desktop: compare
  warm runs only). ES start from 38 program binaries: 16 s (AMD's ES loads each in ~0.4 s).
- Desktop exe unchanged: RAM x5 and frames 895-905 identical to 84316a2.
- Not checked: the Android build (no NDK on this PC), a real device, the eye paths.

## Texture packs: dumping and custom textures (2026-11-23, gcn-recomp eab012e)

Write-up: gcn-recomp docs/graphics.md, "Texture packs" (with how a player makes a pack);
diagnostics.md, "Texture packs".
- Graphics tab: Dump textures, Load custom textures, Prefetch custom textures, all off by
  default and live. Folders are `textures/dump/<disc ID>/` and `textures/load/<disc ID>/`
  in the working folder (`build/` for this project's desktop build, which `build*/`
  ignores; `/textures/` is ignored as well). The ID is the disc header's, read at boot.
- Names as Dolphin's (`tex1_{w}x{h}[_m]_{xxh64}[_{tlut xxh64}]_{fmt}`, `$`, `_mipN`), from
  Dolphin's rules as remembered; no Dolphin dump of this game was compared, so whether an
  existing Dolphin pack for it matches is untested.
- Farm replay (`farm_restart_ram.bin`, 20261119-033636), warm caches, against 20ca4e5:
  - both off: RAM x5 and frames 895-905 identical (twice);
  - dumping: RAM and frames identical; 177 textures dumped, 1,093 files with mips,
    5.0 MB; the writing (two worker threads) ~1.4 s over the run; the front end's texture
    time 170 ms off against 172 and 178 ms dumping, within noise;
  - loading, from packs a script made of that dump in a scratch folder (all 177 textures
    4x nearest; the same recoloured; the recoloured with 56 files broken and 40 mips of the
    wrong size): RAM x5 identical in each. The 4x pack draws frame 900 within 2/255 on
    average of the original; the recoloured one shows its colours throughout (screenshot
    viewed, not committed); the broken one falls back for the 56, without a crash.
    Prefetch draws the same frames as loading on demand;
  - toggles (GCN_TEXPACK_AT): loading on at frame 700 gives the frames of a run with it on
    from the start; off at 600 gives the original frames; RAM identical.
- `shrekxl_gles`: RAM identical with loading and dumping on, the same 1,093 files dumped,
  replaced frames within ES's known depth-tie dots (0.03%) of desktop's.
- Not checked: Android (no NDK), a real Dolphin pack for this game, packs with DDS (not
  read).

## Sampler key fix (2026-11-24, gcn-recomp fae047f)

Write-up: gcn-recomp docs/graphics.md, "One sampler per set of parameters".
- get_sampler's 32-bit key kept 2 bits of max LOD and 2 of the level count; textures that
  differed only there shared a sampler. Seen on the farm replay (temporary logging, not
  committed): ~10 wrong binds a frame; an 8x8 (4 levels) and a 4x4 (3 levels) given max LOD
  7 and 6 (hidden by their last level), and a 512x512 (10 levels, max LOD 9) given 5.
- No pixel changed: farm frames 895-905 and every 5th to 1300 (260), and 135 frames
  (4000-5500, every 25th) of the 20261120-022908 replay, where the 512x512 was bound wrongly
  ~115 times a frame (that replay parts from its recording at frame 1474 but runs the same
  every time). The 512x512 would have to be drawn below 1/32 of its size to show it.
- RAM x5 as eab012e/20ca4e5; two runs after agree; the same with GCN_UBERSHADER=force,
  MSAA 4x, and shrekxl_gles. shaders.bin byte-identical over the runs.

## Texture packs: DDS files and interlaced PNGs (2026-11-24, gcn-recomp 2958a4e)

Write-up: gcn-recomp docs/graphics.md, "Texture packs"; diagnostics.md (GCN_DDS_CHECK).
- DDS (legacy or DX10 header): BC1-BC3, BC7, RGBA8/BGRA8; mips from the file. Compressed
  upload where the GL has S3TC / BPTC (both on the RX 9070 XT, desktop and ES), else decoded
  on the worker threads. A name with both .dds and .png uses the DDS. PNG reader: Adam7.
- GCN_DDS_CHECK over a pack of random blocks: BC7 equal to the GPU's sampling in 13.4M
  texels; BC1-BC3 within 2-3. AMD's glGetTexImage decodes BC2/BC3 unlike its sampler (BC1
  three-colour rule, 4-bit alpha x16, some BC3 alphas /7), so the check samples instead.
- Farm replay, warm caches: off identical to fae047f (RAM x5, frames 895-905). A 4x DDS
  pack made by script from the dump (scratch folder only; 177 textures over all six formats,
  about half with mips): RAM identical; frame 900 2.6/255 from the original on average
  (the PNG pack 2.0); CPU-decoded vs compressed, 1 pixel over 8; prefetch same frames; a
  recoloured PNG beside each DDS: the DDS's frames; 59 broken DDS: their PNGs, no crash.
  shrekxl_gles: RAM identical compressed and with S3TC/BPTC hidden; frames within the ES
  depth-tie dots of desktop's. Screenshot compared, not committed.
- Unit tests (scratch): 60 interlaced PNGs and 24 DDS files exact against reference decoders;
  broken and fuzzed files refused without a crash.

## Texture packs against Dolphin 2609b (2026-11-24, gcn-recomp 875301a)

Write-up: gcn-recomp docs/graphics.md, "Checked against Dolphin". The user's Dolphin
(`Dolphin Emulator/`, now in .gitignore) ran only with scratch user folders (`-u`, own
ini files; the user's Dolphin settings untouched), booting rom\game.iso with no input,
OpenGL backend; ReShade has no hook DLL in that folder and did not load.
- Names: boot to title, 30 textures each, 29 identical; to the idle demo (Dolphin 330 s,
  ours to frame 24,000) 1,258 of our 1,259 files (205 textures, 1,053 mips) match by name.
  The odd one is a 4-bit texture at address 0 on frame 1 (1024x1024 ours, 512x512 Dolphin's:
  texture unit registers before the game sets them). Dolphin's other 86 textures come from a
  later part of the demo our run did not reach. No paletted textures in either, so the TLUT
  hash is still unchecked against Dolphin.
- Dolphin's dump as our pack: 1,827 files indexed, 49 found on the farm replay, RAM x5
  identical; 232 read booting to the demo.
- .dds and .png of one name: Dolphin draws the first in path order (DDS beside its PNG; a
  PNG in an earlier-sorting folder wins; the ID folder before the 3-character one). Ours
  always took the DDS; now the same rule (checked in our build on the same packs).
- Dolphin loads BC1-BC3, BC7, RGBA8/BGRA8 DDS, PNG and interlaced PNG; not BC4/BC5/BC6H.
- Farm replay off: identical to 2958a4e. Dumps from both emulators stayed in scratch folders.

## Game-file list scrolling at high frame rates (2026-11-24, recomp/steps.txt)

The user: on the profile screen (title > Press Start > Game File) the list's scroll animation
runs too fast above 60 FPS; how fast the cursor reaches the top or bottom is unchanged (video
Replay 2026-11-24 16-57-16, log saves/inputs/20261124-165602).
Route used (scratch working folder with a copy of the card, never build/): that log's
restart_ram.bin, then GCN_INPUT 120 START, 170/210/250 SD, 290 A (Quit), 340 SL, 380 A (Yes),
560 START (title) -> Game File by ~580; SD at 680, 740, 800, 860 (the list scrolls from the
fourth press), SD held 940-1030, SU held 1100-1250. At 360 Hz the same frames x6.
- Watch build, GCN_STORE_HIST 860-872 (scroll) against 890-902 (still): the rows' sites
  80205DFC..80205E28 and 80205E44, 80205E84 ran on the slide's frames only. The list (at
  0x807A5FC0 in these runs, at both rates) is a second copy of the cheat menu's list code:
  +0x68 the slide's offset (-17, -34, -51, then 0 as the top row at +0x6C moves on), +0x70 its
  direction, +0x74 the cursor, and the same code, the add at 80205E7C. The
  cheat menu's slide (80202BF4) never runs on this screen, nor this one in the cheat menu.
- Fix: 80205E7C in steps.txt (`A`, an integer step).
- Measured (release build, GCN_WATCH on the list's fields; 6 row moves): 60 Hz, offset
  non-zero 18 frames; 360 Hz before, 18 frames (3.0 frames of 60 Hz time: six times as fast);
  after, 78 frames (13.0 of 60 Hz time; the first 17 pixels last 1-6 frames, by where the
  integer step falls). The cursor's repeat was the same before and after at 360 Hz: first
  move at the press, next 20 frames of 60 Hz time later, then every 6, as at 60 Hz.
- Not changed: 802053DC, a timer at +0x50 that the list takes 1/60 from each frame (0.333
  down to 0.2) while a flag at +0x7C is set. It looked like a step, but listed in steps.txt it
  held the cursor still while Down or Up was held at 360 Hz; left alone, the cursor and the
  flag already keep their 60 Hz timing.
- Other menus: the lists that scroll are the cheat menu (80202BEC) and this one. The pause
  menu, its Options, the Save Game prompt (Yes/No) and the mission book's contents show every
  entry at once.
Farm replay: RAM at 300, 600, 900, 1100, 1300 identical to the baseline (gcn-recomp 875301a).

## Sound: surround sends and the 5 ms fold (2026-11-24, gcn-recomp 21cd51d)

The user: against Dolphin the sound "does not sound right ... in terms of echo and audio
direction". Their recordings (Videos\emulated_*.mp4, recompiled_*.mp4) carry three audio
tracks each, all digital silence (-91 dB), so the comparison was made from dumps instead:
Dolphin 2609b (DSP HLE, as the user runs it; their config also has DPL2Decoder on and Cubeb
to headphones, which act after the DSP) with [DSP] DumpAudio in a scratch user folder, and
our GCN_AIDWAV, both cold-booted with no input to the logos, movie and idle demo.
- The DSP ucode is AX with hash 07F88145 (iram 0x1F20 bytes), one of Dolphin's later
  GameCube versions. Its command lists: 00 setup, 07 set main L/R from the buffer 0E uploaded
  the surround to the frame before, 02/03 the voices, 12 compressor (threshold 0x8000, 10
  release frames), 0E output, 0F end. No aux commands: AuxA/AuxB sends go nowhere.
- Mixer-control words seen (voice-frames over 5 minutes): 16B7 106k (all nine buses), 0633
  26k (L/R and the aux L/R), 0000 22k, 1084 15k (the three S buses only), and 1295 / 14A6
  (one side and S). Each word's bits are exactly the buses with non-zero volumes, in the
  later layout. gcn-recomp read them in the 2001 layout: 16B7, 1295, 1EFF, 37BF, 3FFF lost
  their main S, so the S bus that 07 folds into both channels 5 ms late was mostly missing.
- Every voice has ITD on with zero shifts; not modelled, as in Dolphin.
- Before/after against Dolphin, the same 25 s of demo (60 Hz, CPU 1x, 0.82 sample
  correlation): L-R +1.77 / +5.09 / +1.84 dB, correlation 0.764 / 0.549 / 0.767, side/mid
  -8.4 / -4.4 / -8.5 dB, 5 ms autocorrelation 0.38 / 0.17 / 0.39 (Dolphin / before / after).
  The intro movie's audio was already identical to Dolphin's. Whole demo passes: Dolphin's two
  measure the same (correlation 0.823, side/mid -9.9 dB, 5 ms 0.19); ours differ pass to pass
  (after: 0.77-0.84, -9.0 to -10.5 dB, 0.22-0.23 at 60 Hz; 0.72-0.82, -7.5 to -9.6 dB,
  0.29-0.32 at 360 Hz / CPU 8x), so the game's sounds themselves differ there. Not chased.
- Farm replay (RAM at 300, 600, 900, 1100, 1300; frames 895-905): frames identical; RAM
  differs only in the depop words (41-49) of the parameter blocks at 0x80469100 + n*0xEC,
  which the DSP writes on hardware and in Dolphin. That replay's sound is 0003 voices only and
  came out sample for sample the same.

## Surround option and what the user's Dolphin plays (2026-11-24, gcn-recomp 09053aa)

- The user's Dolphin (2609b, [DSP] Backend Cubeb, Volume 100; [Core] DSPHLE True,
  DPL2Decoder True, DPL2Quality 0): Dolphin decodes DPL2 only with the DSP on LLE
  (ShouldUseDPL2Decoder = DPL2Decoder && !DSPHLE; the box is greyed out under HLE), so it
  plays plain 16-bit stereo through cubeb to the default endpoint. Windows' per-app records
  show it and shrekxl.exe both on the Realtek line-out ("Speakers", shared mix format 2 ch
  48 kHz float). Whether a spatial format (Windows Sonic / Atmos / DTS, all listed as
  available) is switched on there could not be read from the registry.
- The game's sound mode: SRAM flags 0xAC in the user's Dolphin, 0x2C in gcn-recomp; the
  stereo bit (0x04) is set in both. Every command list seen folds the surround bus into L/R
  in phase (0x07); none uses the opposite fold (0x11) or the Pro Logic II mixer bit (0x4000).
- gcn-recomp now has Emulation > Surround: Off / Pro Logic II (default Off, no preset). To
  sound as the user's Dolphin does, leave it Off. Farm replay identical to 21cd51d with it off
  and on.
- A loopback capture of Dolphin's output was tried on the line-out and was useless (other
  audio was playing there); it also played the game on the user's device for ~5 minutes.
  Test runs since go to the idle monitor endpoint (GCN_AUDIO_DEVICE="3 - Dell AW2521H (AMD
  High Definition Audio Device)").

## Input latency (2026-11-24, gcn-recomp ee3589e)

Measured with `GCN_LATENCY` (gcn-recomp `docs/diagnostics.md`, "Input latency"). Test: the farm
(`farm_restart_ram.bin`), `GCN_INPUT` START at 1500 opens the pause menu, then DOWN every 400
frames (every 40 at 60 Hz). Each DOWN moves the highlight from CONTINUE to MISSION BOOK. The
world behind is paused, but the highlight pulses, so the whole-picture check changes on every
frame. Frame dumps (present 2985-3060) show the highlight move in the guest frame after the
poll (k = 1). Medians of 13-16 presses, in ms from the frontend setting the pad, with the
range in brackets:

| setting | poll | display copy | SwapBuffers returns | GPU done | fps |
|---|---|---|---|---|---|
| 360 Hz, V-Sync off (the user's) | 0.6 (0-2.3) | 2.2 (1.9-4.8) | 3.0 (2.4-5.4) | 4.6 (4.1-6.9) | 354 |
| 360 Hz, V-Sync on | 0.6 (0-2.3) | 3.1 (1.1-4.1) | 5.4 (2.8-11.0) | 6.8 (4.3-12.5) | 357 |
| 60 Hz, V-Sync on | 4.3 (0.9-6.4) | 16.1 (15.9-16.3) | 16.7 (16.4-16.9) | 18.5 (18.1-18.7) | 60 |

Before the pad is set, a press waited on average 1.4 ms at 360 Hz and 2.3 ms at 60 Hz. After
gcn-recomp ee3589e it waits 0.9 ms and 1.1 ms, with the frame rate unchanged. Everything after
the guest's copy is the host's: 0.6 ms of CPU and 1.6-2.4 ms of GPU. V-Sync on adds about 2 ms
(the driver holds a frame). The rest is the game: up to half a field until the SI poll, then
the game's own frame. No queue holds a frame at these settings, so a glFinish or fence
option would only move the wait. None was added.

Dolphin was not timed live, since that needs synthetic input on the desktop or a capture
device. From the user's config (Vulkan, dual core, Immediately Present XFB on, V-Sync at its
default off): it presents at the display copy as this port does, and it reads the host's
input at the SI poll. The game's part (poll to changed frame, k = 1) is the same code in
both. What Dolphin's GPU thread and Vulkan present add was not measured.

Replay check: farm replay (`--replay=saves/inputs/20261119-033636`), RAM at frames 300, 600,
900, 1100 and 1300 identical to gcn-recomp cec5776.

Settings: keep V-Sync off at 360 Hz. That is the lowest latency measured, about 4 ms from a
sampled press to the GPU finishing the frame that shows it.

## RVZ builds (2026-11-24, gcn-recomp d6069b1)

The user's `rom/game.rvz` (Dolphin, 2021, Zstandard) did not build: `build-*.cmd` pass
`-DGAME_ISO=rom/game.iso`, so with only the RVZ in `rom/` CMake found "no game image" and
configured nothing but `runtime_check`. The decoder itself was fine (its output is the ISO
byte for byte). Now a missing `GAME_ISO` falls back to the image in `rom/`, and the runtime
reads an .rvz in place, so the first-boot screen and `image=` take one too.

Checked from a scratch copy with only a hard link to `game.rvz` and the unchanged
`build-desktop.cmd`: the build decodes it, `main.dol` SHA-1 ee002e65... as from the ISO,
`disc.iso` identical to `game.iso`. Cold boot with `image=` pointing at the .rvz: title,
name entry, the new game's story book. Farm replay (`farm_restart_ram.bin`,
`saves/inputs/20261119-033636`) with `--headless`: RAM at 300, 600, 900, 1100, 1300
identical reading the .rvz in place and the .iso, and between two .iso runs. Note for tests:
the same replay `--hidden` with SDL's dummy or disk audio driver is not repeatable (runs of
the same image differed in 11 K to 900 K bytes from frame 600), so compare images headless.

## Shader keys shipped: no freezes on a first start (2026-11-24, gcn-recomp fe80798)

The user: a newly built folder stutters for a while the first time the game is played on AMD
(videos Replay 2026-11-24 22-41-09 and 22-49-20: freezes of 0.25-3.3 s, many). A fresh
folder has no saves/shaders.bin, so Compile shaders at start had nothing to build or warm,
and AMD's driver built each program, each of its draw states and the universal shader's, at
first use (graphics.md, "Warming programs" and "A first start").

The game now ships its keys with their draw states: `recomp/shader_keys.bin`, given to
`gcn_add_game` as `SHADER_KEYS` and embedded in the exe. A first start builds and warms them
behind the compile screen. 41 keys, 66 draw states, made from:
- replays of the user's eight longest logs (2026-11-23 and -24) and the farm replay, each
  from a scratch folder with copies of build/settings.ini and the card, dummy audio, and
  shaders.bin of its own (most replays part from their recording within a few thousand
  frames, so they add mostly level starts);
- the forest route's cache from 2026-11-23 and a read-only copy of the user's own
  build/saves/shaders.bin.

To add to it after more play: run the build's `shader_keys` target, then
`build\shader_keys.exe recomp\shader_keys.bin recomp\shader_keys.bin <shaders.bin files>`
(the old list goes in first, so the order of first use is kept), and rebuild. The sample
count is not in the list: the run's own is put in.

Measured from a scratch folder (the user's settings: 8x MSAA; no shaders.bin; driver cold by
GCN_SHADER_NONCE), paced, frames over 50 ms other than the game's loading screens:

| | before (d6069b1) | after |
|---|---|---|
| the forest route (log 20261123-075823) | 1.0, 3.0, 1.0, 2.0, 1.0 s as play began | none |
| the farm replay | 0.9, 2.9, 0.9, 2.0, 0.9, 3.8, 2.0, 1.8 s | none |
| compile screen, first start | none (2 s) | 61 s: programs ~19 s, their states 26 s, the universal shader's 14 s |
| the next start | | 0.12 s, nothing over 50 ms |

Farm replay RAM at 300, 600, 900, 1100, 1300 (`--headless`) identical to d6069b1. Left: the
14 s of the universal shader's warming could be cut to its common states (9 of 16 are used by
two keys or more) if the first start's 61 s is too long; the table covers what the logs and
the user's cache reached, so later levels may still add a few keys, drawn with the universal
shader on first sight and warmed at the next start.

## A change of MSAA froze the game (2026-11-25, gcn-recomp efb46ce)

The user: switching MSAA to a value other than off froze the game for a couple of seconds,
once per value. AMD's driver builds every program again for a new sample count. A switch now
warms every program and the universal shader at the new count behind the compile screen
("prepared for the new anti-aliasing setting"), so play after it does not stall. Measured on
the forest route from a scratch folder (GCN_MSAA_AT switches, dummy audio): driver cold
(GCN_SHADER_NONCE) Off -> 4x and 4x -> 8x 37.5 s each on the screen, nothing over 50 ms in
play after; driver warm 41 ms, and back to a count warmed in the run 0 ms. Headless farm RAM
x5 identical to fe80798.

## Prepare all MSAA levels (2026-11-25, gcn-recomp a831e7e)

A Graphics-tab option next to Compile shaders at start, off by default and not in the
presets: the start's compile screen also warms every state at Off, 2x, 4x and 8x (as far as
the GL allows), so a later switch never stops the game. Measured from a scratch folder with
the user's settings (8x) and the option on: driver cold (GCN_SHADER_NONCE) 173 s at the first
start (41 programs, 328 states) against 60 s for one level; the start after that 15.6 s
(states at counts the driver had not built for yet), the next 0.22 s, and switches to 2x, 4x
and off in that run had nothing left to warm. Headless farm RAM x5 identical.

## World map: level name and icons at high frame rates (2026-11-25, investigated, no change)

The user: "the text and HUD icons appear way faster than normal when moving close to a level"
(video Replay 2026-11-25 03-07-21, UTC; log saves/inputs/20261124-210226). Route (scratch
folder, copy of the card): farm_restart_ram.bin, GCN_INPUT 600 START, 640/670 SD, 710 A (Exit to
Map), 770 SL, 810 A (Yes) -> the map at Shrek's Swamp; 1300 SR held 60 walks to Enchanted
Forest. At 360 Hz the same frames x6.
- What appears: the old level's name fades out, the new one fades in, and the new level's
  mission icons slide in from the right.
- Watch build, GCN_STORE_HIST over the fade-out (1316-1327), the fade-in (1336-1347) and a
  still map (1420-1431): the name's fade is the float at +0x178 of its object (0x80FFFAB8 at
  both rates), 0 to 0.25, written only by 8024FEC0 after a float add at 8024FEB8, which
  adds a float from another object. That float is the measured frame time, not a fixed 1/60: the fade
  rises 1/60 a frame at 60 Hz and 1/360 at 360 Hz, so it takes 0.25 s at either (15 and 90
  frames). Listing 8024FEB8 in steps.txt made it six times too slow; not listed.
- The rendered name brightens at the same rate in real time at 60 and 360 Hz; the icons
  appear 1-2 frames after the fade starts at either rate (17-33 ms and ~6 ms), their slide too
  short to measure; the fades start the same time after the stick press (7-8 and 28-30 frames
  of 60 Hz time). Nothing found that counts frames here. Open: what the user sees as fast.

## World map: level name and icons, found and fixed (2026-11-25, recomp/steps.txt)

This corrects the section above. The user's side-by-side video (Sequence 01.mp4: 60 fps, 150
frames; the left window titled 59.9 fps, the right 297.5 fps) shows the difference: on the
right the name is at full strength within a video frame where the left fades it over ~10, and
the icons are already at rest where the left slides them in. My earlier measure counted
yellow pixels in the name's box, which the sand behind it also has, so it saw no difference.
- The name's letters take their alpha from the game's fader (fn_8009C418): a value at +0x80
  of a fader goes by its rate (0.05) times the direction at +0x84 each frame, 0 to 1 in 20
  frames at 60 Hz (0x80795060 on this route; GCN_WATCH_ADDR named the store, 8009C470).
  A fused multiply-add at 8009C468, the old value its second operand. The timer at +0x178 found
  before is separate and already counts real time.
- The mission icons slide with the game's slider (fn_8009BE0C): an offset at +0x1C goes 23 a
  frame in the direction at +0x2C, 100 -> 0 (0x807950A4; found from the icons' draw x in the
  draw log, 621, 598, 575 ... 544, as an int 77, 54, 31 in RAM). An integer add at 8009BE30,
  the old offset its first operand. While hidden the caller pushes it out each frame and it bounces
  100 -> 123 -> 100; scaled, that happens on 1 frame in 6 at 360 Hz, so the slide-in can start
  up to one 60 Hz frame later than before, which is its 60 Hz timing.
- Fix: 8009C468 (B) and 8009BE30 (A) in steps.txt. Both are shared routines, so every fader
  and slider through them now runs at its 60 Hz pace.
Measured (GCN_WATCH on both values; route as in the section above, 360 Hz = frames x6):

| | 60 Hz | 360 Hz before | 360 Hz after |
|---|---|---|---|
| name fade-in (alpha 0 -> 1) | 20 frames, 333 ms | 20 frames, 56 ms | 120 frames, 333 ms |
| name fade-out (1 -> 0) | 21 frames, 350 ms | 20 frames, 56 ms | 121 frames, 336 ms |
| icon slide-in (offset 100 -> 0) | 4 frames, 67 ms | 4 frames, 11 ms | 24 frames, 67 ms |

The user's video, for comparison: the name fades over ~10 video frames (~170 ms of its
visible part) on the 60 fps side and within 1 (17 ms) on the 297 fps side; the icons slide
over ~3 video frames on the 60 fps side and show at rest on the other.
At 360 Hz after the fix: walking to Enchanted Forest and back, both names fade in and out,
the icons slide in and away, and the pause menu opens. Headless farm replay: RAM at 300, 600,
900, 1100, 1300 identical with the two sites left unscaled (GCN_STEP_SKIP, a6a2879's game
code) and in two runs with them (headless runs at 60 Hz, where the steps change nothing).

## Options volume slider at high frame rates (2026-11-25, recomp/steps.txt)

The user: "the higher FPS also affects the sliders in the options menu" (video Replay
2026-11-25 04-24-08, UTC: pause menu > Options > Music Volume; no logs from then). In the
video the bar fills from empty in ~77 video frames (1.3 s) in the 60 FPS part and in ~13
(0.22 s) in the 360 FPS part, and moves continuously while the stick is held.
Route (scratch folder, copy of the card): farm_restart_ram.bin, GCN_INPUT 600 START, SD at
640/670/700/730 (Options), 770 A, 840 SD (Music Volume), 900 SL held 150, 1100 SR held 150;
at 360 Hz the same frames x6.
- Watch build, GCN_STORE_HIST over the fill (1110-1130) against a still bar (1060-1090), then
  GCN_STORE_HIST_PCS and GCN_WATCH: two values, both counted per frame.
  - The menu's slider speed at +0x4C (0x8137BB8C at 60 Hz): 2 when a direction is pressed,
    +0.25 a frame to 8 while it is held (fn_80201270; a float add at 80201284, the old
    value its first operand), back to 2 on release.
  - The volume (0x8045B610 here, a float 0-1; it then goes to the audio interface's stream
    volume register): fn_802033B0 is given a pointer to it and moves it by direction * a
    constant * speed (1/600 of the speed a frame; a fused multiply-add at 80203400, the old
    value its second operand), clamped to 0 and 1.
- Not the fader or the slider fixed for the world map; code of its own.
- Fix: 80201284 (A) and 80203400 (B) in steps.txt. The volume is a float the game already
  moves in uneven fractions (0.0037 to 0.0133 a frame); the clamps still end a sweep on exactly
  0 and 1, and nothing about what is stored changes form.
Measured (GCN_WATCH on the volume):

| | 60 Hz | 360 Hz before | 360 Hz after |
|---|---|---|---|
| 0 -> 1, Right held | 84 frames, 1400 ms | 84 frames, 233 ms | 504 frames, 1400 ms |
| 0.5 -> 0, Left held | 47 frames, 783 ms | 47 frames, 131 ms | 279 frames, 775 ms |

Headless farm replay: RAM at 300, 600, 900, 1100, 1300 identical to dafd3ea's build.

## Sweep for frame-counted steps (2026-11-25, recomp/steps.txt, gcn-recomp store-rate sweep)

The user asked for everything else that still runs faster above 60 FPS. Rather than one
screen at a time from videos, every store site in the game's code was compared between a
60 Hz and a 360 Hz run of the same scene (gcn-recomp `GCN_STORE_RATE` in the watch build,
`tools/store_rate.py`; diagnostics.md, "A sweep: the same scene at two refresh rates").
A site that changes its value six times as often per second at 360 Hz by the same amount
each time counts frames; one whose change shrinks to a sixth already uses the frame time.

Routes (scratch working folders with a copy of the card, dummy audio, CPU 8x, unpaced;
360 Hz runs with the same input at six times the frame numbers, and the input logs' poll
numbers multiplied by six, since pad polls follow the refresh rate):
- cold boot: logos, title, the attract demo (100-2700);
- profile screen (Game File list), from the 20261124-165602 restart (560-1300);
- pause menu, Cheat Menu and Options with the volume slider, from farm_restart_ram.bin;
- the world map, walking between two levels;
- level1_restart_ram.bin (the swamp start: the tutorial text box, walking, jumping);
- the farm replay (20261119-033636) and 16 of the user's logged level starts, 30 s each:
  swamp and forest paths (20261120-022918, 20261121-192936 the map), the snow level
  (20261121-000724, 20261122-213145), castle interiors and courtyard (20261122-213505,
  -213627, -222216), the fire-lit dungeon (20261122-213816 was not compared; its pair did
  not finish), a town walkway (20261122-221804), the canal and machinery level
  (20261122-213000, -212812), night streets and a graveyard (20261123-161854, -161615,
  20261124-183654, -204943), a bridge town (20261123-160748), a dark hall (20261123-112728).

213 sites came out as counting frames. Most are not game timing:
- the SDK's own bookkeeping (OS heap and thread switches, VI retrace count, GX state words
  at 0x803D5xxx, a per-frame scratch block at 0x806385xx), and the sound system's counters
  at 0x80481328.. and 0x80481378.., which tick at its 200 Hz and so 60 times a second at
  60 Hz but 200 at 360 Hz: sound plays at its speed either way;
- pointers swapped between double buffers, handles and random-number state;
- counts nothing reads but their own increment (GCN_READERS): 802A0C34, 802A0DA8,
  802A0E68 in the character's state machine, 80244F78 (a count over the boot), the boot's
  0x80480C9C.. group, 8007782C, 8007F9F8, 802F93A4, 802F4ABC, 801887EC, 80186D40;
- frame stamps read by the game's caches and object lists (8007AC24, 8021F74C over ~220
  entries, 8007B9C8/8007BAC8, 8007F9A4, 800770D4/80077168);
- copies: stores of a value loaded from elsewhere (the HUD halfwords at 0x804788xx, the map's
  0x80D5F7EC pair, 80240AE0, 8007BB48, 8020E1C0), whose step, if any, is upstream.

Fixed (steps.txt). "Speed" is the value's change per second at 360 Hz over 60 Hz (changes
per second ratio times the median change's ratio; medians come in quarter-octave buckets,
so about +-20%):

| where | what | sites | speed before | after |
|---|---|---|---|---|
| snow level | falling snow, each flake's fall | 8011B988 | 5.0x | 1.2x |
| night levels | rain or drip streaks | 8011BF74, 8011BF80 | 6.0x | 0.9-1.1x |
| most levels | small distant sprites (glints or pickups), three angle-sized floats each | 8013128C, 801312A0, 801312AC; 801763F8, 8017640C, 80176418, 80176BE0 | 6.1-6.3x | 1.1x (0.7x in the dark hall, whose 360 Hz run went its own way) |
| everywhere Shrek moves | the ground state's count of frames off the ground and the fall state's count of frames falling, read on state changes (frozen, they changed his pose on a climb) | 80294790, 80297870 | 5.5-9.6x (25-44x where the 360 Hz route spent longer falling) | 1.0-2.0x |
| menus, world map | copies of the slider (an offset 23 a frame, as 8009BE30) and the same UI code's float steps, two of them the map's, beside the fader | 8009A3EC, 8009B07C, 8009A340, 8009D0E0, 8009D110 | runs to its end 6x sooner | 1.0x (map floats now change 6x as often by a sixth). Incomplete: see the next section |

Left as they are:
- 80217CEC: listed, the dark hall crashed at 360 Hz in its function (an access through a
  bad page): it is an index, not a timer.
- 800C53B4: a multiply whose change did not shrink when listed; the table's x *= k form
  does not fit it.
- 8014C138, 80181E74, 8022AF3C, 8022AF58, 802A1088 (Shrek's animation): frame-counted in
  some scenes and time-scaled in others, so shared routines some callers already hand the
  frame time; scaling them would slow those down.
- 80252620, 80252630, 8025263C (three multiplies run every frame in every scene, menus
  too), 80181368, the dark hall's 801627A4.. (seven floats, also at the title) and
  800C5B5C, 800C5B7C, 800C5BC0, 800C5BD0: frame-counted, but no visible effect was found
  for them in the scenes tried, and the dark hall's frames are not repeatable run to run,
  so what they move is not known. With them listed they measured time-scaled at 360 Hz and
  nothing faulted; they are left for a look with a scene where they show.
- 8018B928: the movie player flips a word once a VI retrace. The intro logos looked six
  times as fast by dump numbers, but by the clock (paced runs, the dumps' file times) they
  last the same at 60 and 360 Hz: TDK 5.2-13.1 s against 5.2-13.5 s, the red logo
  15.2-21.6 against 15.5-21.5, DreamWorks 28-33 at both. During a movie a dump number moves
  only per new picture.
- The title screen's wait before the demo: 30 s at both rates.

The step scale at 60 Hz was not exactly 1. src/framerate.cpp measures each frame in ticks
times 59.94 over the time base, and a field is not a whole number of ticks, so a float
step moved by ~0.9999999 of itself at 60 Hz (the earlier fader and volume fixes too; they
never ran in the farm replay). With the snow and sprite floats listed the farm replay's RAM
differed from frame 1100. The measured scale is now snapped to a whole number of fields
when within 0.1% of one.

Checked: headless farm replay RAM at 300, 600, 900, 1100, 1300 identical to 0f61453's
build. At 360 Hz the final build runs the swamp start, the world map, Options with the
volume slider, the cheat menu, the dark hall, the snow level, the night street and the
canal level to their ends without a fault.

Not reached: cutscenes inside levels and the end-of-level screens (none of the logs start
at one), the save prompt's animation, boss fights, and levels none of the logs reach.

## World-map sparkles as flares, and the user's 2026-11-25 logs (recomp/steps.txt, src/framerate.cpp)

The user: after the sweep, the sparkles around a level's portal on the world map (the gold
mirror at Shrek's Swamp, "COMPLETION 50/50") were star flares 3-4 times the size of
Dolphin's small white glints (clips emulated.mp4 and recompiled.mp4, 360 Hz).
- Reproduced on the farm-to-map route at 360 Hz: near-white pixels around the portal, mean
  130 a frame (0 in the pre-sweep build 0f61453 at 360 Hz, 2.4 at 60 Hz). Bisected with
  GCN_STEP_SKIP on the build, no rebuilds: not the small-sprite entries, nor the weather or
  the state counts; skipping 8009D0E0 alone brought it to 0.
- What the sparkle is: a phase (8009D0E0) up 20 degrees a frame that wraps after a turn,
  and a brightness that rises 0.1 a frame and then falls 0.05 a frame through each cycle,
  the two branches into one store. The sweep had listed the fall (8009D110) and not the
  rise (8009D100): its step finder stopped at the nearest add before the store. At 360 Hz
  the brightness then rose six times as fast as it fell, sat at full strength for nearly
  the whole cycle, and the glint was drawn as a flare. Before the sweep both ran six times
  too fast, so the shape held but the twinkle was too quick to see (hence 0 at 360 Hz then).
  (A first guess, that the phase's 20-degree lattice mattered and should be held between
  60 Hz frames, made it worse and was dropped.)
- Fix: 8009D100 listed beside 8009D110. At 360 Hz: mean 4.2, max 16 near-white pixels a
  frame, against 2.4 and 17 at 60 Hz; side by side with the 60 Hz frames, the same small
  glints. The phase is scaled as before.
- Every other entry of the sweep checked the same way (gcn-recomp's finder now lists every
  add or subtract into a store from a load of its address): the two slider copies had a
  second path, the other direction of their slide, now listed too (8009A3D4, 8009B064).
  The rest have one.
- The world map was not exact at 60 Hz with the sweep's map entries: its RAM differed from
  0f61453's by frame 1000. The map sometimes hands over two frames within one field, and
  the measured step scale went below 1 for the second; src/framerate.cpp now keeps the
  scale at one field or more, so at 60 Hz it is always exactly 1. Map route at 60 Hz:
  RAM at 1000 identical to 0f61453's (before that change it differed in every build with
  those entries); the farm replay identical at 300-1300.

The user's new logs (build/saves/inputs/20261125-*, 23 folders, copied to scratch; recorded
at 360 Hz, so their poll numbers were divided by six for the 60 Hz runs), the ten long ones
compared at 60 and 360 Hz, 30 s each:

| log | where | found |
|---|---|---|
| 170547 | the world map, walking between levels | another copy of the slider, both directions (8009AC08, 8009AC20): fixed |
| 170753 | the forest path | nothing new |
| 170828 | the town with the windmill walkway | nothing new |
| 170857 | a marsh level with a yellow sky (the 360 Hz replay leaves the level after ~6 s, so 5 s compared) | 802768B8, a few changes, in the routine below that every other scene scales by time: left |
| 170923 | the stone canal level | nothing new |
| 171052 | the snow level | two more state counts (80296200, 802974E8), as 80294790/80297870: no visible effect found frozen, left |
| 171207 | the night graveyard | nothing new |
| 171241 | a castle interior | 80276D4C, a float step frame-counted here and time-scaled in every other scene: a shared routine, left |
| 171321 | the castle plaza | nothing new |
| 171452 | the dungeon with the thermometer | the torch fire (80131994, 801319A8, 801319B4, 801319C4, 801319D4: five floats of each flame particle's motion): fixed; a system of ~120 particles moving 12-70 units a frame (80151F38, 80151F4C, 80151F58, 801518E4, 801519C0): nothing visible changed when frozen, left; the same two state counts: left |

The torch fire, before and after: the five values changed 5.0 times as fast per second at
360 Hz as at 60 Hz before, and by a sixth as much six times as often after (time-scaled).
The same particle code ages each particle by the frame time (80131224 adds 1/60 a frame at
60 Hz, already time-scaled) and spawns by time, so the number of live flame particles was
the same at both rates before and after (101 a frame at 60 Hz, 85-88 at 360 Hz): only their
motion counted frames, and the flames rose six times as fast. Not compared side by side on
screen: the dungeon replay drifts at 360 Hz and the torches leave the view.

Checked: farm replay RAM at 300, 600, 900, 1100, 1300 identical to 0f61453's; the map
route's RAM at 1000 at 60 Hz identical; 360 Hz smoke runs of the swamp start, the map,
Options, the cheat menu, the dark hall, the snow level, the night street and the canal level
to their ends without a fault.

## Physics above 60 FPS: the steam vent and the boss's punch (2026-11-25, recomp/steps.txt)

The user: in the yellow-sky level (brick factory and rooftops) a steam vent in a floor grate
throws Shrek far too high above 60 Hz, out of the level (clip Replay 2026-11-25 19-43-38),
and the boss in the boxing ring knocks him much farther (19-51-33). Their recording of both
(input log 20261125-200941 from the upload build, recorded at 360 Hz, about 6 pad polls a
frame) replays at 360 Hz in this build: past the courtyard to the vent at frame ~3960, the
boss's cutscene, then the ring. It parts from the recording early (a clock jump), so the
punch does not land; cut at poll 45,700 with Shrek walked onto the ring by script
(`1500:SL:60,1530:A:20`), the boss punches him at frame ~9579.

Method: a replay at 60 Hz from the start never reaches either place, so both rates were run
from the same state: the recording at 360 Hz to just before the moment, then the refresh rate
switched with gcn-recomp's new GCN_VI_SCALE_AT and the rest of the log's poll numbers divided
by six. Runs with the late-frame rush on (the user's setting) only repeat when they log the
same per-frame watch (GCN_MTXLOG with GCN_WATCH); position from the copy at 0x80459CC0, the
physics body's velocity at 0x80DBC0C4..CC (Shrek's character velocity at 0x80DEA4BC..C4),
both on this route.

The vent:
- From the same state over the grate (switch at frame 3880): rise 15.9 units at 60 Hz, 73.4 at
  360 Hz (4.6 times); launch speed 34 against 89 units/s. Gravity the same (about 40 units/s2).
- While Shrek is over the vent, the vent's code adds its push to the body's velocity once a
  frame (three single-precision float adds, the old velocity in the first operand; GCN_STORE_HIST
  of the push frames against the frames before found the routine, GCN_WATCH_ADDR on the
  velocity showed the push in the first of the four physics substeps of each frame). The
  physics substeps themselves scale by the frame time. Counted per frame, six pushes at 360 Hz
  for one at 60.
- Fix: 801192BC, 801192D0, 801192DC in steps.txt. After: launch speed 35.9 at 360 Hz against
  34.0 at 60 Hz (6%), with the same timing; the rise 21.6 against 15.9, the rest of the
  difference being the two runs' paths after the switch (at 60 Hz Shrek clips a ledge 0.7 s
  into the flight and loses speed, at 360 Hz he does not). 60 Hz unchanged (same rise, same RAM).

The punch (switch at frame 9552, the hit ~0.1 s later):
- The knockback goes into the body's velocity once, on the hit frame, in a physics substep
  (not a push repeated per frame). Sideways the same at both rates (about -1.4, -10); upward
  19.5 at 60 Hz against 24.2 at 360 Hz (24% more: about 55% higher and 24% farther a flight).
  Switched to 120 and 180 Hz, the hits that landed gave 19.7 and 21.6, but at other moments of
  the boss's swing (0.5 and 0.09 s after the switch), so not a clean series.
- Not found: where the upward strength comes from. A frame counter of this area (800E1660,
  800E16A0, 800E16DC, counting into 0x810F5D3C, read only by its own code) listed as a trial
  changed nothing in the kick; no value equal to the kick (or it over a frame or a substep)
  is kept in RAM between frames. Left open; nothing listed for it.
- The clip's flight after the second punch (into the sky for about 1.5 s) is of the vent's
  kind rather than this one's; the vent is beside the ring. With the vent fixed, that flight
  should not happen; not reproduced here.

Physics sweep (store-rate comparisons from the same state, switched at frame 1500 in the
courtyard with its enemies and at 5600 by the ring; plus the earlier 33 scenes):
- Nothing new counts frames in movement: Shrek's run speed (swamp route, within a few percent),
  jumps (2.41 units at both rates since the earlier fix), gravity and falling (40 units/s2 at
  both), the physics substeps (time-scaled everywhere), enemies' movement in the courtyard.
- Already fixed before: the jump's state counts, the ground and fall state counts, weather and
  particles.
- Not reached: springs and conveyors (none seen on the routes), thrown objects and
  projectiles, swimming and ladders, knockback from ordinary enemies (no hit landed on the
  courtyard routes).

Checked: farm replay RAM at 300, 600, 900, 1100, 1300 and the map route's at 1000 (60 Hz)
identical to 0f61453's; 360 Hz smoke runs of the eight routes to their ends without a fault.

## The boss's punch, dug further (2026-11-25, nothing listed)

Same route and switch as above (the user's 20261125-200941 cut at poll 45,700, Shrek scripted
onto the ring, the rate switched before the hit). The upward part of the knockback, as the
physics substep sets it on the hit frame:

| rate | upward kick | when the hit landed after the switch |
|---|---|---|
| 60 Hz | 19.5, and 16.9 in a run where the punch connected later | 0.1 s; 0.5 s |
| 120 Hz | 19.7 | 0.5 s |
| 180 Hz | 21.6 | 0.09 s |
| 360 Hz | 24.2 (three runs: 24.16, 24.19, 24.08) | 0.075 s |

The sideways part is the same at every rate (about -1.4, -10).

Ruled out:
- (a) Several adds over the frames of contact: a store watch on the body's vertical velocity
  shows one change on the hit frame at both rates (0 to 24.16 at 360 Hz, 0 to 19.30 at 60 Hz)
  and from then only gravity, 40 units/s2, the same at both rates.
- (b) A lift or a gravity hold for the hit state's first frames: gravity acts from the first
  substep after the hit at both rates; the one frame count found running in the area
  (800E1660, 800E16A0 and 800E16DC into 0x810F5D3C, read only by its own code) listed as a
  trial left the kick unchanged.
- (d) A listed step in the knockback's path: every entry of steps.txt skipped from just before
  the hit (gcn-recomp's new GCN_STEP_LISTS_FROM, so the route to it is unchanged), the kick is
  still 24.1 at 360 Hz.

What fits, (c): the kick grows with the refresh rate and does not jump by six, the 60 Hz kick
varies with the moment the fist connects, and the hit frame's own scratch values at 360 Hz
include a speed of about 24 converted with 60 (-1448.7) and another with 360 (-8767.1). The
knockback's strength looks taken from a speed measured over the last frame (the fist's, or
the fist's relative to Shrek): a 360 Hz frame samples the swing over 2.8 ms, close to its
fastest moment at contact, where a 60 Hz frame averages it over 16.7 ms. That is sampling,
not a per-frame count, so no steps.txt entry fits it. Matching 60 Hz would mean measuring that
speed over a 60 Hz frame (keeping the fist's position from 1/60 s back) in a patch of the
game's own; the code that computes it was not located (the values a hit hands the physics
are computed and consumed within the frame; gcn-recomp's new GCN_STORE_VALUES prints them,
but its logging moves the punch under the late-frame rush). Left as it is: at 360 Hz the
punch throws Shrek about 55% higher and 24% farther than at 60 Hz, not into the sky; the
clip's flight into the sky after a punch is the vent's kind, fixed above.

## The boss's punch: what computes the kick, and why there is no patch (2026-11-25)

Asked to patch the punch so its upward kick at any rate matches 60 Hz, on condition that the
patch changes nothing else. It does not ship; why:

- A repeatable punch first. Under the late-frame rush a run follows the host's speed, so the
  punch moved between runs and builds (kicks of 24 to 42 at 360 Hz from one log). With the
  rush turned off at frame 7000 (gcn-recomp's new GCN_VI_RUSH_AT; Shrek is by the ring, the
  replayed part of the route behind him), two release runs and the watch build were
  bit-identical, and the same punch lands about 0.34 s after the rate switch at every rate.
  Kick (upward velocity set on the hit frame, from guest-thread RAM dumps): 15.8 at 60 Hz,
  25.9 at 120 Hz, 32.0 at 360 Hz; sideways about (-4.6, -8.9) at every rate. The per-frame
  position log is no good for this: it reads RAM from the render thread at any point of a
  frame's physics substeps.
- Where the kick comes from (a watch on the body's vertical velocity with the guest call stack,
  gcn-recomp's new GCN_WATCH_STACK): it is added in the first physics substep of the hit frame
  by the physics world's step (fn_8022A834), through the routine that, for every physics body,
  takes the body's impulse from an array and applies it (fn_8022FB50, applying with
  fn_80230A4C, then integrating). Gravity reaches the body the same way on every substep. The
  array is filled earlier in the same step by a general contact/constraint solve (matrix build
  and solve routines, fn_8022F4A0..fn_8022FA44 and fn_8022A4B4..fn_8022A65C). So the kick is
  the solver's separation impulse for the contact between the boss's fist (a moving collision
  body) and Shrek's body, worked out on substeps of a quarter frame: 4.2 ms at 60 Hz, 0.7 ms
  at 360 Hz. It is not a number the hit code computes from a speed over the last frame; there
  is no such value to measure over 16.7 ms instead.
- A patch that would give the 60 Hz kick would have to change how that solver turns a contact
  into an impulse (its substep length, or how deep or how fast the fist meets Shrek when the
  contact is found). Every collision in the game goes through it: Shrek on the ground, ledges
  and platforms, crates, enemies, the vent's body. That cannot be confined to the punch, so by
  the condition set for it, no patch. Nothing in steps.txt or patches.txt changed.
- Earlier rulings stand: not several pushes over the contact, not a lift or a gravity hold in
  the hurt state, not a listed step (all of steps.txt skipped from just before the hit: the kick
  unchanged).

What 360 Hz gives, then: the punch throws Shrek about twice as fast upward as at 60 Hz on this
swing (32 against 15.8). Farm replay and map route at 60 Hz remain bit-exact (no game change).

## Route 1 for the punch: can each contact be scaled to its 60 Hz push? No (2026-11-26)

The idea: if the physics solver pushes overlapping bodies apart by a term like depth / step
length, scale that term by the step so each contact gets its 60 Hz push, then keep the change
for the contacts measured to match the emulated game. Read from the code (not quoted here):

- The game's physics runs four steps every frame, each a quarter of the frame: 0.000695 s at
  360 Hz against 0.00417 s at 60 Hz (the step length the physics step saves on entry, logged
  with GCN_STORE_VALUES; at 60 Hz a long frame gives 0.00487). One step: find collisions,
  build contacts, then for each island of touching bodies (fn_80081704) run the solver
  (fn_8022A834) with the step length h and a fixed constant p, and apply each body's impulse
  and integrate (fn_8022FB50).
- The solver is an implicit one: before its solve it adds terms in -h squared times p squared
  and -h times p to its matrices, and h times p after. That is the shape of an implicit
  integration of spring-like contacts, whose result depends on the step length through the
  whole solve (a longer step damps a contact's rebound more), not through one bias term per
  contact. There is no per-contact quantity to rescale, so a contact cannot be given its 60 Hz
  push on its own.
- What would reproduce 60 Hz for every contact at once is running these physics steps at the
  60 Hz step length (1/240 s) and as many of them per frame as time allows (on average 4 per
  60 Hz frame: at 360 Hz two steps every three frames). The routine that runs the frame's
  physics is reached from fn_80088DF0 through a pointer; not yet patched. Cost: everything the
  physics moves (Shrek included) would then move 240 times a second, so at 360 Hz two frames in
  three show a new physics position, unless the renderer blends between steps. Nothing changed
  in the game for this section.

## Route 2: physics passes of the console's length (2026-11-26, src/physics_steps.cpp)

The game's physics loop (in fn_80077940, 800779B8..800779D8) divides the frame's measured
time by N (a global, 4) and ticks the physics world (fn_80088DF0) N times with that length.
Three patches (recomp/patches.txt: the divide at 800779A4, the loop's bound at 800779BC, the
first instruction after the loop at 800779DC) hand it to src/physics_steps.cpp. With the
menu's new "Physics at 60 FPS steps" (Emulation, logged, off by default) on and the refresh
rate above the console's, each pass is the console's length, a field over N, and the loop runs
as many passes as the frames' time has accumulated: two a frame at 120 Hz, one at 240, one or
two at 180, and at 360 Hz two every three frames, so one frame in three has no pass. The loop
runs under gcn-recomp's step_override(1). At the console's rate, or with the switch off, the
divide and the bound are the game's own, instruction for instruction. Nothing blends the
physics positions between passes yet.

Why off by default: a logged switch a log does not name replays at its default, so every log
recorded before it (the 20261125 ones at 360 Hz among them) still replays as recorded.
For one run without the menu: `GCN_OPTIONS=physics_steps=1`, or the work folder's
settings.ini. Both are read by the options menu, so a `--headless` run, which has none, keeps
the defaults: a headless check has to turn a switch on with `option` lines in its replay's
log. In a replay the log's `option` lines decide, and after a log ends the switch keeps the
replay's last value.

Repeatability: two runs of the same replay at 360 Hz with the switch on (and with smoothing,
below) end with the same RAM, as two with it off do. Adding RAM dumps at other frames
(GCN_RAM_DUMP_AT) changes the end state with the switch off too, so runs compare only with
the same dump frames.

- 60 Hz unchanged, with the switch on: the farm replay's RAM at 300, 600, 900, 1100 and 1300
  is byte for byte the pre-sweep build's, and so is the map route's at 1000, 1500 and 1900.
  The switches are turned on by `option` lines added to copies of the logs (a headless run
  ignores GCN_OPTIONS; an earlier check that relied on it ran with the switch off). The map
  route was replayed from a log recorded with the pre-sweep build. The scripted route no
  longer serves: without a replay the RTC starts from the wall clock, and on 2026-11-26 every
  build, the pre-sweep one included, parted from the old map dumps between 1000 and 1500.
- recomp/steps.txt: no conflict. gcn-recomp's new GCN_STEP_SEEN prints each listed site the
  first time it runs, and again if it runs under an override. Over level 1, the map, the farm
  replay, the vent route, the boss route, a long run through several levels (20261125-171452)
  and four of the user's earlier logs, all at 360 Hz with the switch on, 19 of the 39 sites
  ran and none of them inside the loop. Every entry keeps its scaling and none became
  redundant. The vent's push comes from fn_800763AC, which fn_80077940 calls after the loop.
- The boss's punch, from one state per series. The route is the cut log with the vent's sites
  skipped (GCN_STEP_SKIP), as the earlier punch runs had it: with the vent fixed the scripted
  walk no longer meets the punch. The late-frame rush is off from frame 7000, the switch
  comes on at poll 45,690 (just before the log ends; after its end the switch keeps the
  replay's value), and the rate is switched at frame 9552. Upward kick (sideways):

  | | 60 Hz | 120 Hz | 180 Hz | 360 Hz |
  |---|---|---|---|---|
  | switch off, first punch | 15.2 (-4.0, -9.3) | 27.6 | 39.9 | 38.5 (-4.8, -8.9) |
  | switch on, first punch | 11.8 (-6.2, -8.0) | 18.5 | 15.1 | 13.9 (-6.2, -8.0) |
  | switch on, second punch | 13.4 (-6.0, -7.9) | 14.3 | 20.0 | 14.2 (-6.0, -7.9) |

  The two series start from different states (the switch changes the route from frame 7615),
  so their 60 Hz references differ. With the switch on, the two kicks at 360 Hz are 18% and
  6% above 60 Hz, and the sideways part is the same. The 120 and 180 Hz hits come at other moments of
  the boss's swing (each rate's switch reaches the ring at a slightly different point), so
  they scatter more. With the switch off, the kick is two and a half times the 60 Hz one.
- The vent, from the same state (the rush on throughout, the switch on from poll 23,300,
  frame 3839): rise 22.2 units with the switch on against 21.5 off (15.9 at 60 Hz, where
  Shrek clips a ledge), and launch speed 38.9 against 37.1 units/s. The vent's push is added
  outside the loop and is already scaled by steps.txt, so the switch barely changes it.
- Ordinary movement: the scripted level-1 route (run, jump, turn and run, jump, run) from its
  restart RAM with the rush off, position against game time compared with 60 Hz. Jump rises
  are 1.11 and 1.11 at 60 Hz: with the switch on 1.11 and 1.12 at 120 and 180 Hz and 1.11 and
  1.09 at 360; with it off, 1.09 and 1.09 at every rate. The path stays as close to 60 Hz as
  with the switch off, or closer, up to t = 850 (0.02-0.12 units against 0.12-0.28 at
  t = 750-800). It then drifts a little more in the turn (0.4-1.0 against 0.2-0.3 units), so
  a sideways swing of about 8 units near t = 980 starts 0.1-0.25 s earlier at 120, 180 and
  360 Hz. The swing keeps its size. Average distance from the 60 Hz path over the route:
  0.42 units on, 0.27-0.31 off.
- Not done: blending the physics positions for display (at 360 Hz one frame in three shows
  the previous frame's physics position), and the user's own check in play.

## Smooth physics motion: the bodies blended between passes (2026-11-26, src/physics_steps.cpp)

The user confirmed in play that, with "Physics at 60 FPS steps" on, the boss's punch throws
Shrek the right distance, and asked for the motion to be blended between passes, and for the
switch to be on in the Modern PC preset. Both presets now name it: Modern PC on, Original
Game off. Modern PC also turns the new "Smooth physics motion" (Emulation, logged, off by
default) on.

Where the blend has to go. GCN_STACKS (new in gcn-recomp) printed the guest stacks of the
stores to the GX write pipe and of every routine that reads Shrek's physics body. The
drawing runs under three routines that fn_8000A0F4 calls after the game's update
(80019288, 800191D4, 800192F0); every reader of the body runs under the update (80245C9C),
in the physics passes or after them: the actors' updates under fn_8007780C and the routines
fn_80077940 calls after the loop. So the game draws from copies it makes during the update,
and a blend in the bodies has to be in place for the update after the loop. Swapping it in
only for the drawing would change nothing on screen.

How it works:
- The integrator, fn_80230BDC(body in r3, length in f1), adds the velocity at +0xAC times
  the length to the position at +0xA0 and, when the word at +0x08 is set, turns the
  quaternion at +0xB8 by the angular velocity at +0xC8. A patch at 80230BF4 (its copy of r3)
  records each body's position and quaternion before its pass.
- After the loop, each body the last pass moved is set to the blend of its state before
  and after that pass, by the time not yet stepped over a pass. The frames then show the
  bodies one pass (4.2 ms) behind, evenly. A frame without a pass goes on blending from the
  last two.
- Before the next loop the exact state goes back, so the passes work on what they left. A
  position the game has written in between is the game's, and that body is left alone; an
  orientation the game set is kept too, and a body the physics does not turn keeps the
  game's orientation throughout. The first version compared position and orientation
  together. Shrek's orientation is the game's, set every frame, so the check failed and his
  blended position stayed in place, a pass's lag fed back into the physics. Each is now
  checked on its own.

Measured, on the vent route at 360 Hz (GCN_PNMLOG: the view matrix's translation per frame,
from the same log at three settings, at different points of the route):

| | camera movement per frame |
|---|---|
| physics steps off | 0.213-0.241, even |
| physics steps on | 1.01, 1.04, 0.80, repeating (a quarter short every third frame) |
| steps on, smoothing on | 0.460-0.474, even |

Shrek's body as blended moves 0.020 a frame on frames of one length and 0.042 on a frame of
twice that, so in step with time.

- 60 Hz unchanged with both switches on: the farm replay and the map log, byte for byte the
  pre-sweep build's RAM.
- Repeatable: two runs of the vent log with smoothing on end with the same RAM.
- The punch, from the boss log with both switches on from poll 45,690: an upward kick of
  15.3 and 17.3 at 360 Hz, and 18.7 and 9.6 at 60 Hz from the same state. Each comes at a
  different moment of the boss's swing, since the route between the switch and the ring
  differs. Every kick is between 9.6 and 18.7, against 38.5 with the new physics off.
- What it costs: the game's own code between two loops sees the bodies up to a pass behind
  (4.2 ms), as the screen does, so above 60 Hz it is not the same game as without the
  smoothing. That is why it is a switch of its own. Nothing changes at 60 Hz or with Physics
  at 60 FPS steps off.
- Not done: tried in play. A body the game moves itself while the physics moves it too (a
  platform carrying Shrek, say) is left unblended for the frames the game writes it.

## Ghosting below the refresh rate: the clock's catch-up (2026-11-26, gcn-recomp 2af7464)

The user saw a double image on Shrek as he moved whenever the frame rate fell below 360
(about 230-260 FPS at 360 Hz on their PC), with Physics at 60 FPS steps and Smooth physics
motion on or off. Neither switch had caused it: their recorded session
(20261126-123410, eight minutes) holds 20-64 clock catch-up jumps a second in play, nearly
all of 4.0-4.5 ms. The clock caught up with the host only once 4 ms behind, so most frames
stepped the game a field (2.78 ms) and every third or fourth a field plus 4 ms, while each
was shown for about the same host time. Shrek and the camera then moved in uneven jerks,
which the eye following him sees as two images.

gcn-recomp now also catches up from 0.3 ms behind while the guest waits idle between
frames (diagnostics.md, the clock). Measured live in a hidden window at 360 Hz, late frames
at once, CPU 8x, from the farm restart RAM with the stick held (GCN_PACELOG):

| | old catch-up | idle catch-up |
|---|---|---|
| frames a second | 276 | 271 |
| catch-up jumps a second | 66 | 271 |
| frame's game time, 5th-95th percentile | 2.0-7.0 ms | 3.35-4.05 ms |
| frame's game time over its host time, 10th-90th | 0.68-1.82 | 0.95-1.05 |
| change of step from one frame to the next | 55% | 3% |

- At 60 Hz on a PC that keeps up, frames stay 16.66-16.70 ms either way.
- A live session recorded with it replays byte for byte (RAM at frame 9000, the replay
  drawing as the live run did; a headless replay of a live run differs from it in the RAM
  the drawing writes, with the old build too). The 60 Hz farm replay is the pre-sweep
  build's, byte for byte: replays make only their recorded jumps.
- Not done: tried in play. It writes about one jump line a frame to the input log while the
  PC is behind.

## Linux build (2026-11-26, gcn-recomp 58bd827 and the menu fixes)

`build-desktop.sh` builds the game on Linux (Ubuntu 24.04 under WSL2: Clang 18, CMake 3.28,
SDL 2.30). The runtime's POSIX side was already there from the Android and macOS ports; the
build needed guest memory at the fixed base on 64-bit Linux, and two fixes MSVC had let
through in the menu (SDL_syswm.h bringing X11's `None` macro into an enum; `write_png`
declared inside a function, so naming the menu namespace's own).

- Same game on both: the farm replay's RAM at 300, 600, 900, 1100 and 1300, headless, is
  byte for byte the Windows build's of the same commit (Clang 18 against MSVC).
- Drawn with Mesa's llvmpipe (OpenGL 4.5, WSLg offered no GPU driver here): the 41 programs
  of the shipped key list compile with no errors, and the title screen matches.
- On the GPU (WSLg's Mesa D3D12 driver, `GALLIUM_DRIVER=d3d12`, OpenGL 4.6 on the RX 9070
  XT): the boot and title frames of the farm log are the Windows build's byte for byte; a
  level replay at the user's settings (3x, 16:9, 8x MSAA, 360 Hz; 20261125-170753, the
  forest path) draws the same frames as Windows to within driver rounding (PSNR 48-69 dB;
  0.04% of pixels off by more than 16 of 255, single pixels along shadow-volume edges and
  in distant grass filtering).
- Sound through PulseAudio (WSLg's server, recorded from a null sink's monitor): what
  reached the device is what the runtime sent (GCN_WAV), with 3 refills of the ring at the
  start of the boot, fewer than the same boot on Windows with SDL's dummy driver (8).
- A controller through the kernel's evdev (a uinput Xbox 360 pad, which SDL names "X360
  Controller"): Start, A and the D-pad walk the title to name entry and a save. A hidden
  window never has focus, so a test like this needs GCN_BACKGROUND_INPUT=1, on Windows too.
- Not checked on Linux: a real play-through, a native GPU driver (Mesa radeonsi, NVIDIA's),
  a real controller (Bluetooth or USB through usbipd) and its rumble.
- About the farm replay itself: the runtime looks for `restart_ram.bin` in the save
  directory (`saves/`), and the farm state was copied next to the executable, so the check
  has been booting cold and replaying the farm log from the title screen (the log reports
  parting from its recording at poll 827). Still deterministic and still a valid
  comparison between builds, but it does not reach the farm. With `saves/restart_ram.bin`
  and GCN_RESTART_KEEPS_RAM=1 it boots cold all the same; how the farm state was meant to
  be loaded is not worked out.

## The gas cloud that lit itself at 360 Hz (2026-11-26, recomp/steps.txt)

The user's report: in the intro cave's "Expel some gas" tutorial, at 360 Hz, Shrek's gas
cloud exploded by itself near the right-hand wall torch and threw him; in Dolphin the cloud
drifts past the same torch and only a flame breath lights it. Their logs 20261126-183835 /
183840 (from its restart RAM) reproduce it in a headless replay at 360 Hz, late frames at
once, CPU 8x: the half-pressed R lets out the cloud at run frame 16341 and it lights at
16636-16640 with no button held.

What it was not, each tried on the replay:
- The torch-fire steps (80131994 and the four beside it): with GCN_STEP_SKIP of all five
  the cloud still lit, at 16640. GCN_STEP_SEEN shows those sites never run in this level;
  its torches are drawn by other code.
- Physics at 60 FPS steps and Smooth physics motion: both turned off by option lines at
  poll 95000, before the gas, and it still lit (16648).

At 60 Hz it does not light. The log was played at 360 Hz to run frame 16196 and on at
60 Hz from there (GCN_VI_SCALE_AT=16196:1, the log's later polls compressed six to one,
scratch split_log.py): the same cloud drifts and fades, the tutorial moves on, and a second
cloud does not light either.

GCN_STORE_RATE over the same game time at both rates (60 Hz frames 16200-16265, 360 Hz
16220-16610) listed two float steps that start with the cloud and move by the same amount a
frame at both rates. They are in the two routines that run an effect like the cloud; both
take the frame's time and use it for their timers, but step other values once a frame:
- fn_800C5B04, the cloud's particles: each particle's position goes by its velocity (three
  float adds; the velocities are written only when a particle is spawned), and while a
  particle's byte count runs down, one a frame, a value of it grows by the count times a
  rate (a fused multiply-add); from a count of 1 it fades by the frame's time.
- fn_800C518C, the effect object: its age (+0x8C) and life (+0x12C) go by the frame's time,
  but a value at +0x48 moves by the step at +0x88 once a frame (an add, held at a bound, or
  a multiply).
Counted per frame, at 360 Hz the cloud spread six times as far over its lifetime, which
the game times in seconds, and reached the torch's fire.

The fix lists the ten sites in steps.txt: the three position adds, the multiply-add
(operand B, the old value its addend), the count, and the five steps of the +0x48 value. A
first try listed the multiply-add as C, the PowerPC operand order's other factor; the step
code then damped the rate instead of scaling the growth, and the cloud did not show at all.

Checked:
- 360 Hz replay: the cloud shows, drifts and fades without lighting (frames 16404-16896),
  and nothing lights through the rest of the log (to 22080), several more clouds included;
  the tutorial moves on. None of the ten sites runs before the cloud (GCN_STEP_SEEN: first
  at 16341), so the replay up to it is what it was.
- The store rates again with the fix: every listed site is now `time`, its change a frame at
  360 Hz about a sixth of 60 Hz's (the +0x48 value 0.177, the same as the object's own
  age, which the game steps by the frame's time); the count changes as often a second as at
  60 Hz.
- 60 Hz: the split run's RAM at frame 16380 is the unfixed build's byte for byte, and the
  farm replay's RAM at 300, 600, 900, 1100 and 1300 is the build before the fix's byte for
  byte (the farm replay boots cold, as "Linux build" says).
- The pre-sweep build (0f61453) at 360 Hz parts from the log at frame 63 and never reaches
  the cave, so it cannot be compared there. It counted these routines per frame as well
  (neither had an entry before or after the sweep): in its replay the clouds Shrek lets out
  in the opening creek spread across the stream.
- The torch fire's five entries are unchanged and still scaled where they run (the dungeon
  with the thermometer); this cave never runs them.
- Not done: tried in play, and the other effects these two routines run, which now also
  keep their 60 Hz pace, were not looked at one by one.

## The open frame-counted sites, and a sweep of new scenes (2026-11-26)

The sweep of 2026-11-25 left a list of sites "frame-counted, no visible effect found"; the
gas cloud's sites were on it until the cloud lit itself in play. Each open site is now
identified from the code, and its inputs are read where it runs. The tools:
- the generated code, read for what each site does and which routine calls it, and the
  DOL's tables for routines reached through pointers;
- a temporary probe build (not committed): patches that print a sample of the inputs that
  decide whether a step counts frames (the factor a step is multiplied by), run over ten
  scenes at 360 Hz: the cave log, the swamp start, the dark hall, the snow level, the
  dungeon, the canal, a castle, the town walkway, the bridge town and the night streets;
- GCN_READERS, GCN_STORE_VALUES and GCN_STORE_FREEZE;
- 60 Hz against 360 Hz from the same state: a log played at 360 Hz to a moment and on at
  60 Hz (GCN_VI_SCALE_AT, the later polls compressed six to one).

### The open sites

| site | what it is | class | fix or reason left |
|---|---|---|---|
| 80252620, 80252630, 8025263C | fn_8025260C, a matrix's rows multiplied by a scale vector, inlined into two callers (800A6168, 8024FFE0) that first copy a fresh matrix into place every frame | (c) not a step: nothing builds up from frame to frame; the value changes because the copied matrix does | left. Listed, the step code would raise the scale to the power s |
| 80181368 | the C-stick camera (fn_80181140, handed the C-stick's position): pushed up or down, a value at +0x3C moves by stick x rate once a frame, clamped | (a) | steps.txt, A. From the same state: 0.0172 a frame at both rates before (1.03 a second at 60 Hz, 6.19 at 360 Hz); after, 0.0029 a frame at 360 Hz, 1.03 a second. The sideways swing already followed time |
| 801627A4 and the six beside it | fn_8016246C, an effect (the dark hall, the title) stepped in fixed 10 ms substeps until the frame's time (its argument) is covered, at least one a frame: at 60 Hz two substeps a frame, as on the console; at 360 Hz one 10 ms substep every 2.8 ms frame | (a) | patches.txt 80162778: the substep length scaled by the step scale (src/framerate.cpp, fixed_substep). Each effect's clock, per second of game time: 1.16 at 60 Hz, 3.51 at 360 Hz before, 1.19 after (dark hall log, 16 effects) |
| 8014C138 | fn_8014C0D0: values lowered by its two float arguments multiplied; its one caller, fn_8014BEA8, hands it the frame's time and a rate | (c) | left. The time was the frame's time in every scene probed |
| 80181E74 | the C-stick camera's follow spring: its step is multiplied by the frame's time | (c) | left. 0.002781 at 360 Hz in every scene (0.0667 on one clamped long frame) |
| 8022AF3C, 8022AF58 | fn_8022AF0C, a vector added in place; called in the scenes probed only from two physics routines (80230A20, 80230E08), once a physics pass | (c) | left. With Physics at 60 FPS steps the passes keep the console's length, so each pass adds the same; without it each pass is a share of the frame's time |
| 802A1088 | the character state's approach (fn_802A073C): the step is a rate times the frame's time | (c) | left. The time was the frame's time in every scene probed |
| 80217CEC | not a count: it sets a flag to 1, which the frame clears again elsewhere | (c) | left. Listed, the step code treated the constant as an increment, which is what crashed the dark hall |
| 800C5B5C.. 800C53B4 | the gas cloud (fixed in a30fd1a) | (a) | fn_800C518C is in one class's table (803AF768), whose one constructor (fn_800C4F90) is called from one place, 802A21C8 in the character state routine; fn_800C5B04 is called only from fn_800C518C. Both serve Shrek's gas cloud and nothing else, and it now keeps its 60 Hz pace |

Asked whether the animation sites could be fixed per caller: in the ten scenes probed every
caller hands them the frame's time (or, for the vector add, a physics pass), so there is
nothing frame-counted to fix there. The earlier sweep saw them as frame-counted in some
scenes; those were scenes whose two routes went their own ways, and the physics passes.

### New ones

Store-rate pairs (60 Hz against 360 Hz from the same state, 4 s of game time each): the
cave log 20261126-183840 at four moments (the wall jumps, the combat arena with its punches
and kicks against the trainers, eating the onions that fill the gas meter, and gas used on
enemies), and the vent level's log 20261125-200941 (a town street). These diagnostic runs
part from their recordings early (frame 64 in the cave, 1071 in the vent level) because
the late-frame rush follows the host's speed and the diagnostics slow it; the two runs of a
pair are the same up to the switch, so each pair still compares one scene from one state.
The frame-counted sites they show that were not already known:

| site | what it is | class | fix or reason left |
|---|---|---|---|
| 8014B6DC | fn_8014AB6C, run from fn_8014BEA8's update in many levels (six classes' tables): a phase at +0xC8 of the object goes 0.4 radians a frame, wrapped at a turn, through the shared advance-and-wrap routine fn_80148F9C, whose other callers hand it an amount of time. Something small near the top of the picture in the town street, likely the hanging banners, oscillated six times as fast | (a) | patches.txt 8014B6D4 and 8014B068, the two moves of the step into the routine's argument, scaled by the step scale (src/framerate.cpp, scaled_move). Four objects, radians per second of game time: 24.0 at 60 Hz, 144 at 360 Hz before, 25.8-28.4 after (the few percent over 24 because under the late-frame rush some frames are longer than 1/360 s and take a larger step, while the figure counts 1/360 s a frame) |
| 80168498 | fn_80168418, particles: a value of each moves 0.05 a frame toward 0.7 and then flips about it every frame | (b) | left: only its own update reads it; frozen at its first value (GCN_STORE_FREEZE), not a pixel of the town street changed |
| 80119488 | the steam vents' emitter (fn_801192FC): an accumulator that gains rate x the frame's time and spends whole units on new particles | (c) | left; its equal steps at both rates come from the wrap |
| 8014BA2C, 8014BDC4 | fn_8014AB6C: the frame's time times a constant, wrapped the same way | (c) | left |
| 8000A7CC, 80019400, 8000A0D8 | the main loop's and the drawing's frame counts | (b) | left: nothing reads them but their own increment |
| 800E1664, 800E1720 | frame counts kept beside a sum of frame times | (b) | left: nothing reads the counts but their own increment |
| 80186DF8, 8016AA18 | words that jump by large amounts (handles, pointers) | (b) | left: read only by their own routine, or not at all in the window |
| 800A8074, 801B5DB0, 80187378 | flags cleared each frame | (c) | left |
| 8018A75C, 80181968, 80181970, 80188060, 8012EBCC, 8012EBD4 | copies of a value loaded from elsewhere | (c) | left; nothing upstream of them was flagged |
| 80014944 | a word read by a dozen routines that moves by about 18,000 a frame | (c) | left: by its readers and size the time base, not a count |
| 8002EEB0, 8003C86C, 8003C8AC, 8003C9C4, 8004A4AC, 8006E8C4 | engine bookkeeping in every scene: large integer moves (heap addresses, handles, a random state) and a double ticking by 2.5e-10 | (b) | left; not traced further |

Checked, against the build before these fixes (a30fd1a), all byte for byte at 60 Hz:
- the farm replay's RAM at 300, 600, 900, 1100 and 1300;
- the cave route: the cave log played at 360 Hz to frame 1000 and on at 60 Hz to 4500,
  RAM at seven frames (the C-stick used on the way);
- the 60 Hz copies of the town walkway, dark hall and snow logs, RAM at 600, 1200, 1800 and
  2100. In them the substep at 80162778 ran (the dark hall) and the phase's move at
  8014B068 (all three); its other move, 8014B6D4, ran in the vent level at 360 Hz, and at
  the scale 1 it is the plain move.

Not covered, and why:
- The dungeon log (20261125-171452) and the boss: logs recorded at 360 Hz before the vent
  and later fixes part from their recordings within the first few hundred frames now (the
  fixes change what happens at 360 Hz), so the boss, its attacks and the dungeon could not
  be reached from the user's logs. The vent level's moment is a town street, not the boss.
- Flame breath, power-ups and end-of-level screens: none of the user's recent logs reach
  them (they stop in the training level's fire pit).
- 8016AA18: written in the town street but not read in the window; what it is is unknown.

## A bellyflop press that did nothing at 360 Hz (2026-11-27)

The user, playing through at 360 Hz with Input buffering, physics steps and smoothing on: now
and then X in the air for the bellyflop did nothing, as if never pressed (log
20261126-232201, video Replay 2026-11-26 23-22-27 at 0:26, a jump beside a pillar in the
castle courtyard).

How the game takes the press:
- The pad routine (fn_8001491C, the input object at r13-0x6CAC) runs once a frame. It copies
  last frame's buttons to +4 of its block and builds this frame's at +0 (A is bit 0x20, X
  0x80). "Newly pressed" is set now and clear at +4, so an edge lasts exactly one frame.
  Across the replay of the user's log there was one pad update in every one of 9769 frames:
  no press is lost between pad reads.
- Three airborne states take X for the bellyflop: the jump (update fn_80294E94), the fall
  (fn_80297824) and the wall jump (fn_802961B4, vtable 803B2B60, entered from the fall with A
  against a wall). Each needs all of:
  - the ability flag (byte 8045B609);
  - the character's air-move count at +0x88 of its data still 0 (set by the bellyflop,
    cleared only by the ground state's entry, fn_80294554);
  - the state's own update count past 1;
  - a per-character check through its vtable returning 0;
  - X newly pressed in that frame.
  The bellyflop is then the call to fn_80113914.

What ate it. The jump's and the fall's update counts are listed in steps.txt (80294EE0,
80297870) so that their ground checks come a 60 Hz frame after takeoff (the short-hop fix,
Input buffering). Scaled, a count steps only on the frames a 60 Hz frame ends. It reaches 2
six to eleven frames after the state begins at 360 Hz, and the fall's count starts at 0 when
the fall begins between such frames. An X that is newly pressed in one of those frames is
refused, and the edge is gone by the next. At 60 Hz the same press is seen a frame later, when
the count is already 2. Scripted from the courtyard's restart RAM (A held 20 60 Hz frames, X
for 2, one jump per delay; watch build, store values of the bellyflop's two stores):
- 60 Hz: every X from one frame (16.7 ms) after takeoff to the landing started the bellyflop.
- 360 Hz, 11df0af: X 2.8-19.5 ms after takeoff did nothing (seven delays). So did X at
  400-420 ms, just as the jump turned into the fall at its top: seven of eight delays there.
  Everything between and after worked.
The user presses X about 0.4 s after A, near the top of the jump, which is the second window.

Fix (src/framerate.cpp air_count and air_gate; patches.txt 80294EE4, 80297874, 80295654,
80297FE4). Each count's store also notes how many frames its state has run. The bellyflop
gate's load of the count reads it as 2 once the state is past its first frame, while the
count's site is scaled. The counts themselves, and the ground checks they gate, are
unchanged. With the fix, at 360 Hz every delay above started the bellyflop, from one frame
(2.8 ms) after takeoff. At 60 Hz, and with Input buffering off, the load is the plain load.

Checked against the build before (abd86bf, the 11df0af source):
- farm replay RAM at 300, 600, 900, 1100, 1300: identical;
- the cave route (360 Hz to frame 1000, 60 Hz to 4500, RAM at eight frames): identical;
- the courtyard jumps recorded to a log and replayed at 60 Hz (21 bellyflops), RAM at 1000,
  2000, 3000 and 4000: identical, and the old build twice the same;
- the same log at 360 Hz with Input buffering off, RAM at four frames: identical.

Not this. The one press a replay of the user's log refused for another reason is the game's
own rule. The replay parts from the recording within its first 200 frames, since restart replays are not yet
exact, so the user's own moment could not be replayed. In that replay Shrek bellyflopped,
fell past a wall, and pressed A against it: a wall jump. The air-move count was still 1 from
the bellyflop, and only landing clears it, so the next X did nothing. That is the same code at
60 Hz. The video at 0:26 shows Shrek at the top of a pillar before the press, which may be
either case.

Left: the wall jump's own update count (80296200) is not in steps.txt. Its ground check
comes 2.8 ms after it starts at 360 Hz, as the jump's did before the short-hop fix; nothing
wrong has been seen from it.

Test notes:
- Two scripted runs from one working folder at once share its restart_ram.bin. One of them
  boots cold and plays somewhere else.
- Scripted runs are not repeatable after a few hundred frames, since the clock starts from
  the host's time. A scripted run recorded to an input log and replayed is repeatable, and is
  how builds were compared here.
- A hidden run with frame dumps can take a different path from a headless one under the
  same log.

## Input logs off by default: Debug > Save input logs (2026-11-27, gcn-recomp 1b33a65)

The user asked whether the game saves inputs after every level, and for a switch, off by
default. It did: every launch wrote saves/inputs/<time>/ (inputs.txt and a copy of the card),
and every level this game loads by restarting in the process another, with a 24 MB
restart_ram.bin. The user's build had 45 of them, about 960 MB.
- The options menu has a Debug tab with Save input logs (settings.ini `[debug]
  save_input_logs`), off by default, in no preset.
- Off, nothing is written to saves/inputs and the folder is not made.
- Turned off mid-run, the log ends there with its `# end` line. Turned on, the next level
  load (an in-process restart) or launch starts one.
- `GCN_SAVE_INPUT_LOGS=1` or `0` overrides it for a run. `--no-input-log` and
  `--input-log=<dir>` override both. `--replay` plays either way.
- Nothing else is written on every run: saves/restart_ram.bin is the restart's own hand-over
  and is removed once read; the other dumps each need their own variable or a crash.

Checked, in scratch folders with their own settings.ini and card:
- **Off, no key in the file.** The user's boot-to-first-level log was replayed through its
  restart: no saves/inputs. A cold boot to a new game file (START, START, A) wrote the card
  as before.
- **On.** The two logs and the restart's RAM, as before. A log recorded with it matched the
  previous build's line for line apart from its start time, and the RAM matched at frame 700.
  A cold-boot log recorded with it replays to the recording's RAM at frame 1250.
- **The override.** `GCN_SAVE_INPUT_LOGS=1` with the setting off logs; `=0` with it on writes
  nothing.
- **Mid-run, with a temporary probe that flipped the switch at a pad poll.** Off at poll 3000
  ended the log at `# end 3000`, and the restart made none. On at poll 3000 made none until
  the restart, which made one with its RAM.
- **Farm replay** RAM at 300, 600, 900, 1100 and 1300: identical to 4565130.

Known limitation: a replay of a log started at an in-process restart (one with a
restart_ram.bin) is not exact. It reports parting from its recording within about the first
200 frames (the courtyard log 20261126-232201 at frame 151-173) and then goes its own way, so
a moment late in such a log cannot be replayed. A fresh boot from the restart's RAM does not
rebuild everything the in-process restart carried on (gcn-recomp docs/diagnostics.md, "Input
logging and replay"). A log from a cold boot replays exactly. Not fixed here.

Test note: two runs replaying the same log folder at once both write its memcard_replay.raw,
and a log one of them records can get an empty card copy. Copy the log for each run.

## Short wall jump just before landing at 360 Hz (2026-11-27)

The user, testing the bellyflop at 360 Hz (Input buffering, physics steps and smoothing on):
now and then a short hop while holding the jump button, pressed as they let go of X just
before landing; not in Dolphin (video Replay 2026-11-27 11-19-46, logs 20261127-111853/
-111900/-111913).

The bellyflop's states, by vtable: dive 803B2B00 (update fn_80298C58), impact 803B3120
(fn_802A35F8), recovery 803B2AD0 (fn_80299320), then the ground state. The dive and the impact
check each frame that X is still held, and hand over to the plain fall state when it is not:
letting go of X cancels the bellyflop. At 60 and 360 Hz they take the same time (dive 350 ms,
impact ~330 ms, recovery ~240 ms). Their constructors were logged with GCN_STORE_VALUES over
80113000-80114000 and 80298D00-80298D80, where each state's vtable is stored.

From the fall, A against a wall starts the wall jump: lead-in 803B2BC0, then state 803B2B60
(update fn_802961B4, a copy of the jump's). Its gates are its own count past 1, the
wall-jump count +0x84 below a limit at +0x48, and a wall found by fn_802A2D60. Like the jump,
it counts its own updates twice (+8 at 80296200, +0x20 at 802974E8), and from a count past 1
it checks the contacts for one facing up, which ends it. Those two counts were not in
steps.txt, so at 360 Hz the check came 2.8 ms after the wall jump started.

Measured in a replay of the courtyard log 20261126-232201 (no rush). The replay parts from the
recording but repeats itself exactly, and in it Shrek falls down a pillar's side after a
bellyflop cancelled by releasing X. Copies of the log had the next A press moved; without A,
the fall lands at frame 4775.
- **360 Hz, before:**
  - A at any frame from 4687 to 4772: a full wall jump, 144 frames (400 ms).
  - A at 4773, 4774, 4775 (the last ~8 ms before the landing): the wall jump ended after 2-3
    updates, still touching the floor, and went to the fall and the ground in the same
    frame: a short hop.
- **60 Hz** (the same replay switched to 60 Hz at frame 4700, GCN_VI_SCALE_AT, later polls
  compressed): A at every frame to the landing frame itself gave a full wall jump of 24
  frames (400 ms).
- **Fix:** 80296200 and 802974E8 listed in steps.txt (`A`) and tied to the Input buffering
  switch with the jump's (src/options.cpp). The wall jump's bellyflop gate gets 4565130's frame
  counting (patches.txt 80296204, 80296974; air_count and air_gate take a third slot).
- **360 Hz after:** A at 4773, 4774, 4775 all gave full wall jumps (143 frames).

Checked against the build before (2fdd3ba), byte for byte:
- farm replay RAM at 300, 600, 900, 1100 and 1300;
- the cave route (360 Hz to frame 1000, then 60 Hz), RAM at eight frames;
- the courtyard jumps recorded to a log and replayed at 60 Hz (21 bellyflops), RAM at four
  frames;
- the wall-jump replay switched to 60 Hz with A at 4712 (a 60 Hz wall jump), RAM at 4700,
  4720, 4740, 4760 and 4800;
- the courtyard log at 360 Hz with Input buffering off, RAM at four frames.

Scripted bellyflops on open ground (A held, X pressed, X released at 200-600 ms, A again at
0-400 ms after, at 60 and 360 Hz) never gave a short hop. Nor did single-frame steps of A
around the landing after a cancelled impact. There, A pressed before landing and held does
nothing at either rate (no wall), and every jump from the ground lasts its full 384-398 ms.
So the user's short hops are most likely wall jumps started just before landing by the
pillar, where they were playing.

A jump one or two frames after a landing, with Smooth physics motion (2026-11-27, same day).
In the same replay, a plain jump pressed one or two frames (3-6 ms) after that landing from a
long fall was still cut at 360 Hz: jump 4776, fall and ground at 4783. Pressed 3 or more
frames after it, it was full, and at 60 Hz it is full.
- Which part: the A press was moved again, with the logged options changed mid-fall
  (`option <poll> <key> <0|1>` lines added to a copy of the log). With Smooth physics motion
  off, A 1, 2 and 3 frames after the landing all gave full jumps, with Physics at 60 FPS
  steps on or off. With it on, 1 and 2 were cut. Smoothing shows the game's own code the
  bodies blended up to a physics pass (4.2 ms) behind, and the jump's ground checks query
  contacts with them: just after a landing they still found the floor. The game does not
  write the body's position there: a temporary probe on smoothing's hand-back of the exact
  state saw no write.
- The jump (and the wall jump) checks from either of its two counts: the first count's
  load gates one block of contact checks, and the second count's compare (+0x18; +0x20 in
  the wall jump) gates two more. Delaying only the first left the hop cut at the same frame.
- Fix (src/framerate.cpp air_check, air_check_value; patches.txt 80294F58, 80296278 for the
  first counts' loads, 80295EF0 and 802974F0 for the second counts' compares). While
  smoothing is in force (src/physics_steps.cpp phys_smoothing_active), the checks wait until
  a 60 Hz frame and a pass (1.25 frames of 60 Hz time, from the frame counting air_count
  keeps) have passed since the state began. That is 9 frames after takeoff at 360 Hz instead
  of 7-12. With the patch at the compare the recompiler no longer fuses it into the branch,
  which then tests the condition register the patch sets. At 60 Hz, with Input buffering
  off, or with smoothing off, the count and the compare are the game's.
- 360 Hz after: A 1, 2 and 3 frames after the landing all give full jumps; the late wall jump
  (A at 4775) is full, 143 frames; an ordinary jump is unchanged. A jump into a low ledge
  now ends up to 4 ms later with smoothing on, which is the lag smoothing already gives
  everything else.
- Checked against a966a58, byte for byte at 60 Hz: farm replay RAM at 300, 600, 900, 1100,
  1300; the courtyard jumps replayed at 60 Hz (21 bellyflops), RAM at four frames; the cave
  route and the wall-jump replay switched to 60 Hz, each with smoothing off in its log (RAM
  at eight and five frames, both sides of the switch); and 360 Hz with Input buffering off,
  RAM at four frames. With smoothing on, the cave route and the wall-jump replay differ from
  their first dump, at the frame of the switch: in their 360 Hz part, where the change acts.

## A wall jump pressed at the top of a jump did nothing at 360 Hz (2026-11-27)

The user, at 360 Hz (Input buffering, physics steps and smoothing on): moving toward a wall
and pressing A, Shrek sometimes did not wall-jump; never in Dolphin at 60 FPS (video Replay
2026-11-27 15-17-12, logs 20261127-151611/-151617/-151632).

In the log 151632 the user jumps into a wall corner with the stick held toward it nine times:
A held ~0.35 s, released, and pressed again ~0.1 s later, about 0.4-0.5 s after takeoff, so
near the top of the jump, where the jump state hands over to the fall state.

How the fall takes a wall jump (fn_80297824). From its own update count past 1 (steps.txt
80297870, scaled with Input buffering) it runs a block that only looks for a wall beside the
character: a contact query (fn_802A2D60), lists of its own built and freed, and the wall-jump
count +0x84 below its limit +0x48. Nothing else of the state's or the character's is written
there. A wall found allows a newly pressed A, which starts the wall jump (803B2B60), and sets a
pose value. Scaled, the count reaches 2 only 6-11 frames into the fall at 360 Hz, and a press
is newly pressed for one frame only. So an A in the fall's first 17-31 ms, right at the top of
a jump, did nothing.

Measured at the pillar of the courtyard replay (20261126-232201, no rush): the log ended
after Shrek lands beside the pillar (`# end` at poll 29100). Then the script jumped with the
stick held right, toward the pillar (A at 4820, held 120 frames), and pressed A again.
- **360 Hz, before:**
  - The fall began at 4963.
  - A at 4950-4962 (the jump's last frames) and from 4974 on: wall jump.
  - A at every frame tested from 4963 to 4972: nothing.
  - The same with physics steps and smoothing off from just before (logged option lines):
    A at 4966 and 4970 did nothing. So it is the count, not the physics.
- **60 Hz** (switched at 4790, after the log's end, so no polls to compress):
  - The fall began at 4818.
  - A at every frame from 4816 to 4824, through the fall's first frames, wall-jumped.
  - At 4814 Shrek was not at the wall yet.
- **Fix:** patches.txt 802978E8, the fall's load of the count for that block, goes through
  air_gate (4565130). It passes the fall from its second frame while the count's site is
  scaled. At 60 Hz, and with Input buffering off, it is the plain load. The pose value can
  now change from the fall's second frame at 360 Hz, rather than 6-11 frames in. At 60 Hz
  it does from the second.
- **360 Hz after:** A at 4963, 4964, 4966, 4968, 4970, 4972 all wall-jump. With steps and
  smoothing off, 4966 and 4970 too.

Checked against bbeb6ca, byte for byte at 60 Hz: farm replay RAM at 300, 600, 900, 1100,
1300; the courtyard jumps replayed at 60 Hz (21 bellyflops and their falls), RAM at four
frames; the wall-testing log 151632 played at 60 Hz from its start (4 falls), RAM at six
frames. No 60 Hz run reached a wall jump, so it rests on the code: at 60 Hz the count's
step scale is exactly 1, and air_gate returns the count as loaded. The runs that switch
from 360 Hz to 60 Hz (the cave route, the pillar) differ from their switch on, because the
fall's count is scaled whatever Input buffering says and the change acts in their 360 Hz
part.

Not changed: the jump's own copy of the block also holds its ground check (the short-hop
fix), so the jump still takes a wall jump only from that check on: 17-31 ms after takeoff,
or 25 ms and more with smoothing (bbeb6ca). An A that early in a jump is no wall jump at
60 Hz either for its first 16.7 ms. The wall jump's own repeat is the same.

## Level-load logs replay exactly now (2026-11-27, gcn-recomp b1f6125)

Replays of the logs this game starts at each level load (an in-process restart) had parted
from their recordings within a few hundred frames. That made the user's bug reports
unreplayable: the GOOD JOB buzz, a missed wall jump, and the short hops all had to be
measured on scripted routes instead. The user asked for it fixed, for the future.

What it was, measured on the user's session of 2026-11-27 18:13 (logs 181331 the cold boot,
181337 and 181348 two level loads, at 360 Hz with late frames at once, CPU 8x):
- Most of it was the replays, not the restart. The refresh rate, late frames at once and
  the CPU speed shape the guest's timeline, and they were not in the log, so a replay ran at
  the replayer's settings. With late frames off (as my replays had been run), a replay of
  181348 parted at frame 24; with them on, at frame 367, by 4 polls. A scale of 6.006
  instead of 360/59.94 = 6.0060060060... made no difference here.
- A controlled session (the cold boot replayed through its level load, recording) and a
  replay of its level-load log from restart_ram.bin matched byte for byte, unpaced and
  paced. So a level-load log alone can replay exactly; the user's still parted at 367.
- Fix 1, in gcn-recomp: a replay that meets the restart its log ended at goes on with the
  next log of the session (the one whose `# restart` line is the clock where it stands),
  through an in-process restart, as the session did. `--replay=<cold-boot log>` then plays
  the whole session. The user's three logs: no parting, the replay ended on the last log's
  last poll and frame (35047, 10842), and it showed GOOD JOB and played the jingle at the
  cow, as the user's video does (the jingle matched the user's recording's at correlation
  0.74, against 0.64 for Dolphin's).
- Fix 2: those three settings are logged (`setting <poll> <key> <value>`, every log starting
  with them) and a replay runs at the recording's unless GCN_VI_SCALE, GCN_VI_RUSH or
  GCN_CPU_SCALE (or their _AT forms) set them.
- Fix 3: a replay records the clock jumps it replays into its own log, so a log made while
  replaying replays in its turn (before, it had only the live jumps and parted at once).

Checked:
- A session recorded with the new build (a cold boot and a level load, 360 Hz, late frames
  on, CPU 8x) replayed from a folder set to 60 Hz, late frames off and CPU 1x, with no
  overrides: RAM identical at 600, 1200, 1400, 1800 and 2300, across the level load.
- Farm replay RAM at 300, 600, 900, 1100, 1300, and the cave route, identical to e331b4f's
  build.

For older logs (no setting lines), replay with the recording's settings:
GCN_VI_SCALE=6.0060060060060065 GCN_VI_RUSH=1 for the user's 360 Hz, and start from the
session's cold-boot log with all its logs in one folder.

## The buzz in the GOOD JOB jingle at 360 Hz (2026-11-27, gcn-recomp ddaac6b)

The user heard a buzz in the task-complete jingle at 360 Hz that Dolphin does not have.
Replayed from the user's session (chained level-load logs, 360 Hz, late frames at once):
- The DSP mixed the jingle correctly; the per-frame mix had no repeat in it. The audio DMA
  played one 5 ms block nine times in a row 0.55 s into the jingle: the game had not queued
  its next buffer.
- The game saves to its memory card at that moment (a 600 ms frame of virtual time). The
  AI DMA's interrupt was raised and not acknowledged for 44 ms while the guest sat in the
  OS idle loop with interrupts on.
- Every idle wait made a catch-up jump (the user's host was behind), every jump brought the
  card's next interrupt due, and the guest took that one first each time.
- The host was behind because the card emulation wrote the whole card file after every
  128-byte page of the save, on the guest thread: 746 ms of host time for that 600 ms frame.

Fixed in gcn-recomp: the card file is written on a thread of its own (443 ms for the frame
now), and a catch-up jump stops at the next event, so the guest answers each interrupt.
At 60 Hz the same stall happened, shorter and just before the jingle sounds.

Checked: farm replay RAM at 300-1300 and the cave route identical to b1f6125's build; the
user's session replays to the same RAM, and the card the save leaves is the same file.
Not checked live: the user's own 360 Hz play through the save (a replay keeps the jumps
its log recorded, so it still has the buzz).
