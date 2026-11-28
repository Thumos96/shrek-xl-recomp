# Graphics back end notes

The renderer is an **OpenGL 3.3 core profile** back end behind a GX front end that runs
vertex decoding and the transform on the CPU (most lighting, texgens, transforms and, on
desktop GL, decoding in the vertex shader: "Lighting on the GPU, and per pixel", "Texgens on
the GPU", "The transform on the GPU", "Vertex decode on the GPU"), and generates one fragment
shader per TEV configuration. On macOS the system framework is linked directly; elsewhere a
vendored glad loader resolves the entry points.

## Threads

Four threads share a frame, besides the renderer's:

- **The guest** runs the game, and skims the GX command stream as the game writes it
  (`gx::skim`, `gx/cmd.cpp`): it walks the commands, copies each complete one into a queue
  with display lists inlined, and keeps the frame protocol itself. It copies a run of
  commands at a time, ending a run only at a display list (copied by the recursion) or a BP
  write that syncs: one `vector::insert` per command was a fifth of the guest thread's time
  in a scene of many small draws. At a draw-done it waits
  for the front end to catch up and then raises the signal, at the same guest instruction
  as when everything ran inline, so replays stay exact. A PE token is raised at once, and
  the wait moves to where the game reads the token register: what a token promises is
  only that the GPU has got that far by the time the game looks. It also counts frames at
  the display copy, which scripted input and the guest checks key on.

  A game that sets a token after every skinned model and reads it back straight away still
  waits at each read for the front end to decode everything drawn before it, which by
  then is the whole world. Two things cut that. The guest hands commands over in 4 KB
  chunks rather than 64 KB, so the front end has usually started on what is waited for
  (and each side wakes the other only when it is asleep: a notify per chunk was a futex
  syscall each time on Android). And a game can turn on draw-sync lag
  (`gx::set_draw_sync_lag`): a token read returns the latest token issued before the last
  frame boundary -- a GPU a frame behind, as real hardware usually is -- which the front end
  has nearly always passed, so the read does not wait; a game that reads one over and over
  without issuing another is waiting for the GPU to free something, and after eight reads
  gets the latest. Both are functions of what the guest did, so replays stay exact.
  `GCN_GX_TOKEN_EAGER=1` waits at every token as before; `GCN_GX_TOKEN_LAG=0` or `1`
  overrides the game. `GCN_STALLS=1` prints how long each thread waits on the others.
- **The front end** (`gx/fifo.cpp`) runs `gx::process` on the queue: register loads,
  vertex decoding, pixel-state snapshots, textures. Vertex arrays and textures are read when
  it reaches the draw, as the hardware reads them.
- **Two transform workers** (`XfDraw` in `gx/xf.cpp`) transform and light each submitted
  frame from per-draw snapshots of the XF state, copied a sixteen-word block at a time as
  it changes. They take the frame's draws 128 at a time from a shared counter
  (`XfShare`): split into equal shares of vertices, one per thread, a frame of lit, skinned
  models beside plain ones gave one share two and a half times the other's work. A vertex
  is transformed straight into its draw's packed vertex (`Batch::packed`, which is a
  `GpuVertex`'s leading bytes), and `Batch::verts` gets only what the renderer reads back of
  a 3D draw -- the position and the vertex's source -- or the whole record for a 2D draw
  (`fit_uv_gradients` reads its texture coordinates) and under `GCN_DRAWLOG`. Written whole
  and then copied, each vertex cost 136 bytes more of stores, and the copy's 64-byte load
  stalled on the narrow stores just made to the record it read: that copy was the
  workers' largest single cost, and at four workers a scene took 0.6 of a core less
  without it. On Linux
  and Android they run at a lower priority than the other threads (`GCN_WORKER_NICE`, 5 by
  default): a headset gives an app three cores, and in a heavy scene the guest, which sets
  the pace, spent 90-190 ms of each second runnable and waiting while the transform held
  its core. With the workers at nice 5 that was 45-110 ms and the scene a frame a second
  faster; the guest also contends with the frame loop and the front end. Batches reach the renderer through their queue in the order they were
  made, including a batch with nothing to transform (a copy alone): handed to the renderer
  directly, such a batch overtook the pass before it, still in the queue, and a game that
  clears a strip of the EFB with a copy between its two half-frame passes had the strip
  cleared a pass early -- a band of the last pass's pixels across the middle of the frame. A draw's plan -- texgens, channels -- and the cached matrices and lights are
  kept while the snapshot they came from is the same one, since a room's display lists are
  thousands of four-vertex draws under one set of registers.

**Latency.** Each queue between the threads fills when the stage after it is the slow one,
and the picture is then as many frames behind the guest -- and behind the sound, which
follows the guest -- as the queues hold. The front end's was bounded only at 8 MB, which
is dozens of frames of a light scene, and the render queue held eight: a map screen whose
renderer was the slow stage trailed the controls by most of a second. Now the guest may be
one frame ahead of the front end (`kFeMaxFrames`, waited for at the end of a frame), the
transform holds one frame and the render queue one: three frames from guest to screen at
worst, at the frame rate two of each gave. `GCN_STALLS` prints the figure.

Because the front end reads vertex arrays and textures when it gets to them, what it reads
of memory the guest rewrites every frame depends on how far behind the guest it is. Frames
are byte-identical run to run, but a change to the pipeline's timing can move a handful
of pixels where such data is drawn: a first-person game's HUD and visor edges moved by up
to 61 of 255 at a few hundred pixels when the transform got faster, and matched exactly
with the front end inline (`GCN_GX_SYNC=1`) either way.

`GCN_GX_SYNC=1` runs
the front end inline on the guest thread again, `GCN_XF_SYNC=1` the transform; the
diagnostics that read transformed vertices early select the latter themselves.

Stores to the write-gather pipe's address are appended to its line buffer inline in the
generated code (`gp_store32`, `gp_store16` and `gp_store8` in `recomp.h`) rather than
through the MMIO decode; a game's CPU skinning stores every vertex that way, and a
particle system every draw's opcode, count and indices.

Each 32-byte line then goes through `gp_flush32`, which is per line rather than per
command because when the guest sees a sync (a token, a draw-done, the CP's pointers and
interrupts) has to stay exactly where it was. A scene of rain and fire measured 30,000
lines a frame, nearly half of them into the game's own buffers with the pipe redirected. So
the per-line path is kept short where that is exact by construction:

- **A command still arriving is not parsed again.** `skim` reports the whole length of a
  command it stopped short of, and `cp_feed` appends lines to it without calling the parser
  until that many bytes are there (`g_pending_need`). About two thirds of the lines that land on
  a partial command in that scene were skipped this way.
- **A redirected pipe skips the drain.** While the CPU is unlinked from the GP's FIFO, the
  CP's write pointer cannot move, so after a drain that read everything (`g_cp_settled`,
  cleared by any CP register write) another drain would find nothing and rewrite every
  register with what it already holds.

The tempting larger step, draining every N lines instead of every line, is not exact: a
sync in the stream raises its interrupt at the line that carries it, and the guest takes
it at its next backward branch, so a drain made later delivers it later. Earlier attempts
to drain at other points broke games' frame protocols outright (see `gp_flush_partial`).

What does cost the guest here, in a game that draws its scenery from display lists, is
inlining them: the skim copies each list it is called with into the batch, since the game
may rewrite the list's memory before the front end gets to it. One game called some 2,200
lists a frame, 2.1 MB, against 168 KB written through the FIFO itself, and the copy was
about 6% of its guest thread, as one hot instruction in the C runtime's `memcpy`. Two
changes to the per-line path were measured and left out: passing a multi-line draw's
bytes straight to the batch instead of gathering them in `g_pending` first, and an append
buffer instead of `std::vector::insert`. Both were exact, and together they came to about
1%, within the spread between runs.

**The display-list cache** (`dl_call` in `gx/cmd.cpp`) takes the copy out. A list the skim
has copied before is kept, and while its bytes and the sizes of the vertex formats its
draws use are what they were, the batch carries a reference to the kept copy at the
offset where the list would have been inlined (`SkimOut::Ref`), and the front end
processes it there (`process_batch`). `SkimOut::size()` counts a referenced list as inlined,
so every byte count the guest and the front end synchronise by is unchanged. Only lists of
draws and XF and indexed loads are kept; one that writes BP or CP registers or calls
another changes what the skim tracks, and is skimmed every time. A list found rewritten
three calls in a row is skimmed as before for its next 256 calls, and the cache starts over
past 64 MB of kept lists. `GCN_DL_CACHE` picks the check made at every call: `hash` (the
default; four CRC32C lanes, 128 bits, with SSE4.2 or the ARMv8 CRC instructions, FNV lanes
elsewhere), `compare` (byte for byte against the kept copy) or `0` (no cache).

Measured on that game (every one of its 2,216 calls a frame a hit): exact (a replayed
route's RAM and frames identical with `hash` and `compare`), and the guest thread's GX
work about halved -- the copy went from 472 to 136 samples of 4,400, the skim from 134 to
70, with the hash at 56. But the frame rate did not move: the guest waits at each
draw-done for the front end to finish what it was handed (`GCN_STALLS`: 0.65 to 1.0 ms a
frame), so the time it saved went into that wait, and the front end (`draw_impl`) set the
pace. Skipping the check altogether, the most that page write tracking could give, was no
faster either, which is why the cache hashes rather than tracking writes.

Once the guest thread set the pace, the cache's own bookkeeping was a few per cent of it,
in a profile where the GX path on that thread was about 15% in all. The changes below keep
every byte the front end sees the same:
- The map lookup (a hash and a walk of a bucket's list, out of cache) was 2% of the thread.
  Lists are called in the same order frame after frame, so each entry keeps the one the
  call after it looked up (`DlEntry::next`). A call tries that guess first and goes to the
  map only when the guess is wrong. The map's hash is one multiply rather than MSVC's
  byte-at-a-time FNV.
- A chunk refers to a kept list by plain pointer (`SkimOut::Ref`), not by a `shared_ptr`
  copied per call. That copy was an atomic increment on the guest thread, and the decrement
  came on the front end's, both on one cache line, 2,200 times a frame. A list the cache drops
  (rewritten, or the cache starting over) goes into the keep list of the chunk being built
  (`SkimOut::keep`, by way of `g_dl_retired` in cmd.cpp until the next call). The front end clears that chunk only after every
  chunk handed over before it, which are the only ones that can still refer to the list.
Together: unpaced, 331-333 to 339-340 fps over three rounds. Frames and RAM of a replayed
route are identical with `hash` and with `compare`. Two hand-over changes were tried and
left out. Counting a referenced list as 16 bytes towards the 4 KB hand-over, not its
length, was slower (334-336 fps, with the guest waiting more). Waking the other thread
after the unlock rather than under it was the same (339).

The front end's two largest costs there were then the triangle strip's indices, a branch
on parity per triangle (now two triangles a step, the same indices), and the texture hash,
run over every texture each frame: it names textures to a game's hooks
(`render_set_texture_override`) and stays as it is, but a cheaper `bytes_check` now decides
whether the texels changed and the hash runs only when they did. The front end went from
77% to 66% busy; the frame rate stayed within run-to-run noise, because no stage is the
limit on its own any more. On an eight-core desktop at about 210 fps (4.75 ms a frame) the
guest, the front end, the transform threads and the renderer were each busy about 3 ms of
it, the GPU was not the limit (1x and 3x internal resolution gave the same rate), and the
game's one draw-done a frame held the guest about 1.1 ms while the front end drained. Each
stage waits on the next through queues a frame deep. Things tried that were slower:
a deeper transform queue (`GCN_XF_DEPTH=2`, 191 against 210 fps), six transform threads
(198), decoding each draw at once (`GCN_DECODE_DEFER=0`, 164), and flushing the deferred
decode every 8,000 to 130,000 vertices instead of when the front end idles (179-206). What
is left is the drain itself: the guest has to wait there because the front end still reads
guest memory (vertex arrays, textures, indexed loads) after the skim has passed the
commands on, and only a front end that took everything it reads at skim time could let the
guest run on.

On the front end, `decode_vertex` used to copy each vertex's normal into the "last normal"
the transform unit keeps for vertices without one. The reader had just stored those floats
one at a time, and the wider load that copied them could not be forwarded from those
stores, so the core waited for them to land: a tenth of the front end's time in that
scene. The copy is now made once at the end of each draw (`g_last_nrm`), which is the same
thing, since a draw's layout either carries normals or does not.

**Guest memory at a fixed address.** On Android the 1 GB guest reservation is mapped at
`GCN_MEM_BASE` (0x2000000000), and the generated code adds that constant rather than
loading `g_mem`: compiled without strict aliasing, it had to reload the pointer after every
store. That made 6% of the guest thread's time in a heavy room and under 1% in a
particle-bound cutscene. `mem_init` stops with a message if the address is taken. Other
platforms keep the variable.

## Shader cache

Each TEV configuration is compiled the first time a draw uses it, mid-frame. Every key
compiled is appended to `saves/shaders.bin`, and the next run builds all of them before the
game boots. Deleting the file is always safe. The startup line reports what happened:

```
[shaders] 29 programs from cache (0 from binaries, 29 compiled, 0 of them from the game's key list) in 44 ms
```

The header holds a version and the size of `ShaderKey`; bump `kShaderKeyVersion`
(`shadergen.h`, until 2026-10-19 `kCacheVersion` in `render_gl.cpp`) whenever a key
field's meaning changes (a new field changes the size by itself). The record's own layout
has a revision of its own above that (`kCacheRevision` in `render_gl.cpp`), so that it can
change without the key, and the games' key lists, changing too. Revision 1 (2026-11-23)
gave each record its key's draw states and the header a word of flags ("Warming programs",
below); a file of revision 0 is read and written again in revision 1 at once, keeping its
keys (`[shaders] the cache file is now of revision 1`). A file with any other header is
replaced (`[shaders] replacing unrecognised cache`). It used
to be only skipped. The programs compiled after that were then appended behind the old
header, so the file was skipped on every later run as well. From the version bump on
2026-10-12 to 2026-10-13, every run compiled every program in the middle of play, about a
thousand of them at 15-40 ms each on a Quest 3, while the file grew to 60 MB that nothing
read. If the startup line is missing, look for that message.

**Keys are canonical** (`canonicalize_shader_key`): everything `gen_pixel_shader` does not
read is cleared before a key is used -- the order of stages past the last, swap tables no
stage refers to, an indirect command's matrix and format where no indirect stage stands
behind it, the comparisons of an alpha test that always passes (always AND always, always
OR anything, and the rest). The registers keep whatever a game last wrote to those parts, and
keyed raw a game that sets up only the stages it uses gets a program per leftover: one
cache had 23,673 programs for 2,193 distinct keys (2,108 distinct sources), took 47 s to
restore from binaries on a Quest 3 and held 133 MB. Keys read from an older file are made
canonical too, and duplicates dropped, so the file shrinks on its next rewrite without a
version bump: a canonical key generates the same source as the raw one, so a stored
binary's source hash still matches. That equality is the invariant to keep when the
generator starts reading a new field -- clear nothing it reads. A check over a cache file
(generate each key raw and canonical, compare) is how it was established; the step that
also lowered `num_texgens` to the coordinates used was dropped because it changed dead
declarations in the source.

**Some state is a uniform rather than a key**, because a game changes it with the scene and
each change otherwise built every program on screen again, with nothing drawn differently:

- *Fog*, all of it -- whether there is any, its function and its projection (`u_fogmode`).
  Every program carries the fog code behind a branch on it. Keyed, a room whose fog came
  and went, or changed from linear to exponential, rebuilt each program in view.
- *The konstant each stage reads* (`u_kstage`, from `stage_konsts`), rather than its
  selector. A game sets the selectors per material and leaves a stage's as it was when
  the stage reads no konstant, and one object's program came in five variants that drew
  alike.

Over two sessions on a headset these took 494 programs built to 160. Fog in every program
moved some polygon-edge pixels by a few levels on macOS's GL against the build before, in
scenes with no fog at all: painting the fogged pixels a solid colour instead left the
frames identical, so it is the fog depth becoming an input every program reads, not the
fog being drawn.

**A game ships its keys** (`SHADER_KEYS` in `gcn_add_game`), so a fresh install compiles
what a play-through needs before the game starts rather than in the middle of play. The
list is `kShaderKeysMagic`, `kShaderKeysFormat`, then each canonical key once, in the order
first seen, with the draw states it was drawn in ("Warming programs"), the sample count
left out; no binaries, since a binary belongs to one driver. (A list made before 2026-11-24,
`kShaderKeyFormat` and the keys alone, is still read.) `tools/shader_keys`
(the `shader_keys` target of a desktop build, or built with the NDK's clang and run on the
headset over adb) makes one from any number of caches and earlier lists: `shader_keys
OUT.bin IN.bin...`. The build embeds it in a generated source that hands it to
`render_set_shader_keys` from a static initializer. At load, the keys the cache file lacks
are compiled after the file's own records, counted in the same progress, and the file is
rewritten with them (and their binaries, where the GL keeps them), so the next start has
them with the rest. Every key's listed states are then warmed with the file's, at the
sample count the run starts with. The list is read on every GL: until 2026-11-24 only where
the GL stores program binaries, so on the desktop a first start had nothing to build or
warm, and on AMD's driver -- which builds each program, and the universal shader, again at
the first draw in each state -- it froze for 0.3-3 s at a time through the first minutes of
play. The list is the game project's (it holds GX render states the game sets, nothing from
its disc): make it from the `saves/shaders.bin` of runs that went through as much of the
game as possible, e.g. replays of input logs from scratch folders, merged by the tool. A
list in another format is not read,
and says so (`the game's key list is in another format`); a version bump retires it with
the caches, and the next one is made from caches written after the bump.

The headset's progress panel says which kind of start it is: "Compiling shaders... (first
time startup only)" when the cache holds no binaries this driver will take
(`render_shader_cache_compiling`: no file, another driver, or binaries of sources that
have since changed, judged by the first record), "Loading shaders..." otherwise. The text
is a 5x7 font drawn with scissored clears like the bar, with glyphs only for the characters
those two lines use.

So many resident programs also slowed every texture the driver allocated. Texture uploads
on ES now go through immutable storage (`glTexStorage2D`) and one pixel unpack buffer per
batch; with the 23,673 programs loaded that took a batch of 47 new textures (5.7 MB) from
390-580 ms to 255 ms, and the first draw from them from about 100 ms to 2. With the 2,193
the same batch took 30-40 ms, and one of 87 (12.4 MB) 54-62 ms against 460 at first.

## Stereo scaffolding

`gx/render_gl.cpp` and `gx/shadergen.cpp` carry the stereo machinery: `render_execute_eye`,
the theater/stereo morph, the world-pitch rotation, and the eye grab/refraction handling. The
desktop frontend runs it through `--eye`. Where the eye stands beyond the game's camera is the
game's business: `render_set_eye_hook` takes a per-frame callback that returns a view
transform, a HUD transform and the draws to leave out, and a game project installs it.
Nothing here knows what the game is.

An eye takes a copy of the whole displayed frame for the game compositing its finished
picture, so it substitutes a grab of its own for it and does not count it as ending an
off-screen pass (`is_fullscreen_copy`). A copy of *depth* is never that, whatever its size:
a grab is of colour. A game that renders its flashlight's shadow map at the screen's size,
from the light, and copies it out as depth with a clear had that pass replayed from each
eye and the eye's colour grab sampled as the map, which lit everything the light fell on a
solid yellow. Depth copies are now render targets like any other: a clearing one ends an
off-screen pass, which the flat pass draws once and the eyes sample.

A clearing copy ends an off-screen pass only if the pass drew inside the rect it copies
(each draw's viewport within its scissor; `draw_inside_rect`). GX clears only that rect, so
a game can lift a small piece of the finished scene -- around a light, to draw its glow
there -- clear it, and leave the rest of the frame standing. Until 2026-10-20 any clearing
copy smaller than the screen ended a pass, and in a room that did this every frame the
whole world and everything in front of it were left out of the eyes: the eyes showed the
HUD on black while the flat frame was whole.

`render_set_frame_hook` is the other half: a game's look at every batch the renderer is given,
flat or stereo, before anything is drawn from it and before the eye hook, with the off-screen
passes marked. A game that follows something on screen in every view -- its player's vehicle,
for motion telemetry -- does its finding there, and its eye hook can then hand back what the
frame hook already worked out for the same batch. `render_first_person()` tells the frame
hook whether the eye will want it.

**A camera the game turns after the head.** A game that turns its own camera to follow the
viewer's gaze -- so that what the head looks at is on the game's screen, where its targeting
and its 2D overlays reach -- would turn the world under the viewer by the same amount. It says
how far it turned, from the guest thread, with `set_view_turn` (`render.h`): a quaternion in
the eyes' frame. The turn is pinned to where the guest has got in the command stream: the
guest hands over what it has gathered, queues the turn at that position (`g_turns` in
`fifo.cpp`), and the front end applies it as it reaches that chunk (`view_turn_reached` in
`xf.cpp`), into the batch it is building and every one after (`Batch::view_turn`). The first
version applied it on the guest thread, straight into the front end's batch; but the front
end runs up to a frame behind on a thread of its own, so the turn landed on whichever batch
it happened to be building, and now and then a frame of the world was drawn a frame's turn
off -- a single-frame jolt of the world while the camera moved, the HUD unaffected. Found by
replaying a headset session with the eye held still and measuring each frame's shift
against the last. `render_execute_eye` draws each eye through the frontend's view times that
turn (`apply_view_turn`): the world stays where the viewer saw it, and everything the game
places about its camera -- the HUD frame, view-space draws, the sky -- turns with the camera.
The frontends are untouched; the poses they publish (`vr::hand_pose`, `vr::eye_views`) stay
in the unturned frame, and a game takes the turn off them before setting them against its
camera. The morph between the panel and the eyes takes the turn at its panel end too, so a
game keeps it at the identity outside the view it turns.

A game's eye filter (`render_set_eye_filter`, `EyeFilter` in `render.h`) can call a draw
`EyeFlat`: a 3D model the game composes into its 2D picture -- a character's face in a
window of the HUD -- drawn with a frustum of its own into a viewport the size of that
window. Its positions are in a little scene of its own, so an eye that took it for world
geometry floated it at that scene's depth, out of step with the HUD frame around it, and
uncomfortable to look at. An `EyeFlat` draw is painted on the HUD frame instead, through its
own projection and then its viewport, which is exactly where the flat frame puts it
(`u_vr` 5), clipped to that viewport by the four clip planes the morph uses (an eye's
target has no viewport to bound it), and depth-tested by the depth the game's own projection
gives it, so its parts hide one another as on the screen. The eye's depth buffer is cleared
before the first of them: they sort among themselves, in front of everything, as the HUD
does. `EyeDrawFacts` carries the viewport's rectangle for a filter to tell them by. A model
the game draws through an orthographic projection instead -- a face reflected on a visor --
can be called `EyeFlat` too. It went on the HUD frame anyway, as every ortho draw does, but
there with no depth test, so its parts lay in the order they were drawn: eyes drawn after a
face showed through it. Until 2026-10-15 `EyeFlat` applied only to a perspective draw.

`EyeScreen` is mainly for an orthographic draw over the whole picture: a film on a visor or a lens
(steam, rain, a flash). On the HUD frame such a draw is a panel at the HUD's distance and
size, and its edges show. An `EyeScreen` draw goes on the HUD frame's path (`u_vr` 2, no
depth test), but its matrix maps the game's clip space straight onto the eye's, with no view
or frame between them. It covers the eye's whole field, fixed to the head, enlarged by
`kEyeScreenOverscan` (1.1) so that its edges are out of sight. The cost is magnification:
the game's 4:3 picture is stretched over a field several times as wide, so a film's texture
reads coarser than on a television. The draw log names its layer `eye-screen`. In the morph
between theater and stereo it goes from the panel to that placement, blended in the eye's clip
space (`MorphKind::Screen`), and not to the HUD frame like other 2D draws. Since 2026-10-19
a perspective draw can be called `EyeScreen` too: an effect a game hangs just in front of
its camera so that it stays on one place of the picture -- drops or splashes on a visor.
In the world it stays where the camera faces, and a head turned away from the camera sees
it slide the other way; through the same matrix (the game's projection, then its frame
onto the eye's) it lands where the game's picture has it, fixed to the head. A filter can tell
such a film by `EyeDrawFacts`' clip box and `clip_area`. The box alone also catches an
outline drawn into a whole-screen viewport, and a mesh of letterbox bars whose box is the
whole picture.

`EyeFrameScreen` (2026-10-20) is for a draw over the whole picture whose inside has to line
up with the game's other 2D elements: a filter with a hole cut for a window the game draws
on top of it, or a tint over that window's rect. Across the eye, the hole is where the eye's
field puts the window's rect, which is not where the HUD frame puts the window -- the field
is far wider than the frame -- and the two did not line up, nor did either eye's agree with
the other's. Such a draw goes on the HUD frame like the window (`u_vr` 6), and a vertex on the
picture's edge, as the game's own projection says, is taken `kFrameScreenReach` (40) times
out along the frame's plane: the inside sits where the frame puts it and the outside still
covers the view, with no edge in sight. The layer is `hud-frame(screen)`. Only the axis on
the edge moves: at first both did, and a band above a window, whose corner is on the left
edge at the window's top, went out of sight with its inner edge, while the bands beside it
were stretched into slanting wedges. Texture coordinates go out with their vertex (`u_uvgrad`
in the vertex shader): a full-screen quad has every corner on the edge, and moved without its
coordinates its texture -- a filter's scan lines -- was stretched forty times over and gone.
The renderer fits each coordinate's gradient over the game's clip x and y from the state's
triangles that touch the edge (`fit_uv_gradients`), each exactly, and keeps it where they
agree; a draw's triangles inside the picture, a window's rect among them, never move and
are not asked. `GCN_EYELOG=1` prints the fits. When the frame has a facing panel (`EyeFacing`), the
inner vertices -- the window's hole, a tint over it -- go onto the frame as the panel turns
it, about the centre of the facing draws' box, so that they stay on a window that faces the
viewer; the edge vertices stay on the flat frame, whose plane the eye faces, since on a
turned plane taken that far out they would pass behind the eye.

`EyeRestore` is for a cut-away: a game copies part of the frame (no clear), draws
something, then draws the copy back over the rect it came from, orthographically, at a
chosen depth with a depth test, so that whatever it drew since nearer than that depth is
replaced by the scene that was behind it. On the HUD frame that is a flat picture of the
flat view hanging in the air. Instead the eye grabs its own target where the game copies
(`g_restore_grab`, taken at the copy command itself, since the draws between the copy and
the put-back are the ones to cut), and draws the quad across its whole field (its clip
box stretched to the overscanned field, as `EyeScreen` does), sampling the grab at each
fragment's own position. The grab is what lies under every fragment, so outside what was
drawn since the copy the quad changes nothing, and the cut follows the thing cut wherever
the eye sees it, not the rect the flat view copied. Its depth is the game's in its band,
`b.x + b.y * z` folded into the matrix (an ortho clip w is 1), the same depth a foreground
layer writes under `u_vr` 4, and it keeps the game's depth test and write. That comparison
is only meaningful against draws in a foreground layer; mid-morph (`u_vr` 3 writes the
eye's depth) the draw is left out. The draw log names its layer `eye-restore`.

`EyeFacing` is for an orthographic panel a game moves about its picture by translating
its projection: a window that follows a pointer or, in a headset, the gaze. The HUD frame
is a flat plane fixed to the camera, so such a panel well off the frame's centre is seen
at a slant, a trapezoid. An `EyeFacing` draw goes back to the frame's centre (the
projection's translation, which is where it puts the panel's origin in clip space, is
taken off) and is painted on the HUD frame turned about the camera, yaw then pitch with no
roll, from the direction of the frame's centre to the direction of that point
(`facing_frame`): the same place, as far off as the frame's centre, square on to the
viewer. The draw log names its layer `hud-frame(facing)`.

`EyeLateObject` is for a marker a game draws into its world and then covers with a 2D
window that magnifies a copy of the picture around it, as a scanner's or a scope's window
does. On the screen the copy holds the marker, magnified. In an eye the window, on the HUD
frame and drawn without a depth test, covers the eye's own marker, and the copy is of the
flat view, magnified about a point the flat view chose, so the marker in it is somewhere
else or out of the window altogether. Every draw sharing a position matrix with one so
called (as `EyeHideObject` finds a model's other parts) is left out of the flat pass that
feeds the copies, through `g_hide`, and drawn by each eye after everything else in the
frame (`g_late`), with its own depth state against the depth the eye has written: still
hidden behind what stands in front of it, over the window. A frame that also has an
`EyeFlat` draw has had its depth cleared by then, so there the markers lose their
occlusion by the world.

A late object whose origin the game projects inside the box of the frame's facing panels
(`EyeFacing`, the window) is drawn on the panel's plane (`late_panel_view`): scaled about
the viewer, so the same direction and angular size, at the panel's depth. The draw log
names it `late(at-panel)`. Inside the window it reads as part of the window; left at its
own distance it was seen through the window's outline but metres behind it, which is hard
on the eyes. Any other late object is drawn at its modelled distance whatever its band, as
`EyeTrueScale` is (`true-scale`): a game may draw the reticle round the thing a scanner
marks in a band its foreground layer scales towards the camera, only to have it drawn over
everything, and scaled it stood at half the marker's distance.

A filter tells draws apart by what their state says, and that is not always enough: a
texture's content hash, stable for most textures, can differ from one run to the next for
one the game writes as it goes. So a game can also tag its draws by where they come from
(`set_draw_tag` in `render.h`, `PixelState::tag`): on entering one of its functions and on
leaving it, from the guest thread. The tag is pinned to the command stream as a view turn
is (the same queue, `g_turns` in `fifo.cpp`), so the front end, however far behind,
applies it to the states it takes from the draws written after it. It is as exact as the
stream: up to 31 bytes the game wrote before the call can still be in the gather pipe and
reach the front end after the change, so a tag is best changed where some state has been
written since the last draw it should not cover.

`EyeTrueScale` is for a perspective draw in a scaled layer's band (the foreground's or
the HUD's, "Depth bands in an eye") that is placed in the world all the same: a reticle
out where the aim is, a marker on a target, put in a near band only so that nothing in the
world hides it. The layer's scale towards the camera brought it to a fraction of its
distance, in front of what it marks, and the eyes could not fuse the two. It is drawn at
its modelled distance and keeps the band's depth. The draw log names its layer
`true-scale`.

**Post-process passes over the whole frame.** A game can copy the whole frame and draw it
straight back over the screen through a filter, orthographically: false colour, say. In an
eye the copy's lookups are taken over by the eye's grab as for any whole-frame copy, but on
the HUD frame the quad is a smaller picture hanging in front of the view. A game's filter
calls such a draw `EyeScreen`, which puts it across the eye; since the grab is sampled at
each fragment's own position, what it filters is this eye's frame. Two more things follow
from such a pass:

- A frame can copy the whole frame more than once, each copy a later state of it (a filter,
  then more drawn over the filtered frame, then a second copy and filter). The eye grabs at
  the first draw that samples a whole-frame copy, and again at the first such draw after
  every later whole-frame copy. With one grab a frame, the second filter read the frame as
  it was before the second pass drew.
- The grab is the eye's colour, while the game's copy was converted from it, as intensity
  for one. A substituted lookup is converted the same way in the shader (`EfbConv` in
  `shadergen.h`: I4 with its truncation to four bits, I8, IA), so a filter that indexes a
  palette by the copy's intensity gets the index the copy would have given. So is a copy of
  one channel or two (A8, R4, R8, G8, B8, RG8, GB8, and RGB565's opaque alpha), as
  `kCopyFS` makes them. Until 2026-10-20 only the intensity copies were: a game that draws
  object ids into the frame's alpha, copies the whole frame as A8 and draws it back through
  a palette to colour what it marked (a scanner's view) had the eye's colour index the
  palette instead, and each eye a different noise of colour over the whole view, which
  the eyes could not fuse. The eye's own alpha holds the ids, since it replays the draws
  that write them.

## PC VR: OpenXR on desktop GL

`openxr/xr_frontend.cpp` is the OpenXR frontend for every platform; `openxr/xr_desktop.cpp`
binds it to the SDL window's WGL context through `XR_KHR_opengl_enable` (`--vr`), and
`android/openxr_main.cpp` to EGL. A runtime may want a newer context than the renderer does
(Meta's PC runtime wants 4.0, and a driver asked for 3.3 gives exactly 3.3), so the desktop
asks for the newest core profile from 4.6 down and falls back to the renderer's minimum.
Three things differ from GL ES, and each is confined to
`#ifdef GCN_GL_ES` in the frontend or the renderer:

- **The swapchain is sRGB.** The renderer writes the game's gamma-encoded colour. A runtime
  takes a linear format at its word and encodes it again, which washes the picture out, on a
  PC runtime and on a standalone headset alike (the Quest build was given `GL_RGBA8` and was
  too bright from its first build to 2026-10-11; the PC port, compared against the game's own
  window with Meta's `OculusMirror.exe`, is what showed it). So both ask for `GL_SRGB8_ALPHA8`
  first and write it with the encode off, which stores the colour unchanged for the compositor
  to decode as sRGB. On desktop GL that is `GL_FRAMEBUFFER_SRGB`, off by default. On GL ES
  writes to an sRGB image are always encoded unless `EXT_sRGB_write_control` is there to turn
  it off (`glDisable(GL_FRAMEBUFFER_SRGB_EXT)`, in `create_swapchains`, which then clears a
  scratch sRGB target to mid-grey and logs what it reads back: 128 stored as it is, 188
  encoded); without the extension the linear format is taken. The eyes draw straight into the
  swapchain images on ES, and ES refuses `glCopyTexSubImage2D` between an sRGB attachment and
  a linear texture, so the renderer's eye grabs (`grab_eye`) take the encoding of the target
  they copy from and, when sRGB, are read without decoding (`EXT_texture_sRGB_decode`): the
  water and the spray see the same values either way. `GCN_XR_SRGB=0` takes `GL_RGBA8` on
  either platform, to compare the two in a headset.
- **The eyes draw into a target of their own.** There is no
  `GL_EXT_multisampled_render_to_texture` on the desktop, so an eye renders into a
  multisampled RGBA8 renderbuffer (`msaa` samples), is resolved into an RGBA8 texture, and is
  then blitted into the swapchain image. The resolve has its own stop because a multisampled
  blit may not change format, and the swapchain's is sRGB.
- **The eye grab resolves.** The water and the spray copy the eye's own image mid-frame
  (`grab_eye`). `glCopyTexSubImage2D` cannot read a multisampled framebuffer, so on the desktop
  a multisampled target is blitted into the grab texture instead. (On GL ES the copy resolves
  the render-to-texture samples itself.)

The loader is Khronos' OpenXR-SDK at the same release as the Android AAR, fetched as source by
CMake and linked statically (`GCN_OPENXR`, on by default on Windows), so the executable finds
the system's active runtime with nothing beside it. On the machine this was written on,
SteamVR, Virtual Desktop and NVIDIA CloudXR all offered `XR_KHR_opengl_enable`. The
OpenXR-MotionCompensation layer draws its own overlay only into D3D11 and D3D12 sessions, so
with GL that overlay is missing; whether its compensation still works with GL is untested.

## The theater panel as a stereo pair

A game's 2D views -- menus, maps, a third-person camera -- are drawn by the game as 3D
scenes with its own projection, so the theater panel can show them like a 3D film rather
than a photograph: `render_execute_stereo_pair` draws the flat frame twice, each pass with
every perspective draw seen from half the eyes' separation to one side of the game's
camera, and the headset frontend hangs the two images on the same panel as two quad layers
with `eyeVisibility` left and right (`theater_stereo` in vr.txt). Orthographic draws are
untouched and sit on the panel. A screen that reads badly as a pair can be drawn flat, one
image for both eyes: the game's `wants_panel_pair` hook (`runtime/vr_game.h`) is asked for
every panel frame, and the harness and the desktop's `GCN_THEATER_STEREO` follow it too.

The per-draw change is in the projection alone, because vertices arrive in the camera's view
space: moving the view by `e` shifts clip x by `-P00*e` (P's translation column), and a
shear of `e / halfw` per unit of depth (P's x-from-z term) brings a point back to where it
was at the depth `D = P00 * halfw`, where the frustum is as wide as the panel. So the panel
is a window: a point `D` out sits on it, nearer ones stand in front, and a point at infinity
has the eyes' own separation, whatever the panel's distance or the draw's field of view.
Each draw converges on its own `D`, which keeps a scene composed from several fields of view
consistent with how the flat frame composes it. A draw in the game's background band
(`render_set_depth_layers`) takes the shear alone, which gives every point the disparity of
infinity, as the eyes draw that band. Before, a planet modelled tens of units out kept its
modelled depth and looked short of infinity.

Two settings shape it. `panel_band` puts a perspective draw the game confines to a band
of the depth buffer no deeper than that on the panel itself, with no disparity, as a
film's subtitles are: a HUD layer drawn close in front of the camera would otherwise stand
in front of the panel. A draw with no band at all (a zero-width z range, depth off) is
left with its depth. `theater_depth` scales the separation the pair is drawn with: 1 is
true to the game's scale, less flattens everything towards the panel.

The second pass reuses the uploaded vertices and textures (`execute_batch`'s `again`) and
redoes the EFB copies from its own EFB, so a game that samples a copy of its own frame gets
each eye's. What it does not do is keep two EFBs: the second pass starts from the first's
leftovers, as the next frame would, and a game that relies on what the EFB held at the end
of the last frame sees the other eye's. Nothing seen so far does. A game that samples a copy
of its own frame *by screen position* -- a water reflection cut from the frame and mapped
back by where each vertex lands -- does suffer: the copy is remade for the second pass from
the shifted camera, but the mapping was computed by the game for its own, so the reflection
lands off; one game turned the pair off for that. Cost is a second flat pass,
about twice theater's; the eye path is not involved, so the panel keeps the compositor's
reprojection. `GCN_THEATER_STEREO=<metres>` runs it on the desktop and in the harness,
with the frame dumps in `_l`/`_r` pairs.

A frontend that gives its views different internal scales (`stereo_scale`, `theater_scale`)
changes the EFB's size on the first frame of the new view. `render_set_internal_scale`
blits the old contents into the new targets. A console frame starts from what the last
display copy left, not from a clear, so new targets left undefined meant the first frame
drew over garbage, and garbage depth fails every test. That frame's first pass came out
empty: when leaving stereo, the left image of the pair was black (or garbage) for one game
frame, and the right image was whole because the left pass's display copy had cleared the
EFB. EFB copies are still dropped at a change of scale, so a copy made before the change
and sampled after it is missing for a frame.


**What the panel leaves out.** The panel is the flat frame, so the game's eye filter has no
say over it, with one exception: a draw it calls `EyeHideEverywhere` is left out of the
panel too (`render_execute` and `render_execute_stereo_pair` ask the filter, where a
frontend has installed one, and hide those draws). That is for a stray draw that a
television never shows and a panel seen up close does -- a quad a pixel across at the
centre of the screen, drawn every frame, was a speck in the middle of every menu and map.

## What the render thread spends a stereo frame on

A stereo frame is the batch drawn three times: a flat pass into the EFB, then each eye
(`render_execute_eye`). The vertex buffer and the CPU transform are shared; what repeats is
the state applications and the draw calls, and on a mobile driver those are most of the
render thread. Three things keep them down, each with a switch that restores the old
behaviour for comparison:

- **The flat pass is trimmed** (`flat_pass_trim`). In stereo it exists only to produce the
  render-to-texture copies the eyes sample, since an eye never draws into the EFB and the
  picture the flat pass paints is never shown. So it stops after the last copy something
  will read: the off-screen passes (reflections, sprite sheets) are drawn in full, and the
  main scene only as far as a copy that is read as copied. A whole-frame copy or a
  spray-sized grab the eye substitutes its own grab for does not count as read; a copy with
  no reader this frame does, since a game may sample it in a later one. For a first-person
  game that is nearly the whole main scene left out. `GCN_EYE_FULLFLAT=1` draws it all.
  Eye frames in play are byte-identical with and without the trim; a cinematic's are
  not quite, a handful of pixels a frame off by up to three of 255, the same pixels every
  run, so something the full flat pass leaves behind still reaches the eye there. The
  uniform shadows are not it (the old apply path shows the same pixels) and nor are the
  copies, which are never left out. Not found yet; `GCN_EYE_FULLFLAT=1` is the control.
- **Uniforms are shadowed per program** (`UniformShadow`). A uniform keeps its value in its
  program across switches, so a group whose inputs match what that program already holds is
  not re-uploaded, whether or not the program just changed. Two generation counters say when
  a record is stale: one for the EFB scale, one for the pass and the eye's matrices.
  Before this every program switch re-uploaded a dozen groups. `GCN_APPLYSTATS=1` prints
  what each pass actually sent.
- **The texture and the sampler of a unit are bound separately**, since the texture changes
  at nearly every draw and the sampler almost never.
- **Face culling is tracked as GL has it, not as GX asks** (`g_gl_cull`). GL culls polygons
  only, so a line or a point leaves it alone; turning it off around every line made a 3D
  map that alternates filled faces with outlines toggle it 5,600 times a frame, a quarter
  of the render thread on a Quest 3 (9.4 ms a pass to 6.8). The point size likewise is sent
  only when a draw of points needs it.

The vertex buffer is uploaded once a frame and was, for a while, the largest single cost of
the render thread. A `GpuVertex` has room for eight texture coordinates of three floats,
124 bytes, and a draw uses about two: a frame of a hundred thousand vertices was twelve
megabytes through `glBufferData`, 5-7 ms of the render thread on a Quest 3. So the GPU is
given only each vertex's leading `packed_stride(n)` bytes, n the draw's texture coordinate
count (`Batch::packed`): one region of the buffer per count, each starting at a multiple of
its stride so that it can be indexed in vertices of that size, and a vertex array per
count over it (`g_vaos[set][n]`), with `glDrawElementsBaseVertex` and the command's
`base_vertex` to find the draw's vertices in its region. A coordinate past the count reads
the attribute's constant value, (0, 0, 1), which is what the transform writes into the
unused ones. The transform workers pack each vertex as they finish it, while it is in
cache (`layout_packed` lays the regions out first); `GCN_XF_SYNC` builds pack the whole
batch at the end. `Batch::verts` stays whole for the renderer's own CPU-side reads. The
same frame went from twelve megabytes to about four and the upload to about 0.5 ms --
more than the size alone accounts for, so the driver was also slow with the large buffer.
Frames are byte-identical.

And on GL ES the eye's depth attachment is invalidated at the end of each eye pass
(`glInvalidateFramebuffer`): on a tiled GPU a depth buffer left valid is written out of
tile memory to RAM, and at a headset's eye size with multisampling that is tens of
megabytes per eye per frame for a buffer nothing reads. `GCN_EYE_KEEPDEPTH=1` leaves it.

The next lever, not taken, is `GL_OVR_multiview2`: both eyes from one set of draw calls.

## Dynamic resolution

A console game's large translucent effects -- a burst of additive layers around the camera
-- are overdraw on every pixel they cover, which at 640x480 the console could afford. An eye
on a headset has twenty and more times the pixels, and such a burst can take the GPU from
a few milliseconds a frame to eighty. A GPU that falls behind holds up the frame loop, then
the threads feeding it, then the guest, which stops keeping real time: the game slows and
its sound runs dry. Halving the eyes' width and height took one such burst from 61 ms to
about 21: the cost is the pixels, so fewer pixels is the fix.

So the OpenXR frontend measures the eyes' GPU time every game frame (`EyeResolution` in
`openxr/xr_frontend.cpp`: timer queries, read a few frames late from a ring so that measuring
stalls nothing) and holds it under `gpu_budget_ms` (13 by default; 0 turns it off) by
drawing the eyes into a smaller part of each swapchain image, down to `min_eye_res` of each
side (0.5). The projection layer's `imageRect` tells the compositor how much of the image is
the eye, and it scales that up. Over budget, the size drops at once to what would have
fitted, taking the cost to go with the pixel count; it comes back 5% of a side at a time, at
most every 30 frames, and only while the larger size would fit with a margin. Sizes are
multiples of 16 texels, and `render_execute_eye` draws into the corner it is given; the
frame's clear still covers the whole image. A grab of the eye (`grab_eye`) reallocates its
texture when the size changes, which the coarse steps keep rare. The app's stats line
reports the eyes' GPU time and the resolution each second.

The flat pass and the eyes' fixed costs are in the measured time too, so the model is
rough; the feedback corrects it. The first frame or two of a burst are still drawn at the
old size, since the measurement is a few frames behind.

## The display's refresh rate

A console presents on its field rate, 59.94 Hz; a headset's display runs at its own, 72 Hz
by default on a Quest 3, so some game frames stay up for two display frames and the rest
for one, and whatever moves in the world judders twelve times a second while the head,
which the compositor reprojects, stays smooth. `display_hz` in vr.txt requests a rate
(`XR_FB_display_refresh_rate`): a rate in Hz, 0 for the runtime's default, -1 for the lowest
one offered that is a multiple of the field rate (120 on a Quest 3). It is 0 by default. At
120 Hz the frame loop, which takes a game frame only at a display frame, has 8.3 ms per
display frame, and a stereo frame that takes the render thread longer holds the next game
frame for a third display frame: a game that held 60 at 72 Hz ran at 40-48 in its heaviest
stretches. Even at 120 Hz only about half the game frames were held for exactly two display
frames, since the guest is paced by its own clock, not by the display's; pacing the guest
on the display's frame timing is what would make the cadence even.

## Texture lifetimes and EFB copies

**Who decides a texture is dead.** The front end decodes a texture when the game first
references it and never sends it again while its cache holds it; the renderer keeps the GL
texture. Each used to age textures on its own clock -- the front end by game frames since
the game last referenced it, the renderer by frames since a draw last bound it -- and they
disagree: in stereo, draws the trimmed flat pass and the eyes leave out reference textures
the renderer never binds. A texture could go from the renderer while the front end still
held it, and every draw from then on sampled nothing: HUD text drawn as black rectangles,
a little more of it as a session went on. Now only the front end decides
(`Batch::dead_textures`): what it evicts, and the variants it drops when the game rewrites
a texture, the renderer deletes a batch later. EFB copies' textures go the same way (see
"A copy lives as long as its memory" below).

**A copy keeps its id.** A copy's texture id is kept per (address, size, format), not per
address: a game that copies several targets of different sizes through one scratch buffer
every frame -- a reflection, then a depth copy of the scene, then a sliver of it -- had
each copy replace the last at that address, so every copy was new again the next frame
and the renderer allocated and later freed five GL textures a frame, a third of a stereo
flat pass. The lookup by address still resolves to the latest copy there; only the id a
repeated copy is given is remembered.

**A coordinate's scale into texels is its own.** The rasterizer turns a texture coordinate
into texels with that coordinate's SU_SSIZE/SU_TSIZE registers (BP 0x30 + 2n, 0x31 + 2n),
not with the size of the texture it samples. The SDK sets them from that texture, so the two
usually agree, and the shader used the texture's size. But a game may set them itself
(`GXSetTexCoordScaleManually`). One looks up a 320x240 map of screen-position offsets through
an indirect stage that halves its coordinate, with the coordinate scaled 640x480, so the map
spans the screen. Scaled by the map's own size, the whole screen read its top-left quarter.
The offsets bent a sphere-map lookup the wrong way, and the sun's highlight on the ground
and on characters all but vanished: lit grass came out (74,83,8) against Dolphin's
(95,103,31), and (100,109,34) with the registers. The shader now scales by `u_coordsize`
(`coord_size()`, the texture's size where both registers are zero). The verbose draw log
prints the scales (`coordscale=`), and `GCN_VTXLOG` each texgen's setup and matrices.

**A texgen whose q is 0.** A regular texgen set to project (STQ) whose q comes out 0 is not
divided by it: the hardware halves s and t and clamps them to [-1, 1], as Dolphin does from
tests on the console. A game can project with a 2x4 matrix (scale 1, offset 1, which puts a
normal into [0, 2]) and leave the third row zero, and expects the halving. Read undivided, a
character's ambient ramp put every sideways normal at the ramp's dark edge: sleeves and sides
came out dark blue-grey where the console shows them light.

**Copies read back in another format.** An EFB copy is kept as RGBA and sampled as it is,
so the copy shader writes it as the format the game will read it back as. The two-channel
copies (RG8, GB8) are read as IA8 -- the first byte alpha, the second intensity -- and a
16-bit depth copy is RG8. The two-byte depth formats store the lower of their bytes first,
the reverse of the colour order: Z16 is (middle, top), Z16L (low, middle). A fog volume
indexes a ramp with two Z16 copies through indirect texturing, which takes its column from
the alpha and its row from the intensity, so the ramp's rows are the top byte and its
columns the middle. Written (top, middle), the lookup was transposed: the row became the
middle byte, and since the ramp climbs steeply in its last rows the fog lit up wherever
that byte neared 255, in bright one-pixel lines along contours of depth. The transposed
lookup, emulated from the dumped copies (`GCN_COPYDUMP`) and the ramp, saturated 273
pixels of a chunk where the frame had 253, and with the right order none; the swap removed
the lines. (An earlier fix had the bytes swapped the other
way, which removed coarser lines where the top byte changed, and left these.) Z16L is swapped
by the same rule, unverified by a game. Depth copies are also always sampled nearest (`GlTex::depth`): a filter averages
packed depths a byte at a time, and at a higher internal scale a full-screen quad no longer
lands on texel centres. `GCN_EYELOG` prints each copy's format and whether it is of depth.
A depth copy's coordinate is also snapped in the shader to the centre of the texel GX
would read (`u_texsnap`, set in `apply_state` for the maps holding one): a game reads such
a copy back with a quad whose coordinates run from texel centre to texel centre over
exactly as many pixels, which at internal scale 1 leaves the last row's coordinate within
1/256 of a texel edge, where the GPU's own subtexel rounding reads the next texel. A fog
volume drawn in horizontal chunks, each copied and read back that way, showed a faint line
along every chunk's edge at scale 1 and none at scale 2. The snap is from the arithmetic,
not yet from a frame of that game; it leaves every frame without depth copies unchanged.
The 24-bit depth the copy shader packs is clamped at 16777215: at the far plane the
rounding `z * 16777215 + 0.5` lands on 16777216 in single precision, whose top byte is 0,
so a cleared depth buffer copied as Z8 read as the nearest depth. A game that renders its
shadow casters into a cleared region from above, copies the depth as Z8 and then darkens
its ground wherever the copy is below 1.0 shadowed the whole ground.

**Copies read through a palette.** A game can copy the frame as intensity and then bind the
same memory as CI4 or CI8 with a TLUT loaded: each texel becomes an index and the palette
turns the picture into false colour. On hardware this is only memory read under another
format; here a copy stays on the GPU in the format it was copied in, and was sampled as it
was, grey. Now `texture_lookup`, finding a copy bound as CI4 over a 4-bit copy (I4, R4) or
CI8 over an 8-bit one, decodes the palette into a 16x1 or 256x1 texture
(`PixelState::tex_pal`), and the shader turns the copy's value into the index and fetches
the palette on unit 8+m (`ShaderKey::efb_pal_mask`). Any other pairing reorders texels
within a block and is still sampled as the copy. Palettes live by their contents and go
when idle, like decoded textures. With this, an I4 or I8 copy also reads back its intensity
in all four components, alpha included, as the formats do: the copy shader used to leave the
frame's alpha in it. The I4 copy also keeps only the top four bits of the 8-bit intensity,
which is the index a CI4 read takes. The verbose draw log prints each map's format, and for
a copy the format it was copied in and whether it is read through a palette
(`fmt7=8(copy 10 pal4)`).

**A copy lives as long as its memory.** A copy is never written to RAM, so one the texture
cache lets go of cannot be had again: the address decodes as whatever RAM holds there. The
cache used to drop copies idle for 240 frames, and the renderer aged their GL textures on
its own clock besides. A game can render a set of textures once -- the sixty frames of a
spinning menu emblem, made while the menu loads -- and show them long after, and they were
all gone before the first was drawn. Now an idle copy goes only when the RAM at its
destination has changed (the game has put something else there) or when more than 512 are
held, oldest first, which still bounds a game that copies dozens of sprites a frame to
rotating addresses. The front end then lists the copy's id with the decoded textures it lets
go of (`Batch::dead_textures`), and the renderer deletes it a batch later; it no longer ages
anything itself.

**A copy marks its memory.** "The RAM has changed" has to catch every write the game makes
over a copy, and a write of what is already there changes nothing. A game can copy a buffer
of light counts every frame and, on a screen that draws no scene (a pause book), fill the
same memory with the count meaning "fully lit" for that screen to read. The first time, RAM
went from zeros to the fill and the copy was dropped; but as RAM never held the copy, it kept
the fill, every later fill matched it, and the last scene's shadows lay across the book from
the second time it opened. On the console the copy writes RAM. So the guest thread marks the
bytes the fingerprint reads, where the game issued the copy (`efb_copy_mark`, from the skim,
or from the front end when it runs inline), and the copy's fingerprint is the mark's, worked
out without reading RAM, since the guest may already have written over it by the time the
front end registers the copy.

A change of internal scale (`render_set_internal_scale`, which a frontend makes as it moves
between theater and stereo) keeps the copies too, resampled to the new scale with the EFB.
It used to drop them, on the grounds that the next frame's copies would make them again. A
game that renders each racer's shadow from above once, as the race loads, and samples that
copy for the rest of the race never makes it again: from the switch to stereo every shadow
was a translucent grey square, the quad sampling a texture that was gone. The harness
reproduces the switch with `GCN_RESCALE` (diagnostics.md), and without it never showed the
fault. The XFBs a frame rendered in parts is put together in go at the change; they hold only
that frame.

**Copies a game's CPU reads.** A game that copies the frame out and then moves or reads
the bytes with the CPU needs the copy in RAM, in its texture format. `gx::set_copy_writeback`
takes a filter from the game; a copy it accepts is flagged, the renderer reads it back as it
makes it and encodes it (whole tiles, edges repeated; `copy_writeback` in `render_gl.cpp`),
and the guest thread puts the bytes at the destination at a later display copy
(`copy_writebacks_land` in `xf.cpp`). It encodes RGB565, RGB5A3 and RGBA8 from colour, and
the one-byte (I8, A8, R8, G8, B8; Z8, Z8M, Z8L) and two-byte (IA8, RG8, GB8; Z16, Z16L)
formats from colour or depth: the copy texture already holds each texel as the game reads it
back ("Copies read back in another format" above), so these are only packed, the one-byte
formats in 8x4 tiles and the two-byte ones, alpha byte first, in 4x4. A game that draws
object ids into the EFB and reads a small block of them back with the CPU, to find what is
under the crosshair, uses A8 for the ids and Z16 and Z8L for their depths. The filter's
`dest` is the physical address the copy register holds, not the game's pointer to it.

On the hardware the bytes are there by the game's next draw-done, and that is how it was
first done: at such a copy the front end sent the batch so far to the renderer and waited
for the bytes. But a frontend takes a batch as a frame. Each write-back cut the frame in
two, and every piece was drawn and shown as a frame of its own: a game copying three such
buffers a frame -- the ids, and two of depth -- went to a headset as four pieces, the scene
before the copies, two empty frames and the HUD after them, each held for a display frame,
so the game flickered between them at a quarter of its speed and the eyes never saw a
whole frame. (The flat window hid it: it presents only at the display copy.) Now a copy
does not end its batch. The renderer hands its bytes over (`copy_writeback_done`), and the
guest thread lands the copies of each frame at the display copy two after the one ending
that frame (`kWritebackLag`), where the renderer has had a frame's time to make them and in
practice is never waited on. The guest thread lands them at the same guest instruction in a
replay, so replays stay exact. The price is that the game reads its copy a few frames old,
which suits a buffer it reads every frame, like the ids under a crosshair, and would not
suit one it reads once, straight after making it. Before landing, the filter is asked again,
with `clear` false, whether the copy is still wanted: in the frames since, the game may have
freed that memory, and the bytes are dropped rather than written over its new owner.
`GCN_COPYLOG=1` prints each write-back as it lands or is dropped, with how many of its bytes
are not zero.

## The renderer's GL calls

Measured at a level's start on an AMD RX 9070 XT with AMD's GL 4.6 driver, unpaced at about
335 fps (`GCN_GLSTATS`, diagnostics.md, "GL calls"). A frame was 328 draws and 3,118 GL calls:
522 texture binds, 520 `glActiveTexture`, 433 sampler binds, about 900 uniform calls and 148
program switches. The 0.9 ms a frame spent in those calls was nearly all the two
`glBufferData` uploads, 17.6 MB of packed vertices and 3.3 MB of indices, 0.75-0.8 ms. Every
other call together came to about 0.1 ms. In the renderer thread's profile, the driver was
three quarters of its busy time, and `apply_state` 4%.

What came out, each piece behind `GCN_GL_BATCH=0`:

- **The active unit is shadowed** (`active_texture`). Every `glActiveTexture` in
  render_gl.cpp goes through it, and `gl_state_invalidate` forgets it, since a frontend may
  change it between frames.
- **Units are bound in runs** with `ARB_multi_bind` (`glBindTextures`, `glBindSamplers`;
  `UnitBinds`). `apply_state` collects what a state changes and binds it once, with no
  `glActiveTexture`. When every unit between two changed ones is known, one call covers
  them all, the units between bound again with what they hold. Without the extension each
  unit is bound as before.
- **An empty unit keeps its sampler.** Texture 0 has no image, so it samples as
  incomplete under any sampler. A unit going empty no longer has its sampler unbound and
  bound again when a texture comes back. That took sampler binds from 433 to 189.

That made 2,009 calls a frame: 199 `glBindTextures` and 145 `glBindSamplers` in place of
1,475 binds. The 0.1 ms is still 0.1 ms: AMD's calls cost 20-40 ns each, so the count came
down and the CPU time with it, by too little to measure on the renderer's thread.

What the counts did not justify:

- **Merging draws.** About one draw a frame came straight after another draw with no call
  between them. Nearly every draw changes a texture.
- **A uniform buffer.** About 900 uniform calls a frame, 40-50 us in all. A block would put
  one range bind per draw in their place, and would change every program's source.

**The upload.** 21 MB a frame at about 28 GB/s is a memory-speed copy, and whoever makes it,
driver or renderer, it costs the renderer's thread the same:

| `GCN_GL_UPLOAD` | upload ms (`[rt]` median) | GPU ms a frame |
|---|---|---|
| 0, `glBufferData` (before) | 0.75 | 1.33 |
| 1, persistent buffer, memcpy | 0.74 | 1.35 |
| 2, `glBufferSubData` | 0.76 | |
| 3, `glMapBufferRange` unsynchronised, memcpy | 0.77 | 1.36 |

The difference is on the driver's own threads (the process's unnamed ones), which
`glBufferData` keeps busy with buffers it allocates every frame. Over nine pairs of runs they
averaged 0.24 cores with it and 0.21 with the map. So the map is the default on the
desktop. It needs nothing past GL 3.0, and the buffers are kept at their largest size. GL ES keeps
`glBufferData` until this is measured on a tiled GPU. The persistent buffers did no better
than the map and need GL 4.4, so they stay a choice. Removing the copy itself means the
decode writing its packed vertices straight into a mapped buffer, or decoding on the GPU
from the guest's own arrays -- which "Vertex decode on the GPU" does, taking the upload
to 0.24 ms.

Writing a buffer the GPU may still be reading needs a fence. The ring of three sets made
that rare with `glBufferData`, and the driver made it safe. Each set's fence goes in after
its last draw: at the end of the flat pass, or at the start of the next frame if an eye drew
from it since. The fence is waited on before the set is written again, two frames on, when
it has nearly always passed (`stream_next_set`). Where the fence goes matters to
`GCN_GPUTIME`. AMD's driver sends what it has at a fence, and a fence at the start of the
frame sent the timer's start ahead of the frame's 1 ms of uploads and draws. The timer then
read 2.4 ms a frame for the same work, which is how the persistent and sub-data buffers
first looked slow.

Exact: a replayed route's RAM at five frames and every fifth frame of its 1,300 are identical
to the build before, with the universal shader forced as well, and with `GCN_GL_BATCH=0`.
Over three rounds unpaced: 333-336 fps before, 332-335 after. The guest thread sets the
pace. The renderer's thread is 0.37 cores either way, and the process 2.94 to 2.89.

## Programs built in the background

Where the GL can build programs in parallel (`KHR_parallel_shader_compile`) and the
frontend asks for it (`render_set_async_shaders`; `GCN_ASYNC_SHADERS=0|1` overrides), a key
the cache does not hold is compiled and linked without waiting: `get_program` returns
nothing until `GL_COMPLETION_STATUS_KHR` says the program is done, and a draw that needs
it is left out of the frame (`g_draw_skip`). Something new on screen then appears a few
frames late instead of the frame stopping for the build. Replays and benchmarks never
asked: they keep every draw.

The headset frontends asked from 2026-10-19 to 2026-10-22, when builds were frequent: a
fresh install compiled every program at first use, and each held its frame about 90 ms
through ANGLE. Since games ship their keys (`SHADER_KEYS`, compiled before the first game)
and the cache keeps everything built since, a build mid-play is rare. What a skip left was
then the more visible fault: on the Vision Pro, a racing game's sea vanished for a frame or
two mid-race, and draws went missing in a first-person game too. A frame held a tenth of a
second reads as a hitch; a missing sea reads as the game broken. So no frontend asks now, and a missing program is built in the frame that
needs it, as it is on a desktop. `GCN_ASYNC_SHADERS=1` still turns it on.

The startup build (`render_shader_cache_step`), which compiles what the cache cannot
restore and the game's keys it lacks, starts programs sixteen at a time and only then
finishes them, so ANGLE's workers build a batch side by side. On the Vision Pro, a cold
start of a 968-key list (no cache, Metal's own shader cache emptied) took 23.3 s, where one
at a time had taken 58.5 s for 745: 24 ms a program against 78.

ANGLE already built programs on worker threads. What stalled was asking for the result:
the renderer read `GL_LINK_STATUS` straight after `glLinkProgram`, and any query of a
program waits for its build. ANGLE's default thread count is unlimited, so nothing has to
be set. A link failure is still fatal, found when the program completes.

The `[stall]` line (`render_report_frame`) counts the programs started in a frame of more
than 50 ms, the first draws of a program and blend state, the draws left out, the states
drawn with the universal shader (below) and the programs left for the next start. The
desktop frontend reports each frame's `render_execute` too, as `flat`, since 2026-11-22.

Since then the universal shader takes the place of the skip: with it on (the default), a
program the cache does not hold is built in the background wherever the GL or the frontend
can, and its draws are drawn with the universal shader until it is ready, so nothing is
left out. `g_draw_skip` is what happens with `GCN_UBERSHADER=0` and `GCN_ASYNC_SHADERS=1`.

## The universal shader

The way Dolphin's ubershaders work: one fragment shader (`gen_uber_shader` in shadergen.cpp)
that draws any key, reading the key from a uniform (`u_key`: the `ShaderKey`'s 76 words as
19 `uvec4`s) instead of having it compiled in. A draw whose own program is not built yet is
drawn with it (`apply_state`), its key uploaded when it differs from the one the program
last drew (`UniformShadow::key`); once the program is ready, the next application of the
key switches to it. Every other uniform is the same as a key's own program's and goes
through the same shadows, so nothing else in the renderer knows which of the two it drew
with. The vertex shader is shared, as it is by every program.

The options menu's Graphics tab chooses how it is used (Shader compilation,
`render_set_shader_mode`, saved as `graphics.shader_compilation`): Synchronous (off: a
missing program is built in its frame), Hybrid (the default: drawn with it until its own
program is ready) or Exclusive (everything drawn with it, no key's program built). The
choice takes effect at the next draw. `GCN_UBERSHADER=0`, `1` and `force` are the three,
and override the setting for a run: `force` is how it is tested. It is off while a debug
variable that changes the keys' programs and that it does not follow is set (`GCN_TEV_STOP`,
`GCN_SNAP`, `GCN_SHOW`, `GCN_FLAT`); `GCN_NO_ALPHA_TEST`, `GCN_NO_FOG`, `GCN_RAS_WHITE` and
`GCN_TEX_WHITE` it does follow. The key's layout is the cache's, so nothing about the cache
changed and `kShaderKeyVersion` stays.

**The same pixels.** The point of it is that a replay stays exact however its programs
happen to be built: a frame drawn with it must be the frame the key's program draws, and an
EFB copy written back to guest RAM from it the same bytes. So it is gen_pixel_shader made
into branches, with one rule: every float expression is written as gen_pixel_shader writes
it, with the same literals. Where gen_pixel_shader puts a constant from the key into an
expression -- a wrap's size in `mod(tc.x, 64.0)`, a palette's range, a conversion's -- the
universal shader branches to a copy of the expression with each literal, rather than
putting a variable in the literal's place, so that the GL compiles the same arithmetic;
the texture coordinates and the indirect stages' lookups are written out per index, as
gen_pixel_shader writes them. The integer parts (the combiners, the swap tables, the
comparisons, the alpha test, the Z texture) are exact in any form: they are rewritten
plainly, the lerp kept in its weighted form and the scale of a half as a division, which
rounds towards zero as gen_pixel_shader's does. A sampler array may only be indexed by a
constant, so a map is sampled through a switch whose cases each sample one; the switch is
on a uniform, so control flow stays uniform and the implicit derivatives are what they are
in the key's own program.

What cannot be a branch is a variant, four programs in all: whether it writes the depth
(`kUberDepth`: z freeze, a Z texture or a foreground layer's game depth -- a program that
writes `gl_FragDepth` anywhere has to write it on every path, and loses early depth
testing), and whether it has the second output of dual-source blending (`kUberDual`,
`dst_alpha` 2). The variant is the key's (`uber_variant`), so the depth variant always has
one of the three to write.

Tested with `GCN_UBERSHADER=force` against the build before, on an AMD Radeon RX 9070 XT
(Windows, AMD's GL 4.6 driver): a replayed route's RAM at five frames and every fifth frame
of its 1,300, frames 895-905, and every tenth frame of a level's first 900 with its RAM,
all identical to the bit. The route's own run with an empty cache, each program swapped in
from the universal shader as it came, was identical too. The keys those runs drew used
indirect stages (most of them), compare-mode combiners, EFB copies and up to ten stages,
but no z freeze, Z texture, constant destination alpha or palette: the depth and
dual-source variants, and the palette and conversion branches, were built but not drawn
there, and rest on the same construction. A first run after the universal shader changes
shifted the dumps by one frame after the second-long build of its first draws (frame 895
held what 896 does), the same pixels; compare warm runs, as for any shader change.

Its cost is on the GPU: at that machine's 3x internal resolution, 2.84 ms a frame forced
against 1.36-1.39 with the keys' own programs (`GCN_GPUTIME`, diagnostics.md). Unpaced the
frame rate did not change (331-339 fps either way), since the guest thread sets it there,
but forced it uses most of the frame's time. The keys' programs stay the fast path.

**Built in the background.** With the universal shader on, `get_program` starts a missing
program and returns nothing until it is built, by one of:

- the GL, where it has `KHR_parallel_shader_compile` (or the ARB one), polled with
  `GL_COMPLETION_STATUS_KHR` (BgParallel);
- a thread of its own, `gx-shaders`, in a second context that shares the renderer's
  objects, where the GL has no such extension and the frontend gives one
  (`render_set_shader_context`; the desktop frontend makes it against its window with
  `SDL_GL_SHARE_WITH_CURRENT_CONTEXT`). The thread compiles, links, checks and `glFinish`es
  each program before the renderer touches it; a failure is fatal on the renderer's thread,
  as it is there. `GCN_SHADER_THREAD=1` uses the thread even where the GL has the
  extension;
- neither: the program is built in the frame, as before.

**A GL that builds only when asked.** On the desktop above, neither builds in the
background. With the extension, `glLinkProgram` returned at once and the completion query
then built the program there and then, one after another: 14 programs a frame took 28 ms to
start and 4.2 s to ask about, 375 ms each, whatever `glMaxShaderCompilerThreadsKHR` was
given. The second context was no better: while its thread built, the renderer's own calls
waited on the driver -- `glUseProgram` of the universal shader took up to a second in a run
whose thread built programs the renderer never used -- and each program built there was
built again at its first use in the renderer's context, 200-300 ms, even after a draw in
the thread's context with the renderer's target formats and vertex layout. So when a
completion query takes more than 30 ms, the renderer concludes the GL builds where a
program is used and stops asking (`builds_at_use_seen`, `g_defer`): from then on a missing
program is drawn with the universal shader for the rest of the run and written to the cache
file without a binary, and the next start builds it with the cache's. The conclusion is kept
in the cache file's header for that driver, so later runs start with it. And it is not the
whole story: such a GL builds a program again at its first draw in each draw state, which
is what "Warming programs" below is about. `GCN_SHADER_DEFER=1` does that from the start,
and `=0` never.

Stalls measured with the cache file moved aside, and with `GCN_SHADER_NONCE=1` (every
source made new to the driver's own shader cache, as on a first run after an install or a
driver update), counting frames over 50 ms:

| run | before (`GCN_UBERSHADER=0`) | after (default) | forced |
|---|---|---|---|
| route, cache file aside | 0 | 0 | |
| route, driver's cache cold too | 3, the longest 5.4 s, 6.4 s in all | 2, the longest 3.5 s, 3.9 s in all | 1, 3.4 s |
| level start, cache file aside | 0 | 0 | |
| level start, driver's cache cold too | 3, the longest 4.5 s, 5.3 s in all | 2, the longest 3.4 s, 3.8 s in all | 1, 3.4 s |

With the driver's cache warm, the programs either scene needs (16 and 14) built in the
frame without a frame over 50 ms, before as after. Cold, what is left after is one 0.38 s
frame, the build the renderer waited for in the query that showed it would, and the
universal shader's own first draws: the driver builds it again for the state it is first
drawn in, 3.4 s in all, once, as it did in forced mode. That build was not moved to startup
then: drawing each variant once at startup with each of the nine vertex layouts, into the
EFB, took 20.6 s and left the 3.4 s in place, because the draw state the driver builds for
includes the colour mask and the blend, which those draws did not match ("Warming
programs"). The shader thread (`GCN_SHADER_THREAD=1`) was worse here than either, 4 frames,
the longest 7.8 s.

## Warming programs

On the AMD driver above, building a program is not the end of it. Its first draw in a new
*draw state* builds it again, on the renderer's thread, 250-630 ms with the driver's own
cache cold and well under a millisecond warm, and the frame waits for it -- the first time
each surface comes into view. Timing each program's first draw in each state, with the GL
finished before and after (`GCN_FIRST_DRAWS=1`), separated what the driver builds for from
what it does not:

- **built for:** the vertex layout (each of the packed vertex's nine, and the vertex shader's
  own decode, a build each: ten draws of one program into the EFB, one per layout, took
  ~400 ms each), the primitive, the colour mask, and whether and how the colour is blended;
- **not:** the depth test, function and write, which textures are bound (or that any are),
  the sampler objects, the uniforms.

A program linked at the start and drawn once there with the wrong colour mask (all four
channels, where the game's EFB without alpha has three) still cost its full build at its
first draw in play; with the game's mask most first draws fell to 0.2 ms, and with the
game's blend as well, all of them.

So the cache file keeps, with each key, the **draw states** it has been drawn in
(`draw_layout | draw_blend`, one 32-bit word each: the primitive and vertex layout, then the
GX blend mode -- its colour and alpha updates being the colour mask -- with only the fields
that apply, whether the EFB has alpha, and `dst_alpha_mode`). `draw_cmd` notes each draw's
state, and a state new to its key is appended to the file as another record of the key; a
key's records are merged when the file is read. Building the cache at the start then
**warms** each program in each of its key's states (`warm_draw`): a draw of a degenerate
triangle from zeroed vertex arrays of that layout into the EFB, with the blend and mask the
game's draws get (`gl_blend_apply`, shared with `apply_state`), each finished before the
next. The universal shader is warmed in every state any key of its variant was drawn in.
Afterwards the EFB is cleared as `render_init` left it and the state shadows forgotten, so
nothing of it reaches a frame. A warm draw that takes more than 30 ms says the GL builds at
the draw (`builds_at_use_seen`), as a slow completion query does.

On such a GL, in Hybrid, a program draws only in the states it has been built for this run
(`Program::warm`, `warm_gate`): a state it was not warmed for at the start is drawn with
the universal shader, whose own builds are few (four variants, the states the game uses)
and kept by the driver for good, and the state is warmed at the next start. A change of
draw state within a state's draws (a draw decoded by the vertex shader after a packed one)
then applies the state again, which it does not need to elsewhere.

Measured on the route the stutter was reported on (a level entered and run through,
replayed paced at the player's 360 Hz), with `GCN_SHADER_NONCE=1` for the driver's cache:

| run | frames over 20 ms in play | start |
|---|---|---|
| before: 36 keys from the cache, linked at the start | 11, each 290-920 ms, at each program's first draw | 15 s |
| after: the same keys and their 51 draw states, warmed | none | 34 s |
| after, the driver's cache warm | none | 85 ms (51 states in 16 ms) |
| no cache file, before and after | none; 3.3 s under the loading screen (a first build, then the universal shader's first draws) | 1.7 s |
| no cache file, the driver's cache warm | one of 56 ms, as the level starts (21 programs built) | 15 ms |
| the start after that, the driver's cache warm | none | 82 ms |

The one frame of 58 ms left in every run, warm or cold, is the game's own work on the guest
thread, as are the seconds of its loading screens. With no cache file, the first slow
completion query shows the driver builds where a program is used, and from then on every
program the run lacks is drawn with the universal shader: that run is smooth after its load,
and the next one warms what it saw. Building at the start is the
**Compile shaders at start** choice in the options menu (`graphics.compile_shaders_at_start`,
on by default; `render_set_shader_precompile`): the desktop builds the cache after its
window is up, a few milliseconds at a time, with the progress in the window if it takes more
than a quarter of a second (`menu::compile_shaders`). The step finishes programs one at a
time within its budget, and where the GL builds a program when asked about it, it starts
them 8 at a time rather than 16: asked about the first of a batch, AMD's driver built the
whole batch there and then, side by side (16 in 6.6 s, one at a time 0.8 s each), and the
window would have stood still for longer than Windows allows before calling it not
responding. Off, the game starts at once, each
program is built when it is first needed, and on a GL that builds where a program is used,
Hybrid draws everything not built with the universal shader.

**A first start.** With no cache file, all of that is learned in play, and on AMD's driver
a first start (a fresh build folder, or the first after a driver update) froze for 1-3 s at
a time through its first minutes: each program built, then built again per draw state, and
the universal shader too, at 0.9 s a state. So a game ships its keys with their draw states
(`SHADER_KEYS`, "A game ships its keys" above), and the first start builds and warms them
all behind the compile screen. Measured with the game the list was made for (41 keys, 66
draw states; 8x MSAA; no cache file; `GCN_SHADER_NONCE=1`), paced replays, frames over
50 ms other than the game's own loading:

| run | before (no list on desktop) | after |
|---|---|---|
| a level entered and run through | 5, of 1.0-3.0 s, as play began | none |
| another level's start | 8, of 0.9-3.8 s | none |
| the compile screen | none (2 s, the universal shader) | 61 s: 41 programs ~19 s, their 66 states 26 s, the universal shader's 16 states 14 s |
| the next start | | 0.12 s, nothing over 50 ms |

The universal shader is warmed in every state any listed key has, 14 s of the 61 on a cold
driver, so that a key the list lacks, which Hybrid then draws with the universal shader (the
driver having shown it builds where a program is used), finds it already built for the
state -- the states are few and shared by many keys -- rather than freezing for it.

**A change of MSAA.** The sample count is part of the draw state (bits 24-25), so on such a
GL a switch to a count the driver has not built for froze the game for seconds at the
first draws. A switch while the game runs (`msaa_apply`) now warms every program, in its
key's states, and the universal shader at the new count there and then, behind the
frontend's progress screen (`render_set_progress_hook`; the desktop's is the compile
screen, shown after a quarter of a second, the window's events left queued); the game waits
for that frame as for any slow one. With the driver's cache cold (41 programs, 82 states)
a switch took 37.5 s on the screen and play after it had nothing over 50 ms; a count the
driver already has took 41 ms, and one warmed earlier in the run nothing.
`GCN_MSAA_AT=<frame>:<samples>,...` makes the switches for a test.

**Prepare all MSAA levels** (Graphics tab, `graphics.prepare_all_msaa_levels`, off by
default; `render_set_shader_all_msaa`) has the start's compile screen warm every state at
every sample count the EFB can have, up to `GL_MAX_SAMPLES`, so that a switch later has
nothing to warm. Nothing records which counts are done: the driver's cache does, and a
warm state costs a fraction of a millisecond to warm again. Measured with the same 41
programs: a driver-cold first start 173 s (328 states; the universal shader's 64 of them
54 s), against 60 s for the one count; the start after it 15.6 s, the driver still
building some states at counts no run had drawn yet; the one after that 0.22 s (328
states in 121 ms), and switches to 2x, 4x and off in that run had nothing to warm.

**Where a cold first start's time goes on AMD's GL driver** (2026-11-26; 41 programs, the
player's 3x and 8x MSAA, `GCN_SHADER_NONCE=1`): about 50 s in all -- the universal shader's
four variants 1.7 s, the 41 programs' links about 15.5 s, their 58 costly draw states about
21.5 s and the universal shader's 11 about 11.7 s (0.37 s and 1.06 s a state). Mesa's D3D12
driver on the same GPU under WSL warms the same 82 states in 9.5 s. Tried, and not kept:

- *Warming on several threads*, each in a context of its own sharing the renderer's objects:
  8 threads took 33.0 s for what one took in 33.4, the draws' own times adding up to 248 s
  -- the driver builds one program at a time whatever context asks. (What a thread's context
  builds does serve the renderer's: play after it had nothing over 50 ms.)
- *The universal shader's states warmed in the background* on such a thread after the
  start: the renderer's context waited on the driver meanwhile, eleven frames of 1-2 s in the
  first seconds of play, so the 11.7 s came back as freezes.
- *Fewer states*: by first draws timed, the driver builds again for the layout, primitive,
  colour mask, logic op, blending on or off and the EFB's sample count, not for the blend's
  factors or equation, so one warm draw could stand for each such class -- 82 draws became 69,
  but the time did not change: the states left out had always cost a fraction of a
  millisecond, built already through another of their class.
- *The links*: each is built when it is first asked about, one at a time (16 in a batch took
  as long as 16 alone), and `program_init`'s first uniform query asks; a warm draw cannot come
  before it, since the samplers need their units first.

So on this driver the time is the driver's, one build after another, and what is left to
trade is coverage: not warming the universal shader would save its 11.7 s, at the price of
a freeze the first time a key the game's list lacks is drawn.

## Fog's type

BP 0xF1 holds the fog's C in its low 20 bits, then the projection bit (20: set for an
orthographic fog) and the function, fsel, in bits 21-23 -- as `GXSetFog` packs its
`GXFogType`, `fsel = type & 7` and `proj = type >> 3`. The shader key reads the two back
into that type. Until 2026-10-16 it took bits 20-23 as the type, so the projection bit
landed as the function's lowest bit and the function was read one bit up: exponential fog
(4) came out as no fog at all, linear (2) as exponential and exp2 (5) as an orthographic
linear one. A game that fogs a room with linear fog was drawn too dense, and one whose fog
is exponential (water, say) was clear. The type is now a uniform (`u_fogmode`), not part
of the key. `GCN_DRAWLOG_VERBOSE` prints each fogged draw's
type, registers, colour and, for a perspective fog, the start and end distances they make.

## Constant destination alpha

`GXSetDstAlpha` (BP 0x42: the alpha in bits 0-7, enabled by bit 8) makes every draw with
alpha updates on store that constant in the EFB's alpha instead of the TEV's; the TEV's
alpha still decides the alpha test and the blend. The renderer ignored the register, and
every draw stored its own alpha. A game that marks pixels for a later full-screen pass
through the EFB's alpha then marks the wrong ones. One game sets 0xE7 on nearly every
draw and turns it off only for its shadows, whose alpha a copy of the EFB (A8, half size)
then turns into a darkening quad (`4 * (alpha - 0xE7)`). Storing the TEV's alpha left
surfaces whose alpha came out 0xFF -- a large floor panel in front of the camera -- marked
in the shadows' place, so the quad darkened them instead of the shadows, and the copy's box
filter left a pixel-wide band of them undarkened round anything in front -- a bright halo
round the characters -- while nothing cast a shadow.

`dst_alpha_mode` (`shadergen.cpp`) decides it per draw: the shader writes the constant as
its alpha (`u_dstalpha`); when the blend reads source alpha, the TEV's goes out as a second
output and the colour's factors become `GL_SRC1_ALPHA` / `GL_ONE_MINUS_SRC1_ALPHA`, and the
alpha channel's are `GL_ONE, GL_ZERO`. Dual-source blending is core in desktop GL 3.3 and
`GL_EXT_blend_func_extended` on ES; without it, a blended draw that reads source alpha
still stores its own. The verbose draw log prints the register as `dstalpha=`.

## Depth past the viewport's range

GX clips depth before the viewport, at `-w <= z <= 0` in clip space, and clamps the depth
the viewport then makes of what is left to the buffer's 24 bits. A viewport may map depth
well past that range: a far of 10 instead of 1 squeezes the scene into the front tenth of
the buffer and leaves everything farther at the maximum. GL clips after the viewport, at
its own `[-1, 1]`, so it threw away everything past that tenth -- a whole menu backdrop
drawn that way was missing. On desktop GL the renderer now enables `GL_DEPTH_CLAMP`, which
turns off GL's near and far clipping and clamps depth instead, and the vertex shader clips
where GX does through `gl_ClipDistance[4]` and `[5]` (`z + w` and `-z` before the viewport).
Every program writes those two -- the copy and background shaders write 1 -- since an
enabled clip distance a shader leaves unwritten is undefined. The eye paths write GL's own
planes there, which keeps their clipping as it was. GL ES has no depth clamp in core and
keeps GL's clipping. `GXSetClipMode(GX_CLIP_DISABLE)` (XF 0x1005) is recorded in the pixel
state and shown in the draw log as `noclip`, but not yet honoured.

GX's near test is not exact IEEE either. Measured on a Wii (Dolphin issue 6914), a clip z +
w of -2^-23 (-1.19e-7, one float step past -1 at w 1) draws and -2^-22 is clipped; Dolphin's
hardware test for it (`hwtests`, `gxtest/clipping.cpp`) puts it as the GPU not implementing
IEEE floats strictly, so that the sum "in fact is treated as zero". Why is not known (Dolphin
PR 1366: "unclear why exactly it works on real hardware"). The renderer does what Dolphin
does: z is scaled by 1 - 1e-7 (in float, 1 - 2^-23) before the test, which at w 1 lets the
first through and clips the second, and leaves the far plane at z 0 exact. On GL ES, where
GL's own planes stand where a full-range viewport puts GX's, the scaled z also makes the
depth, which moves it by at most a step or two of the buffer.

Games draw a full-screen 2D layer just there: an orthographic projection with its near
plane at 0 and the layer at view z 1e-4, which in float comes to a clip z + w of exactly
-2^-23. Clipped exactly, a full-motion video was thrown away whole and the screen stayed
black (the decoded frames, in the textures, were fine). This note used to say both planes
got 1e-5 of w, a guess about 80 times wider than the measurement allows, and applied at the
far plane, where nothing was measured.

## Z freeze

With gen mode bit 19 set (`GXSetCoPlanar`) a triangle's depth is not its own: GX evaluates
the plane of the last triangle it set up without z freeze, at each pixel. A game sets that
plane with a triangle it culls: one placed at the far end of the frustum, then a sky box
drawn with z freeze, keeps the sky behind planets, distant craft and far terrain whatever
the sky's own geometry. Ignored, the sky wrote its own depth, a hundred units out, and
everything farther failed the depth test behind it. The flat pass now takes the plane of
each triangle draw's last triangle as it goes (`zfreeze_plane` in `render_gl.cpp`: the
vertex shader's own placement, in the target's window coordinates, culled draws included)
and a z freeze program writes `gl_FragDepth` from it (`u_zplane`). Before any plane in a
frame, a z freeze draw keeps its own depth.

An eye takes the plane the same way, from the triangle as the eye sees it
(`zfreeze_plane_eye`): the eye's projection and view, the depth mapped into the draw's band
as the vertex shader maps it, in the eye target's window coordinates. A triangle placed by
the camera (positions in view space, as a sky's reference triangle is) goes through the
eye's view of the camera, as apply_state draws it. Keeping the sky's own depth in an eye
hid everything past the dome: in a flight over a surface only the craft and the HUD were
left.

## Frames rendered in parts

A game whose EFB cannot hold its frame (anti-aliased, the EFB is 640x264) renders it in
parts and copies each to its place in the XFB, with strips to a scratch buffer between
them; the renderer assembles the parts (`Xfb` in `render_gl.cpp`). A batch used to end at
every display copy, so such a frame arrived as five batches, and that broke both headset
paths: the OpenXR frontend takes one batch per display frame, which would have run the game
at a fraction of its speed, and an eye drew every batch as a frame of its own, the last of
them a strip with nothing in it. Now the front end tracks the XFB rows each display copy
writes as the renderer does (`display_copy_ends_frame` in `xf.cpp`) and ends a batch only at
the copy that completes a frame, or one that is a whole frame by itself. Strips to an
address that never fills ride along in the next batch. A game whose display copies are
whole frames sees no change; the flat frames of a game in parts are byte-identical.

Each part draws the same scene through its own window of the frame. An eye has no window,
so it draws the commands up to the first part's display copy and leaves the rest to the
flat pass (`first_part_end`); strips copied before the first part, left over from the
previous frame, have no draws in front of them and do not count. `display_size` takes such
a frame's height from the VI rather than from a part.

## Normals a vertex does not carry, and emboss

A vertex format without a normal, or with a normal but no binormal and tangent, takes the
last ones loaded: the transform unit keeps them, as Dolphin has it. They were left
uninitialised. An emboss texgen also takes the binormal and tangent through the normal
matrix without normalising them -- a game scales them so that the light's direction along
them is the bump's offset in texels -- where the front end normalised them. Between the two,
a bump-mapped hull's second, shifted sample of its own texture landed a sizeable fraction
of the texture away, and its panel lines crawled over it as bright streaks.

## Texture offsets for lines and points

`GXEnableTexOffsets` with the offset `GXSetLineWidth` or `GXSetPointSize` gives (SU_LPSIZE
bits 16-18 and 19-21, per coordinate in SU_SSIZE bits 18 and 19) makes the rasteriser run a
coordinate's s from its value to value + 1/n across a line's width, and s and t across a
point. A game draws antialiased lines this way, from a texture whose alpha is a profile
across u, clear at both edges. GL draws a line one pixel wide with nothing across it, so the
front end moves each such coordinate to the middle of its range when it packs the vertices
(`line_point_tex_offset` in `xf.cpp`). Left at the edge, every line was fully transparent.
Lines are still one GL pixel wide at any width the game asks for.

A point is a sprite, though: GL draws it at the game's size, and a particle textured with a
puff of smoke or a spark needs the whole texture across it. With every fragment sampling the
middle of the range, smoke, dust and sparks came out as flat squares of one texel's colour.
So for a draw of points the fragment shader spreads each such coordinate back out with
`gl_PointCoord` (`u_points`, `u_point_off`, set per draw in `apply_state`; 0 for anything
else, where `gl_PointCoord` is undefined): from the vertex's value at the point's top left to
value + 1/n at its bottom right, as GX does. Points keep their size in EFB pixels in an eye.

## Draws pulled towards the camera

A game can draw a shadow or a decal over the ground pulled along the lines of sight towards
its camera, so that it wins the depth test against the surface without changing the
picture. In an eye it floats that far in front of the surface. A game's eye filter answers
`EyePushOut` for such a draw, and `render_set_push_out(units)` says how far it was pulled:
each such state is scaled about the camera so that the centre of its vertices in the frame
is that much further away (the same machinery as `render_set_hud_push`). 0, the default,
leaves it where it was drawn.

The eye draw log (`[eyedraw]`) prints each state's factor as `push=`. Its layer name is
only rewritten when the program's projection uniforms change, so it can carry over from an
earlier draw with another program; `push=` is the factor actually used.

## The eye's far plane

An eye's projection comes from the frontend, with `VrConfig::far_m` (2 km by default) as its
far plane. A world whose scenery stands farther out than that lost it in stereo: the eye
clipped what the flat view drew, and as the plane turned with the head the gap moved across
the scenery. A perspective draw in an eye now takes its far plane from the draw's own
projection (`eye_proj_for`): GX's z' = p4 z + p5 against w = -z is 0 at a distance of
p5 / p4. The eye's near plane stays. The z freeze plane in an eye uses the same projection.

## Depth bands in an eye

A viewport's far depth is clamped to the buffer's 24 bits before anything is made of it
(`vp_far`), as GX clamps the depth it writes. A game can pin its sky to the back of the
buffer with a viewport of no depth at 2^24 itself (scale 0, offset 16777216); GX writes
0xFFFFFF there, which passes LEQUAL against a cleared buffer. Until 2026-10-20 the renderer
took the offset as it was, put the sky a hair past the far plane, and GL clipped all of it:
the clear colour stood behind the world, black on the screen and in the eyes, and in a
scanner's view, which colours by ids in the frame's alpha, the eyes' leftover alpha there
coloured the sky a different id every frame.

GX has no depth-range call, but a viewport carries a z range, and a game can confine a draw
to a band of the depth buffer with it, layer by layer. The flat path has always applied the
viewport's z terms; an eye now maps its own depth into the draw's band too, which keeps the
game's layering and the eye's depth within each layer. A full-range viewport maps to itself.
The morph between theater and stereo (`u_vr` 3) maps depth the same way. Until 2026-10-14 it
did not, so for the whole transition a sky modelled tens of units out kept its modelled depth
and hid the world behind it, and pillars and ships came back only as the morph finished.

Two layers can also be placed differently in stereo, keyed on their band, for a game that
names them (`render_set_depth_layers`; `background_band`, `foreground_band` and
`foreground_scale` in `vr.txt`, usually set by the game's `config_defaults` hook). Both are
off by default.

- **Background** (a band starting at or past `background_band`) is drawn at infinity: turned
  with the head, not moved with it, and the same in both eyes. A sky modelled a short way out
  around the camera otherwise has the disparity of something near. `GCN_EYE_SKY=0` turns this
  off.
- **Foreground** (a band ending at or before `foreground_band`) is scaled towards the camera
  by `foreground_scale`. A game models a weapon or a visor large and far off, because a flat
  picture shows only angular size; scaling about the camera keeps that angular size in each
  eye and brings it nearer, so it reads smaller.
- **HUD** (a band ending at or before `hud_band`, inside the foreground's) is scaled by
  `hud_band_scale` instead, for a game whose HUD is geometry in a band of its own: modelled
  twenty units out, at the weapon's scale it stood ten metres off, a billboard; at a tenth
  it is at arm's length, the same angular size, with the weapon where it was. One scale
  does not suit a piece modelled far nearer than the rest: a flat element a few units out,
  where the rest is some tens, came to a few tens of centimetres from the eyes, painful to
  look at. `hud_push_below` and `hud_push_to` (`render_set_hud_push`, off by default) take a
  state whose nearest vertex in the frame is nearer than the first and scale it about the
  camera, on top of the layer's scale, until that vertex is at the second: the same angular
  size, at the depth of the HUD around it. The draw log names its layer `hud-band(pushed)`.

A perspective draw the game placed in view space itself -- a position matrix with no tilt,
in the camera's own frame (`PixelState::view_space`) -- is by default something held in
front of the camera: it takes the head's transform but not the world's pitch correction or
the game's own eye, so a rig of lights the game hangs before its camera stays there. A game
whose view-space draws are billboards instead -- sprites turned to face the camera but
standing at points in the scene, which is how one marks its item boxes -- says so with
`view_space_world` in `vr.txt` (`render_set_view_space_world`, usually from its
`config_defaults`), and they are drawn as world geometry: their vertices are in the camera's
frame as every world vertex is. Held before the camera, they stayed where the chase camera
saw them while the game's eye moved off into the driver's seat, and hung in the sky above
their boxes.

A game can also leave draws out of the eyes altogether (`vr::GameHooks::eye_filter`, a
`gx::EyeFilter`): the renderer asks it once per pixel state per frame, with what it knows
of the draw -- orthographic or not, indirect texturing, whether it samples an EFB copy and
whether of the whole frame, the depth band, and each texture's content hash
(`TexData::hash`, the same in every run, printed by `GCN_DRAWLOG` and `GCN_TEXLOG`) -- and
it answers keep, hide that state's draws, or hide the whole object: every draw of the
frame sharing a position matrix with one of them, which is how the untextured parts of a
rigid model go with the materials that name it. The flat view is untouched. What a game uses it for: the materials of a helmet model drawn in
the HUD's band, which on a television is the picture's edge and in a headset is a frame in
mid-air; and a screen-space ripple -- a copy of part of the frame drawn back over itself
orthographically through an indirect texture -- which the eyes would paint on the HUD frame
as a distorted square in the air, since an ortho draw has no depth to give it.

A foreground layer also keeps the game's own depth inside its band (`u_vr` 4 in the vertex
shader): the depth the flat view writes, from the camera's position and the game's
projection, instead of the eye's. A HUD's band can be 1/512 of the buffer, and the eye's
depth -- its near plane a few centimetres out -- squeezed into that cannot tell apart
surfaces closer than a large fraction of a unit at the distance a game models a HUD at: a
3D map 16 units out, its faces and outlines a few hundredths of a unit apart, broke into
stripes in two frames of every six. The game's projection was made for that band. The
order between layers is the bands' either way, and within one layer the camera's depth and
an eye's differ only by the eye's offset. `GCN_EYE_FGDEPTH=0` writes the eye's depth again.

That depth is worked out per fragment, not per vertex (`ShaderKey::fg_depth`). The game's
z/w is linear in the camera's screen, not in an eye's: interpolated between the vertices in
an eye turned away from the camera, it is wrong across a face, the more so the wider the
face and the nearer the camera. A weapon held in the hand and looked at from the side, a few
tens of centimetres out, has large faces at exactly that angle, and the error let the parts
inside it win the depth test against its shell, which opened. The vertex shader passes the
game's clip z and w, both linear in the vertex, so their perspective-correct interpolation
is exact, and the fragment shader writes their ratio into the band. Only the programs of
draws an eye gives such a layer write `gl_FragDepth`, so every other draw keeps early depth
testing. `GCN_EYE_FGFRAGDEPTH=0` interpolates the vertices' depth again, for comparing.

`GCN_DRAWLOG=<frame>` prints each draw's band and view-space box, which is how a game's
layers are found. In stereo the flat pass is trimmed (see above) and logs only what it
draws; `GCN_EYE_FULLFLAT=1` makes it list the whole frame.


## The FIFO's watermarks

A game that holds the GP at a breakpoint for a frame while it writes the next keeps
writing until the CP's overflow interrupt suspends the writing thread (the SDK's
`GXCPInterruptHandler` and `__GXOverflowSuspend`), and its underflow interrupt, once the GP
has drained below the low watermark, resumes it. `cp_watermarks` in `gx/fifo.cpp` sets the
status bits whenever the write distance crosses the marks and raises the CP interrupt
through the enable bits the SDK toggles. Without it the writer lapped the 64 KB FIFO: the
lines the GP had not reached were overwritten before it got there, and what it then
parsed was a later frame's vertices.

A FIFO's end register names its last line, not the address past it: the SDK sets it to
`base + size - 4`, and the hardware wraps after the line at the end is written (the CPU's
write pointer) or read (the GP's), as Dolphin has it. Wrapping a line early lost the last
line of a buffer filled to the brim -- which a display list sized by a dry run is: the write
pointer came back to the base with its wrap bit set, `GXEndDisplayList` took that for an
overflow and returned a size of zero, and every call of the list drew nothing.
`cp_end_excl` in `gx/fifo.cpp` is the exclusive end the arithmetic uses.

## Frames the CPU draws

A movie player decodes into RAM and points the VI at the result, with no GX display copy
involved, so the batches never carry those frames. They used to play as a black screen
with sound. The VI records the framebuffer it scans out (`vi_xfb_addr`, with
`vi_xfb_width` from PICCONF.WPL and the height from `vi_display_height`). When a frontend
has no batch to execute, it calls `render_present_cpu_xfb` (`render_gl.h`; the desktop
does). That decodes the framebuffer from RAM (YCbCr 4:2:2, BT.601 video range) and
presents it, counted and dumped like any other frame. It does so only when:

- GX has presented nothing for 100 ms;
- the framebuffer's contents differ from what that framebuffer held when GX last copied
  into it. Display copies never write RAM here, so a framebuffer the VI still points at
  during a load holds stale bytes, and those stay hidden;
- the contents differ from the last frame shown.

The second needs the framebuffer's RAM checked at every GX present, the whole of it (614 KB at
640x480), since nothing records the guest's stores to RAM: a CPU that draws into a frame after
its copy, or a movie that starts in a framebuffer GX used, changes only bytes. The check is
`bytes_check` (four CRC32C lanes): about 12 us a present here, where a serial multiply-xor
hash took 93 us, 7% of the render thread at 320 presents a second. Only equality within the
process matters, so the kind of hash changes nothing shown.

The headset frontends do not call it yet.

## Two-channel copies (RG8, GB8)

An EFB copy in RG8 or GB8 is read back as IA8. The first channel in its name becomes the
intensity and the second the alpha, as RA8 does: RG8 is (I = R, A = G) and GB8 is
(I = G, A = B). kCopyFS (and the eye's grab conversion in shadergen) had them the other
way round, with the 16-bit depth copies' bytes swapped beforehand to compensate. A game
that counts its shadow volumes in the red channel then saw no shadows. It copies the
count as RG8 and compares it, through a swap table that moves intensity into alpha,
against 0x80 with an A8_EQ TEV stage; reading the constant green, every pixel compared
as lit. With the rule the right way round the depth swaps are not needed, and depth
copies read back exactly as before: Z16 as (I = top, A = middle), Z16L as (I = middle,
A = low).

## Widescreen

`gx::set_widescreen(aspect)` (render.h; the options menu's aspect ratio) shows the game's
picture at a wider aspect than 4:3 without the game's help. The EFB stays 640 wide, so the
picture is anamorphic: the flat pass narrows what it draws by k = (4/3) / aspect in x,
about the frame's middle, and the output is letterboxed to the aspect instead of 4:3, which
stretches it back out. Per draw (`ws_factor` in render_gl.cpp):

- A perspective draw whose viewport spans the EFB's width is the camera's view: P00 and
  the off-centre term P02 are scaled by k, so the frustum takes in 1/k as much to each side.
- An orthographic draw across that viewport is 2D. Narrowed the same way it keeps its
  shape, gathered into the middle 4:3 of the picture -- a HUD, text, a menu. One whose
  vertices reach both edges of the frame (x within 0.05 of -1 and 1 in clip space) is left
  alone and still covers the frame: a fade, a full-screen background or effect, the quad
  that puts a copy of the frame back.
- A draw with a narrower viewport renders into part of the EFB, usually a texture the game
  copies out, and keeps its picture.

The z freeze plane (see "Z freeze") is found with the same narrowing.

A texgen that reads a copy of the frame at the vertex's own place on screen has to move
with the narrowed picture, or what it reads comes from beside the vertex: a mask of
shadow volumes counted into the EFB and copied, say, lands off the things that cast it,
by up to a quarter of the frame at 16:9. xf.cpp recognises one by composing the texgen's
texture and post matrices with the inverse of the position matrix, which gives the texgen
as a function of the view-space position v. A lookup into the frame is q = g*v.z and
s = a*v.x + b*v.z, with no v.y and no constant term in either, and a/g in proportion to
the projection's P00 (s/q runs over between 0.2 and 2 times the frame's own x range).
Then s/q = A*u + B in the frame's clip x, u, and narrowing u by k gives
s' = k*s + (1 - k)*B*q. This is worked out once per draw for each texgen's matrices, and
only for perspective draws across the frame, which are the ones narrowed.

Frames the CPU draws (render_present_cpu_xfb: movies) were made at 4:3 and are shown at
4:3, between bars.

What it cannot widen is the game's own culling: a game that leaves out what its 4:3 camera
does not see shows the scenery and objects at the sides missing or appearing late, the more
so the wider the aspect. A game project that can widen the camera itself -- the aspect it
builds its projection with, and the field its culling frustum is made from -- does that
with a patch or a hook of its own, reading `gx::widescreen_k()`, and tells the renderer
with `gx::set_widescreen_by_game(projection, texgens)` from a static initializer:

- `projection`: the game's perspective draws already show the wider picture, and are drawn
  as they come.
- `texgens`: so are its lookups into the frame. A game that builds those from the camera's
  4:3 numbers rather than from its projection passes false, and the renderer goes on
  moving them as above, measured against the draw's own (widened) projection.

2D and the shown aspect are handled as before either way. The VR eyes draw their own
projection and ignore the setting.

## Lighting on the GPU, and per pixel

The XF's colour channels (material and ambient colour, up to eight lights each with its
diffuse function and attenuation) were worked out on the CPU per vertex (xf.cpp,
compute_color and light_channel), a third of the transform threads' time. A draw that has
a colour channel and no texgen taking a lit colour as its coordinates (types 2 and 3) is
now lit in the vertex shader instead (`PixelState::gpu_lit`): its vertices carry their own
colours and the view-space normal (`GpuVertex::nrm`, in the packed head after the
colours), and the state carries the channel registers (XF 0x0A-0x11) and the words of the
lights a lit channel uses (XF 0x600 + 16 i), which therefore mark the pixel state dirty
when written. The shader (shadergen.cpp, `kLightingGLSL`, `gx_channel`) follows
light_channel term for term and rounds to eight bits with ties to even as the CPU does;
frame dumps of a replayed route came out within 1/255 of the CPU's, on a handful of pixels.
Unpaced, a scene went from 133 to 166 FPS. `GCN_GPU_LIGHT=0` lights every draw on the CPU.

Per-pixel lighting (`render_set_per_pixel_lighting`, the options menu; `GCN_PPL=1` for one
run) has the fragment shader work the channels out again from the interpolated view
position, normal (normalised) and vertex colours, for a GPU-lit state: the console lights
the corners of a triangle and blends, which on a large or coarse surface shows the
triangles in the highlights and falloff. It changed 1-2% of the pixels of a scene, on its
characters' shading. A draw lit on the CPU is unaffected.

## Texgens on the GPU

With the lighting moved, the texgens were the largest part of the transform threads' busy
time, about a quarter: per vertex and texgen a texture matrix, usually a post matrix, and
the q tests (transform_vertex). A draw that qualifies now sends each texgen's input row
instead -- the model-space position, normal, binormal or tangent, or a texture coordinate,
with the form's 1 -- in the slot its result went in, and the vertex shader generates the
coordinate (shadergen.cpp, `gx_texgen`): the texture matrix, q from its third row if the
texgen projects, the post matrix with the normalisation before it, widescreen's move, then
the zero-q rule. `GCN_GPU_TEXGEN=0` generates every texgen on the CPU.

The matrices belong to the draw, not the pixel state: putting them in the state would mark
it dirty at every matrix load, and a game loads matrices between most of its draws. So the
front end gives a qualifying draw a set in `Batch::texgens` (render.h: the count, four flag
bits per texgen, then each texgen's rows), shared by the draws that follow while the XF
registers, the matrix memories and the position matrix are unchanged, and names it in the
command (`Cmd::texgen`; draws merge into one command only with the same set). The first
draw of a set fills it on the transform thread from its snapshots; the renderer sends a set
to the program at each draw that names a different one (`apply_texgens`, under
`draw_cmd`), so a run of draws under one set costs nothing. In a scene where every texgen
was on the GPU that was about one upload a frame.

What qualifies, decided per draw on the guest thread (`gpu_texgen_rule`): a perspective
draw of triangles whose texgens are all regular and take their texture matrix from the
matrix index registers. An emboss reads a light and another texgen's result, and a colour
texgen a lit colour, so those stay on the CPU; so does a per-vertex texture matrix index,
which no one set can stand for; lines and points, whose texture offsets
(`line_point_tex_offset`) are added to the generated coordinates; and 2D, whose coordinates
the renderer reads back (`fit_uv_gradients`).

Widescreen's move of a lookup into the frame (above) needs B, which depends on the position
matrix, so the set is made for one: the first vertex's, the key that shares a set includes
it, and a draw whose vertices select several (read from their records) is tested with each
and stays on the CPU if any of them makes a texgen such a lookup. The move goes into the
set as k and (1 - k)*B and the shader applies it as s' = k*s + c*q. Folded into the s row
of the matrix instead, it is the same in exact arithmetic but rounds differently.

Rounding is the hard part. GLSL may fuse a multiply into the add after it, which the CPU
(`/fp:precise`, `-ffp-contract=off`) does not, and a projector's texgen -- world position to
s, t, q, with q crossing 0 over the geometry it lights -- divides by a q near 0, where a
last-bit difference is a different texel: whole triangles of a light pattern came out
differently. So `gx_texgen` writes every sum in transform_vertex's order and marks them
`precise` (`GCN_PRECISE`, from `GL_ARB_gpu_shader5` on desktop GL and GLSL ES 3.20; nothing
on ES 3.0, which can differ there). With it, frame dumps of a replayed route at 16:9, with
every texgen of the scene on the GPU, were identical to the CPU's to the bit. CPU time per
frame of a scene fell from 35.6 to 33.3 ms; its frame rate, set by the guest thread and the
front end, did not change.

The transform's own cache of B (`t_ws_key`) is keyed by matrix indices, and is now dropped
with the matrices when the matrix or post-matrix memory changes under the same registers;
before, a draw under the same indices after the game had loaded new matrices into them
could be moved by the previous draw's B.

## The transform on the GPU

With the lighting and the texgens on the GPU, the transform threads still took each vertex's
position (and normal) through its matrices: in a scene of display lists at about 200 fps,
four threads busy 2.9 cores between them, nearly half the process. A draw that qualifies
now has its packed positions in model space, as decoded, and the vertex shader transforms
them (shadergen.cpp, `gx_transform`) by the draw's matrix -- the one `Cmd::mtx` already
named in `Batch::mtxs`, which the renderer now also uploads (`apply_xf`, `u_xfm`) when it
changes, with `Cmd::xf` saying whether to. Every sum is in `transform_vertex`'s order and
`precise`, so the positions are the CPU's to the bit: a replayed route's RAM and frames,
per-pixel lighting included, were identical to the CPU's. The normal stays on the CPU and is
worked out only for a draw the GPU lights; moved as well, it made no difference to the frame
rate, and its square root and division put a few pixels 1/255 off under per-pixel lighting.

What the flat pass reads back of a 3D draw's vertices is its last triangle's plane (z
freeze), so a GPU-transformed draw's `Batch::verts` holds the view-space position of its
first vertex and its last four, which cover a list's, a strip's, a quad's and a fan's last
triangle. What qualifies, decided per draw on the guest thread (`gpu_xf_rule` in xf.cpp): a
perspective draw of triangles whose vertices all select one position matrix, lit on the GPU
or not at all, with no emboss texgen (which needs the view-space position). 2D, lines and
points, `GCN_DRAWLOG` and the synchronous transform keep the CPU's. The eyes and the stereo
pair read every vertex's position back (the HUD push, push-out, a late object's centre), so
the renderer turns this off the first time it draws either (`gx::set_gpu_transform`), and
those readers skip a GPU-transformed draw in the frames made before. `GCN_GPU_XF=0`
transforms everything on the CPU.

Measured at a level's start on an eight-core desktop: unpaced at CPU 3x and 360 Hz, 194 to
251-255 fps; paced at 360 Hz with CPU 4x, the process from 6.2 to 5.3 cores and the
transform threads from 2.9 to 1.6, while drawing more frames.

With that, the front end and the guest were each about a core and set the pace, and the
front end's largest cost was writing the indices: a million a frame in that scene, mostly
strips, one 32-bit store each into a vector that `resize` had just zeroed. `Batch::indices`
now grows uninitialised (`DefaultInitAlloc` in render.h), and strips, quads and lists are
written with SSE2 four indices a store from a pattern, the same indices in the same order:
253 to 264 fps unpaced, frames identical.

A note for comparing frames across a change to the vertex shader: the first run after it
compiles every program, and its frames came out unlike a warm run's -- across 60% of the
picture, by a few levels, the same in two different builds -- while the next run matched
the CPU path exactly. Compare warm runs.

## Decoding into the packed vertex

With the position on the GPU, the vertex a GPU-transformed draw sends is mostly what the
decode read: the model-space position, the colours, the normal and each texgen's input
row. But it still went through the transform's input record (`InVertex`, 136 bytes): the
front end and the decode pool wrote every vertex into one, and the transform threads read
it back to write the packed vertex. In a scene of 210,000 to 370,000 vertices a frame at
about 265 fps, that was some 50 MB a frame written and read again. The loop that filled
each record's defaults was a fifth of the front end's busy time, and the transform threads
took 1.7 cores, mostly to copy.

Now a draw that the GPU transforms (`gpu_xf_rule`) and that has its texgens generated
there, or no texgens, is decoded straight into its packed vertices (`decode_packed` in
xf.cpp). It goes at draw time, or with the deferred decode (`DeferredDecode::packed`).
The decode first copies a constant vertex into every slot: white colours, or an absent
colour's white; the normal (0, 0, 1) or zero; a texgen's (0, 0, 1), or the normal,
binormal or tangent the vertex inherits. Then it runs the attribute passes over the
draw at the packed stride, with the same reads and arithmetic as the InVertex decode:
position, the colours as R G B A bytes, the normal if the GPU lights the draw, and each
texgen's input row, two components and a 1 for AB11. The transform threads are left
with the texgen set, a lit draw's normals (turned into view space in place, as
`transform_vertex` does), and the view-space positions the flat pass reads back. Every
byte the GPU reads is what `transform_vertex` wrote before, so frames and replay RAM are
identical. `GCN_PACKED_DECODE=0` turns the packed decode off, and so does `GCN_LIGHTLOG`,
which reads every decoded colour.

For the decode to know where a draw's vertices go, `Batch::packed` is laid out as the draws
arrive rather than when the frame is transformed. Each command starts at the next multiple
of its stride after everything packed so far. A merged draw follows the last command,
whose stride it shares. The renderer still draws each command from its count's vertex
array with `Cmd::base_vertex`, so nothing there changed. The buffer now grows without
being zeroed, so the CPU path writes the normal of a vertex it lights itself (zero, unread)
rather than leaving whatever was there. The new layout alone made no difference to the
frame rate.

Measured at a level's start on an eight-core desktop:

| | before | after |
|---|---|---|
| unpaced, CPU 3x, 360 Hz | 262-267 fps, 5.8 cores | 312-324 fps, 2.9 cores |
| at 360 Hz with CPU 4x, 3x resolution | 264-266 fps, 5.7 cores | 323-343 fps, 3.0 cores |
| transform threads | 1.7-1.8 cores | 0.2 |
| decode pool | 1.0-1.1 | 0.55-0.65 |
| front end | 0.9 | 0.55 |
| unnamed threads (driver) | 1.0 | 0.6 |
| guest | 0.9 | 1.0 |

The driver's threads fell too. They do nothing different, so the likely cause is memory
bandwidth: at those rates the records were about 13 GB/s written and read again, and
every other thread was waiting on memory with them. On a replayed route the transform's
time per frame went from 0.81 to 0.15 ms. The guest thread is now the one that sets the
pace.

## Vertex decode on the GPU

Decoded straight into the packed vertex, a level's start was still 368,000 vertices a frame
that the decode pool wrote (0.55-0.6 of a core) and the renderer copied into the GL's buffer:
17.6 MB a frame, the renderer thread's largest cost. What those vertices came from was 2.2 MB
of records and, merged by address, 1.4 MB of the vertex arrays they index. So a draw the
packed decode would take (`gpu_xf_rule`, with its texgens on the GPU or none) is now given
to the vertex shader as those bytes, and the shader decodes it (`Cmd::dec`; xf.cpp, "Vertex
decode on the GPU"; shadergen.cpp, `kDecodeGLSL`).

- **The bytes.** At draw time the front end appends the draw's records to `Batch::raw`, as
  the command stream carried them. At each flush of the deferred decode -- when the CPU's
  decode would have read the arrays -- it finds the lowest and highest index each of the
  flush's draws reads from each array (`dec_scan`), takes per array the span from the lowest
  to the highest any draw reads, merges spans that overlap or nearly touch, and copies each
  into `Batch::raw` after the records (`dec_place`, `dec_copy`, in pieces that wrap where
  `phys_ptr`'s mask does). What the GPU reads is therefore what the CPU would have read, at
  the same moment.
- **The descriptor.** Each such command carries a `DecodeDesc` (render.h): where vertex 0's
  record is and its size, `gl_VertexID` of vertex 0, and per attribute how it is given (direct,
  8- or 16-bit index), where it is in the record, its format, count and fraction shift, and
  where its array's element 0 is in `Batch::raw`; then each texgen's input row as
  `decode_packed` builds it, the inherited normal, binormal and tangent, and a lit draw's
  normal matrix. The renderer sends it with the draw (`apply_dec`: `u_dec`, eight `ivec4`s,
  with `u_dlast` and `u_xfn` only for a draw that reads them). A command of several parts
  ("Parts of a command", below) has its parts' records and bases in a table instead.
- **The shader.** `Batch::raw` is uploaded like the vertices (`GCN_GL_UPLOAD`'s modes, per
  vertex set) and read through a buffer texture of bytes (`GL_R8UI`, unit 16). The draw has no
  vertex attributes (`g_vaos_dec`, the set's element buffer only). `gx_inputs` fetches each
  attribute byte by byte, swaps the bytes, sign-extends, converts and scales by the fraction
  shift, as `read_one` does; a colour's channels are worked out as `read_color` does and
  become floats through a table of the 256 bytes on unit 17 (`GL_R8`), which the GPU reads as
  it reads an 8-bit normalised attribute. Everything after `gx_inputs` reads what it made, as
  it read the attributes before, so the universal shader needed nothing: the vertex shader is
  every program's.

**The same values.** An 8- or 16-bit integer converted to a float is exact, and so is the
power of two that scales it; a float is its own bits. A lit draw's normal was turned into
view space and normalised on the CPU, where a plain GLSL `sqrt` and division round
differently: with them, 30 of 260 frames of a replayed route came out otherwise. So the
shader makes the normal matrix's three dot products in `transform_vertex`'s order,
`precise`, and corrects a square root and a reciprocal to the nearest float by testing the
midpoints beside each candidate: a midpoint is an odd M times a power of two, M under
2^26, so M squared, or M times the length's significand, is exact in 64 bits
(`umulExtended`), and since no float's root or reciprocal is a midpoint a test is never a
tie (`gx_nrm_exact`). The first version tested the midpoints in double precision. On AMD's
driver it came out right in nearly every frame, but a few frames in a thousand differed, and
different ones in each run, the front end inline as well. With the integers, every frame
came out the same. That needs `GL_ARB_gpu_shader5`; a GL without it (level 1 of
`set_gpu_decode`) decodes a lit draw with normals on the CPU as before, and GL ES does all of
the decode there for now.

**What stays on the CPU, and why.**
- The first and last vertex of every draw, decoded at draw time as before: the first's
  matrix indices name the draw's matrix and texgen set, and the last's normal is what the
  next draw inherits.
- The view-space position of a draw's first vertex and its last four, which the flat pass
  reads back for the z freeze plane (`zfreeze_plane`): the transform threads read them from
  `Batch::raw` after the flush (`dec_position`, `read_n`'s arithmetic), with the texgen sets.
- The indices, which `draw_impl` writes as before.
- The scan and the copies at each flush.
- Every draw the packed decode does not take: 2D, lines and points, a draw lit or with
  texgens on the CPU, per-vertex matrix indices, and everything when the transform is not on
  the GPU (the eyes, `GCN_DRAWLOG`, the synchronous transform).

**The flush.** Faster, the front end idles more, and it flushes when it is about to idle:
some 32 times a frame against 5. Waking the pool twice per flush (the scan, the copies) was
most of what the pool did, at 0.3 cores. The scan now reads each record with one 16-byte
load and gathers its indices into 16-bit lanes, byte-swapped, with one shuffle, taking a
running minimum and maximum of all of them at once (`dec_scan_simd`, SSSE3 and SSE4.1,
checked at run time). The pool is woken only for a flush of at least 65,536 such vertices or
a megabyte of copies; anything smaller is done on the front end's thread.

**Where it was tested.** A replayed route and a level's start. The decode they used: float positions, direct and through 16-bit
indices; 8-bit normals (a shift of 6) through 16-bit indices; RGBA8 colour 0 direct and
through 8-bit indices; texture coordinates of 16-bit signed, 8-bit unsigned and 8-bit signed
components with shifts of 8 and 5, direct and through 16-bit indices; texgen input rows
from the position, the normal and coordinates 0-3; lit and unlit draws. The other colour
formats, a second colour, binormals and tangents, a normal's three indices and the inherited
rows were not drawn there, and rest on the same construction. All exact against the build
before, warm caches: the route's RAM at five frames and every fifth of its 1,300 frames,
three runs and with `GCN_UBERSHADER=force`; with the front end inline (`GCN_GX_SYNC=1`),
with `GCN_DECODE_DEFER=0`, with `GCN_GPU_DECODE=0` and `=1`; and the level start's every
tenth frame of 900 with its RAM at three.

Measured at that level's start on the desktop above, unpaced at CPU 3x, alternating builds
over three rounds:

| | before | after |
|---|---|---|
| frames a second | 336-339 | 335-336 |
| process, cores | 2.82-2.89 | 2.01-2.04 |
| decode pool | 0.55-0.58 | 0.06-0.07 |
| front end | 0.53-0.54 | 0.41-0.43 |
| renderer thread | 0.37 | 0.23 |
| transform threads | 0.18-0.23 | 0.05-0.07 |
| driver (unnamed threads) | 0.19-0.21 | 0.27-0.28 |
| guest | 0.98-0.99 | 0.98 |
| uploaded a frame | 17.6 MB of vertices, 3.3 MB of indices | 3.5 MB of raw bytes, 3.3 MB of indices |
| the upload (`[rt]` vbo) | 0.74 ms | 0.24 ms |
| `GCN_GPUTIME` | 1.33 ms | 1.56 ms |
| draws a pass | 328 | 828 |

The guest thread sets the pace, so the frame rate did not move. What the CPU saved went to
the GPU and to the draws. A command ended wherever the next draw's arrays were elsewhere,
which in that scene was 415 draws a frame -- one model after another under the same state --
and where its vertex format differs, 85 more ("Parts of a command", below, took the first
back).

Where the GPU time went is the lit normal's exact square root and reciprocal, not the decode
as such nor the draws. With those draws left on the CPU (`GCN_GPU_DECODE=1`) the timeline was
1.37 ms, against 1.38 with everything decoded on the CPU and 1.58 with everything on the GPU,
at the same draw counts; and halving the draws (below) left it at 1.58. A cheaper exact test
is where any of it would come back: an exact residual from `fma`, for instance, in place of
the integer products.

**Parts of a command.** A command may now hold draws that decode alike but read their
arrays from different places (`DecodeDesc`, `kDecParts`). The front end keeps each command's
*parts* -- a run of draws with the same arrays and records one after another, `DecPart`: its
first vertex, its records, its arrays' guest addresses and, once a flush has copied them,
their bases in `Batch::raw` -- and a draw that decodes alike but reads other arrays, or
follows a flush, starts a part instead of a command. At the end of the batch (`dec_finish`)
a command of one part gets the part's bases in its descriptor, as before; one of several gets
a table of its parts appended to `Batch::raw` (count, then per part the first vertex, the
first record and the bases of the attributes read through an index), with each such
attribute's base word in the descriptor naming its column. The shader reads the table through
a second view of the same buffer, 32-bit words (`GL_R32I`, unit 18, `u_raw32`), finds the
vertex's part by a binary search on its number, and takes the record and the bases from it.
The vertex layout, the draw states and the uniforms are the same, so the programs' warming
("Warming programs") is unchanged.

At the level's start, the same build with `GCN_GPU_DECODE_MERGE=0` and without, alternating
over three rounds:

| | one part a command | parts |
|---|---|---|
| draws a pass | 828 | 413 |
| `glUniform4iv` a pass | 938 | 523 |
| process, cores | 1.98-2.01 | 1.92-1.95 |
| renderer thread | 0.18-0.21 | 0.17-0.18 |
| driver (unnamed threads) | 0.22-0.26 | 0.21 |
| `GCN_GPUTIME` | 1.57-1.60 ms | 1.57-1.67 ms |
| frames a second | 325-335 | 327-333 |

The 85 draws a frame left over are draws whose vertex formats differ; a part with its own
format would need the whole descriptor per part. Exact against the build before: the route's
RAM at five frames and every fifth of its 1,300 frames, twice and with the universal shader
forced and off (Synchronous), with `GCN_GPU_DECODE_MERGE=0` and with the front end inline;
and the level start's every tenth frame of 900 with its RAM.

`GCN_GPU_DECODE=0` decodes on the CPU as before; `=1` keeps a lit draw with normals there;
`GCN_GPU_DECODE_MERGE=0` gives each command one part.

## Anti-aliasing

`render_set_fxaa` (Graphics tab, Anti-aliasing; `GCN_FXAA=1` for one run) sends the game's
frames to the window through FXAA (kFxaaFS, the compact form of FXAA 3.11) at the internal
resolution, before they are scaled to the window; a movie (render_present_cpu_xfb) goes as
it is. It works on the finished picture, so nothing the game reads back -- EFB copies,
depth, the frame it samples -- is touched. A linear sampler is bound for its taps (the EFB
texture may be point-sampled). Supersampling is the internal resolution above the window's,
which the blit scales down. MSAA, below, is the third kind.

## MSAA

`render_set_msaa` (Graphics tab, MSAA: Off, 2x, 4x, 8x, the list cut at what the GL allows;
`GCN_MSAA=<samples>` for one run) gives the EFB multisampled colour and depth: the game draws
and clears into `g_efb_ms_fbo` (`g_efb_draw`), and `g_efb_fbo`'s single-sample textures, which
everything else already read, become its resolve. Off, `g_efb_draw` is `g_efb_fbo` and every
resolve returns at once, so frames and replays are what they were (a replayed route's RAM at
five frames and frames 895-905 identical to the build before).

**Every reader resolves the rect it reads first** (`efb_resolve`), and the resolve is kept
until the next draw or clear (`efb_drawn`; one rect for colour, one for depth, the larger
kept when two are resolved). A copy to a texture resolves its source rect with a margin of
two pixels at the internal scale, since its filtered read takes in the texels beside the
rect; a display copy and the present resolve their rect too (the XFB blit, the dump, the
window), and so do `GCN_PIXEL`'s probes. Colour is resolved by a blit, the average of the
samples: what anti-aliasing is, and what the console's own copy filter does with the
samples of its AA mode. Two readers need more than a blit:

- **Depth is the nearest sample** (`kResolveDepthFS`: `texelFetch` of each sample of the
  multisampled depth texture, the minimum written to `gl_FragDepth`). A blit of depth from
  a multisampled buffer leaves the sample to the driver, and an average is a depth no
  surface in the pixel has. A depth copy is read back as packed bytes (Z8, Z16), compared,
  or differenced between two copies (a fog volume's thickness), so it has to be one of the
  depths that were there; the nearest keeps a thin thing in front -- a branch, the edge of a
  character in a shadow map -- in the pixels it only partly covers. Sample 0 would be as
  real a depth but drops whatever does not cover that one sample's position. The price is
  that even inside a surface the depth is the nearest of the sample positions rather than the
  pixel centre's: 0x8-0x14C of the 24 bits nearer, measured, which a Z8 copy almost never
  sees and a Z16 copy can in its low byte.
- **A copy the game's CPU reads** (`set_copy_writeback`) takes its colour from sample 0
  (`kResolveOneFS`), not the average: such a copy is more often data than picture -- ids
  drawn as colours under a crosshair, read back as A8 -- and a blend of two ids at an edge
  is an id nothing was drawn with. The copy's texture holds the same, so the GPU and the CPU
  see one copy. Its depth formats are the nearest sample as above.

**Writing every sample.** When the EFB has to keep what it holds across a change -- MSAA
switched in the middle of a run, the internal scale changed -- the resolve is taken first
and drawn back into every sample (`efb_ms_fill`: a full-screen draw of the resolve's colour
and depth, `gl_FragDepth` with the depth test always passing). A CPU poke into a
multisampled EFB would have to do the same for its pixel, every sample; this runtime has no
EFB pokes or peeks yet (`efb_peek` and `efb_poke` are stubs in fifo.cpp), and when they come
a peek reads the resolve and a poke writes all samples.

**What needs nothing.** Every program shades per pixel, as before, and the GL writes its
outputs to the samples the primitive covers: dual-source blending (constant destination
alpha), the logic op (per sample in GL), the universal shader's variants, `gl_FragDepth` from
z freeze or a Z texture (one depth for the pixel's covered samples), the alpha test's
discard. No shader source changed. The routes checked (an open area, a level run through, a pause screen, a
level transition) exercised the universal shader and the game's shadow copies (RG8 and GB8
of colour, three copies a frame); a logic op, dual-source blending and depth copies were not
seen there, and rest on the GL doing per sample what it does per pixel. The eyes of a headset
have their own multisampled targets and are untouched; only the flat pass's EFB is affected.

**Warming.** AMD's driver builds a program again for its first draw at a new sample count,
as it does per colour mask and blend ("Warming programs"): the first run at 4x warmed the 28
states a short route had recorded at 4x at about 270 ms each with the driver's cache cold
for them, and a multisampled texture of one sample counted as yet another state. So the
draw state word carries the sample count in bits 24-25 (`msaa_bits`, 0 without MSAA, so a
cache from before keeps its words), a state seen at a new count is recorded in `shaders.bin`
like any other, and the start warms each state at its own count: in the EFB at the count in
use, in a scratch target of the EFB's formats at another (`warm_target`, made for the warming
and deleted after). A player who has played at 4x and off has both kept warm, and the menu
switches between them with no build. A change in the middle of a run also warms the universal
shader at the new count at once, in every state any key of its variant has been drawn in,
into a scratch target (a warm draw of points can leave a pixel, so never into the EFB):
the program states not warmed at that count go to the universal shader (`warm_gate`) until
the next start warms them.

Measured on the AMD RX 9070 XT, a level's route replayed paced, with `GCN_SHADER_NONCE=1`
(the driver's cache cold) and a cache file holding the route's states off and at 4x:

| run | frames over 20 ms in play | start |
|---|---|---|
| MSAA off, 79 states | none from the renderer (9 from the guest: two level loads and the game's 58 ms frame) | 47 s |
| MSAA 4x, 130 states (79 off, 51 at 4x) | none from the renderer (the same 9) | 69 s |
| the start after, driver warm | | 227 states in 75 ms |
| a short route, driver cold, no 4x states, switched to 4x at frame 300 | none after the switch | the switch: 12.8 s (16 universal shader states) |

The last is the worst case -- a sample count never used before, with the driver's cache cold
-- and holds the window for its length; with the driver warm the same switch takes a few
milliseconds. Warming every count at the start makes a cold start longer for a player who
has used two (69 s against 47); with the driver warm it is the 75 ms above.

**Cost.** `GCN_GPUTIME` at a level's start at 3x internal resolution (1920x1584 EFB), unpaced,
frame rates all about 320-326 fps since the guest thread sets the pace there:

| MSAA | GPU ms a frame |
|---|---|
| off | 1.58 |
| 2x | 2.12 |
| 4x | 2.45-2.75 |
| 8x | 3.0 |

So 4x costs about a millisecond at 3x, which fits a 144 Hz frame with room to spare; a game's
preset for a modern PC can take it.

**With FXAA.** The two are independent. FXAA works on the frame as it goes to the window,
after the resolve, so with both on MSAA smooths the edges of the geometry and FXAA then
softens what MSAA does not see: the edges an alpha test cuts inside a texture (leaves,
fences, hair).

**GL ES.** The multisampled EFB is two `glTexStorage2DMultisample` textures and the resolves
read them as `sampler2DMS`: GL ES 3.1. The ES 3.2 build checks the entry point at run time
and keeps MSAA off without it, as does the ES 3.0 build (ANGLE on visionOS) always
(`[gl] no MSAA: the EFB's needs GL ES 3.1`, and the menu shows it unavailable). The limit is
the least of `GL_MAX_SAMPLES` and the colour and depth texture sample limits, as a power of
two up to 8. Not yet run on a device; on the desktop driver's ES 3.2 (GL ES, below) 4x
gives the desktop build's frames.

settings.ini spells it `graphics.msaa=off|2x|4x|8x`. A file saved before the key existed
takes the value of the preset it otherwise matches (kNewerKeys), as anisotropic filtering
does.

## Anisotropic filtering

`render_set_anisotropy` (Graphics tab, Anisotropic filtering: Off, 2x, 4x, 8x, 16x;
`GCN_ANISO=<level>` decides for one run, over the menu) sets `GL_TEXTURE_MAX_ANISOTROPY` on
the samplers get_sampler makes from a unit's TX_SETMODE0/1, capped at the driver's
`GL_MAX_TEXTURE_MAX_ANISOTROPY`. The desktop loader stops at GL 3.3, so the constants are the
extension's (`GL_EXT_texture_filter_anisotropic`, or `GL_ARB_texture_filter_anisotropic`,
core in 4.6, same values); with neither the option does nothing and stderr says so.

It applies only where the game minifies linearly (TX_SETMODE0's min filter, with or without
mips): a point-sampled texture keeps its hard texels. EFB copies are left out whatever their
filter, since most are drawn back at their own size (screen effects, the frame sampled again),
where the extra taps would only blur. They get their own sampler objects for that (`efb` in the
key, above the old 32 bits), with the same parameters. Off sets nothing at all, so a sampler is
exactly what it was before the option: frames and replays are unchanged. Changing the level
updates every sampler already made at the next get_sampler, on the render thread; the warmed
programs (Warming programs) do not depend on it.

settings.ini spells it `graphics.anisotropic_filtering=off|2x|4x|8x|16x`. A file saved before
the key existed takes the value of the preset it matches in everything else (menu.cpp,
kNewerKeys / load_newer_keys), so a file saved under a preset that now names the key still
reads as that preset rather than Custom; one that matches none stays Off.

## One sampler per set of parameters

get_sampler keeps a GL sampler object per set of what it is made from, and its key now holds
every one of those in bits of its own: TX_SETMODE0's 22 bits, TX_SETMODE1's minimum and
maximum LOD, whether the texture has mips at all (all its level count decides), whether it
is an EFB copy, and a pack replacement's LOD shift ("Texture packs"). The key used to be put
together in 32 bits, `(mode0 & 0x3FFFFF) ^ (mode1 << 22) ^ (levels << 30)`: it kept two bits
of the maximum LOD and two of the level count, XORed together, so textures that differed
only there were drawn with the first one's sampler.

On a replay to frame 1300, counted by a temporary check in get_sampler, about ten draws a
frame got a sampler made for other parameters, in three ways: an 8x8 texture with four
levels and a 4x4 with three got a maximum LOD of 7 and 6 where theirs were 3 and 2, which
their own last level hides; and a 512x512 texture with ten levels and a maximum of 9 got a
sampler made for a maximum of 5, so the GPU could not go past its 16x16 level. That shows
only where the texture is drawn at under a thirty-second of its size: in that replay's
frames 895-905 and every fifth frame to 1300 (260), and in 135 frames of another replay
where it was bound wrongly some 115 times a frame, no pixel changed with the fix. RAM at
frames 300, 600, 900, 1100 and 1300 is as before, two runs after the fix are the same, and
so are the universal shader (`GCN_UBERSHADER=force`), MSAA 4x and GL ES. Samplers are not
part of a draw state, so the warmed programs and `shaders.bin` are unchanged (the file
stayed byte for byte the same over these runs).

## Shading off, flat lighting, and textures a game takes out

`gx::set_shading(false)` has every light of a lit colour channel count at one strength,
whatever its direction, distance or spotlight cone, on the CPU (light_channel) and in the
shader (`u_shading`, `u_flat_level`) alike: the channel keeps its ambient, its material and
the lights' colours (a tint the game puts in them stays), and loses the light and shade
across a surface. Scenery whose shading is baked into its vertex colours keeps that.
`gx::set_flat_light_level` is the strength: 1, the default, is a light's full strength, as
on the side of a model facing it, so every lit model is as bright all over as its brightest
side; 0.5 is the middle of its range, halfway between the side facing the light and the
side facing away. A flat picture is also a starting point for lighting a game some other
way.

The menu's Flat lighting (Graphics tab; `GCN_FLAT_LIGHT=1`, or its older name
`GCN_FLAT_SHADING=1`, for one run) is shading off at level 0.5: a model keeps one even light
that no longer changes as it turns or moves through the game's lights. It is saved as
`lighting=shaded|flat`. Older settings files load as Flat lighting where they had any kind
of flat light: `flat_lighting=1` (shading off at full strength, as the option once was) and
`lighting=no_shading` (a Disable shading option the menu had for a day, at level 1).

`render_set_texture_override(hash, on, rgba)` draws a game's texture (TexData::hash) as one
colour while on: a 1x1 texture is bound in its place. A highlight or overlay the game adds in
its TEV is taken out by binding black; a game project offers it as a switch (add_toggle).

## GL ES

The GL ES build (`GCN_GL_ES`: Android and the standalone headsets) differs from desktop GL
only inside `#ifdef GCN_GL_ES`. `<game>_gles` (diagnostics.md, "GL ES on the desktop") runs
that renderer on the desktop driver's ES 3.2 context. Checked there on 2026-11-23, on AMD's
Windows driver (ES 3.2, GLSL ES 3.20), with a replay against the desktop build: RAM at five
frames and eleven dumped frames, warm shader caches.

- **The same, but for depth ties.** RAM is the same. The frames differ in 0.01-0.26% of the
  pixels, where two surfaces lie at nearly one depth and the other one wins. GL ES has no
  depth clamp in core, so there the depth is made from the scaled z ("Depth past the
  viewport's range"). A desktop build given ES's depth path and no LOD bias drew the ES
  frames exactly. A GL ES with `GL_EXT_depth_clamp` could take the desktop path; AMD's ES
  has no such extension, so that is not done or tried.
- **LOD bias.** A sampler has no LOD bias on GL ES, and TX_SETMODE0's was left out, which
  picked other mips on 41% of a frame's pixels. Now the bias is a uniform (`u_lodbias`) added
  in the shader's `texture()` (`tex_call` in shadergen.cpp). GL adds a shader's bias to the
  sampler's before it clamps the LOD and picks the filter, so this is the desktop sampler's.
  A desktop program's source is unchanged.
- **This week's renderer.** The GPU transform and texgens, the universal shader (its frames
  equal to keys' programs), warming per draw state, MSAA 4x (the ES 3.1 path),
  anisotropic 16x, and all four `GCN_GL_UPLOAD` modes, the persistent one through
  `glBufferStorageEXT`. Each matched desktop with the same exception. Multi-bind is never on
  ES, so every ES run takes the per-unit binds. The vertex decode stays on the CPU on ES
  (`gpu_decode_support`); desktop's CPU and GPU decodes draw the same frames. Its vertex
  shaders (`usamplerBuffer`, `umulExtended`, `precise`) do compile and link as GLSL ES 3.20,
  so turning it on there is a matter of buffer-texture limits and measuring.
- **Fallbacks** (`GCN_GL_NO_EXT`). With dual-source blending, clip distances, anisotropic
  filtering, buffer storage and parallel compile hidden, each fallback said so, and the RAM
  and frames were as before. A key from a file that needs dual-source blending (a cache or a
  game's key list made on another GL) was built anyway, and its
  `#extension GL_EXT_blend_func_extended : require` would fail, fatally, on a GL without it
  (Mali has none). Such a key is now passed over (`key_buildable`). MSAA below ES 3.1 cannot
  be tried here: the driver gives 3.2 when asked for 3.1.
- **Shaders.** No glslang here, so every shader the ES build makes was compiled and linked
  on AMD's ES compiler: the vertex shader at all three decode levels, the universal shader's
  four variants, a pixel shader for each key in the shader caches at hand and each again
  with dual-source alpha (82), and the copy, resolve, FXAA and background shaders. That
  compiler rejects what mobile compilers do: an implicit int-to-float or int-to-uint
  conversion, int mixed with uint, a `sampler2DMS` or `usamplerBuffer` without a precision,
  `gl_ClipDistance` without its extension. It lets two things through: a float operated on
  with an int (`f > 0`, `f * 2`), even with `GL_EXT_shader_implicit_conversions` disabled;
  and `layout(index = 1)` without its extension. A script found no shader with the second.
  For the first, every line with an int literal beside an operator was read by hand, and
  none mixed it with a float. An int variable mixed with a float has not been checked.
- **Not checked.** The Android frontends (`android/`) were not built: there is no NDK here.
  Their calls into the renderer match its headers. Nothing ran on a tiled GPU, Adreno or
  Mali, or through the eye paths: the replay is flat. On AMD's ES each program binary takes
  some 0.4 s to load (a 16 s start from 38 binaries), where its desktop GL uses its own
  cache; that is this driver's.

## Texture packs

The Graphics tab's Texture packs options dump the textures a game draws as PNGs, and draw
PNGs and DDS files from a folder in their place, at any size: the way players make and use
HD texture packs. Files are named as Dolphin names them, so that a pack made for a game
under Dolphin loads here as it is (with the caveats under "Names" below).
`runtime/gx/texpack.cpp` does the naming, the dumping and the loading; `png_codec.cpp` reads
and writes the PNGs, and `dds.cpp` reads the DDS files and decodes their block formats.

- **Dump textures** (`graphics.dump_textures`, off by default): each texture the game
  samples is written once, as `textures/dump/<disc ID>/<name>.png`, and each of its mip
  levels as `<name>_mip1.png`, `_mip2` and so on, as Dolphin dumps them. A file already
  there is left alone, so a second run adds only what is new.
- **Load custom textures** (`graphics.load_custom_textures`, off): every PNG and DDS under
  `textures/load/<disc ID>/`, subfolders included, and under the folder named by the ID's
  first three characters (Dolphin's region-free folder; the full ID's wins where both have
  a name), stands in for the texture it is named after.
- **Prefetch custom textures** (`graphics.prefetch_custom_textures`, off): the whole pack
  is read into memory as soon as loading starts, rather than each texture the first time
  the game draws it.

The folders are relative to the working folder: where settings.ini and `saves/` are, the
build folder for a desktop build. The disc ID is the one in the disc's header, kept at boot
(`disc_id()` in runtime.h), never a constant here. `build*/` and `/textures/` are in both
repositories' `.gitignore`: a dump is disc data, and must never be committed.

### Names

`tex1_{w}x{h}[_m]_{texhash}[_{tluthash}]_{format}`, from Dolphin's rules as written down
here from its source (`TextureInfo::CalculateTextureName`), and checked against Dolphin
2609b (Windows, OpenGL backend) on 2026-11-24 ("Checked against Dolphin" below): every
texture both dumped had the same name, `_m` and `_mipN` included. What that game never
showed is still reasoned only: the palette hash (it draws no C4, C8 or C14X2 texture in
what was compared) and the C14X2 index rule below.

- `w`, `h`: the texture's size as TX_SETIMAGE0 gives it, not padded to whole blocks.
- `_m`: TX_SETMODE0's mip filter is not "none", whatever the number of levels. A texture
  is named by the sampler it is first decoded for; a game that draws one texture with mips
  on and off makes both names possible, so a lookup tries the other too (below).
- `texhash`: XXH64, seed 0, of level 0's bytes as they are in RAM, as many as its blocks
  fill (`texture_size_bytes` of the level-0 size), never the other levels. Written as 16
  lower-case hex digits. XXH64 is written from its specification (`xxh64`), and checked
  against the published values for "", "abc" and a 39-byte string.
- `tluthash`, for C4, C8 and C14X2 only: XXH64 of the palette as TMEM holds it, from the
  lowest index level 0 uses to the highest, two bytes an entry. For C4 both nibbles of
  every byte count, for C8 every byte. For C14X2 Dolphin reads each index as the byte swap
  of a single byte (its loop swaps `m_ptr[i]` where `m_ptr` points to bytes), so the index
  it sees is the high byte's low six bits times 256; that is copied as it is, since the
  point is Dolphin's names.
- `format`: the GX format number in decimal (0 I4, 1 I8, 2 IA4, 3 IA8, 4 RGB565, 5 RGB5A3,
  6 RGBA8, 8 C4, 9 C8, 10 C14X2, 14 CMPR).
- `$` in place of `tluthash` matches a paletted texture whatever its palette.
- `_mipN` (N from 1) is a mip level of the name before it. `_arb` (Dolphin's arbitrary
  mipmaps) is accepted and the levels are used as ordinary ones.

A lookup tries the exact name, then `$`, then both again with `_m` the other way. Dolphin
looks up only the first two.

A DDS takes the same names with `.dds`, and carries its own mips: a `_mipN.dds` is passed
over. Where a name has more than one file, the first is drawn, and the other kind (a PNG
with its `_mipN` files, or a DDS) only if that cannot be read. Which is first is Dolphin's
rule (do_scan), found with Dolphin 2609b, a solid PNG and a solid DDS of another colour for
each name: the
DDS where the two are in one folder (".dds" sorts before ".png"), the PNG where it is in a
subfolder that sorts before the DDS's, and the ID's folder before the region-free one.

Not done: EFB copies are neither dumped nor replaced (Dolphin's `efb1_` names); a texture is
dumped with the levels this renderer decodes, the maximum LOD rounded down, where Dolphin
rounds it up, so a dump can have one `_mip` file fewer than Dolphin's.

### Loading

The pack's folder is read on a worker thread the first time a texture is decoded after
loading is turned on; when it has been read, the texture cache drops what it holds
(`texpack_generation`) and decodes again, and each texture it decodes is looked up. A
replacement already read goes to the renderer with the texture (`TexData::custom`); one not
yet read is read on a worker thread, and the renderer swaps it in for the texture's GL
texture at a later batch (`texpack_take_ready`, `swap_in_custom_textures`). Until then the
game's own texture is drawn, so a first draw waits for no file; with prefetch on, every
replacement is read at the start and none is late. Without prefetch a replacement not asked
for in about two minutes is let go of in memory (the GL texture stays while the game uses
the texture) and read again when it comes back.

A replacement keeps the game's sampler: wrap, filters, LOD bias and anisotropic filtering
as for the original. Its mips are the pack's `_mipN` files where each is half the level
above, and are made from the level above (each texel the mean of four) from the first that
is missing or the wrong size, down to 1x1; a texture whose game sampler takes no mips gets
the replacement's top level alone. A replacement 2^s times the original's size has the
game's LOD range moved by s (`GlTex::lod_shift`, get_sampler): the GPU picks levels by the
replacement's own texel density, so the original's level L is its level L + s, and the
game's maximum LOD (and a minimum above 0) must name the same detail. A replacement larger
than the GL's GL_MAX_TEXTURE_SIZE starts at its first level that fits. The reader takes
PNGs up to 16384x16384 in every colour type and bit depth, interlaced (Adam7) or not.

A DDS is read with its legacy header or the DX10 one after it, in BC1 (DXT1), BC2
(DXT2/DXT3), BC3 (DXT4/DXT5) and BC7, and uncompressed R8G8B8A8 and B8G8R8A8 (DXGI formats
28/29 and 87/91; in the legacy header, 32 bits a texel with any byte masks, alpha 255 where
there is no alpha mask). The _SRGB formats are read as the plain ones, their values as they
are, as the game's own textures are. Its levels, as many as the header says and the file
holds whole (a short chain keeps the whole ones), are the mips. A block format the GL samples
goes to it as it is, with `glCompressedTexImage2D` (`glTexStorage2D` and
`glCompressedTexSubImage2D` on GL ES): BC1-BC3 where it has
`GL_EXT_texture_compression_s3tc`, BC7 where it has `GL_ARB_texture_compression_bptc` or
`GL_EXT_texture_compression_bptc`, or desktop GL 4.2 (`compressed_formats_init`, which says
on stderr what it lacks). Otherwise each level is decoded to RGBA8 on the worker threads.
A DDS of one level is decoded whatever the GL has, and has the rest of its chain made, as a
PNG's is. Refused, said on stderr, with the PNG of the same name used if there is one and
else the game's texture: BC4, BC5, BC6H and every other format, cube maps, volumes and
arrays, and anything truncated before its top level ends.

The decoders follow the S3TC and BPTC extensions. `GCN_DDS_CHECK=1` (desktop GL) has each
block-compressed replacement sampled by the GPU, `texelFetch` into a render target, and
compared with the decoder texel by texel. On the RX 9070 XT, over a pack of random blocks
(every BC7 mode, partition and index layout among them): BC7 exactly equal in 13.4 million
texels; BC1, BC2 and BC3 within 2 or 3 of 255 in about 40% of texels, the GPU's own rounding
of the interpolated colours and alphas, which the formats leave to the hardware. The check
does not use `glGetTexImage`: on AMD's Windows driver that decodes BC2 and BC3 otherwise
than the sampler does (each colour block by BC1's three-colour rule where c0 <= c1, BC2's
4-bit alpha times 16, and three of BC3's six-value alphas over 7 where the format has 5),
which would have made a right decoder look wrong.

A file that cannot be read -- truncated, not a PNG or DDS, a bad CRC or compressed data, a
format not read -- is named on stderr once and the game's texture stays; a `_mipN` of the
wrong size is named and made instead. A broken file never stops the game.

Turning loading on or off, or dumping on, takes effect at once: the texture cache drops all
it holds at its next lookup (a generation counter the front end compares), the renderer
deletes their GL textures a batch later as for any texture the cache lets go of, and every
texture is decoded and named again -- replaced, put back, or dumped. Turning loading off
forgets the pack; on again reads the folder again, so a pack changed meanwhile is seen.

Dumping and reading happen on two worker threads, the PNGs compressed (fixed-code deflate
with LZ77 and PNG's row filters; stored where that would be larger). The front end names a
texture only when it decodes one, and only while dumping or loading is on: off, nothing
here runs but a counter compared per lookup.

### Checked

On a replay of one game to frame 1300 (desktop GL, warm shader caches), against 20ca4e5:

- **Both off:** RAM at frames 300, 600, 900, 1100 and 1300 and frames 895-905 identical.
- **Dumping:** RAM identical, and the frames. 177 textures dumped, 1,093 files with their
  mip levels, 5.0 MB; about 1.4 s of writing on the worker threads over the run, and the
  front end's texture lookups took 172 and 178 ms over the run against 170 ms with dumping
  off, within run-to-run noise.
- **Loading:** RAM identical with each pack made from that dump by a script (in a scratch
  folder only). Every texture at 4x its size, nearest, without mip files: the frames differ
  from the original by 2 of 255 on average, from bilinear filtering across the enlarged
  texels and the made mips, as they should. Every texture recoloured: the pack's colours
  in every frame. Prefetch drew the same frames as loading on demand. A pack with 56
  unreadable files (truncated or not PNGs), 40 mip files of the wrong size and a `_mip1`
  with no level 0: the game's textures stood in for the 56, the 40 were made, no crash.
- **Toggling** (`GCN_TEXPACK_AT`): loading turned on at frame 700 drew frames 895-905 as a
  run with the pack on from the start; turned off at 600 (with dumping on from 300), as a
  run without one. RAM identical in both.
- **GL ES** (`<game>_gles`): RAM identical with loading and dumping on; the same 1,093
  files dumped; the replaced frames differ from desktop GL's in 0.01-0.04% of the pixels,
  the depth ties of "GL ES" above. A replacement goes up from client memory, not the
  batch's pixel unpack buffer.
- The PNG codec on its own: our files read back exactly and are accepted by zlib;
  Python's PNGs (dynamic codes, stored blocks, palette with tRNS, 2-bit grey, 16-bit grey
  and alpha, every row filter) read as written; every truncation of a file and 20,000
  corrupted compressed streams return an error without a crash.
- **Interlaced PNGs and DDS** (fae047f on): 60 interlaced PNGs from Python, every colour
  type at every bit depth at 1x1, 3x2, 9x7 and 33x17 (where some of Adam7's passes are
  empty), every row filter within a pass, read exactly; every truncation fails, and
  corrupted streams fail or decode without a crash. DDS files made by script: R8G8B8A8 and
  B8G8R8A8 in both headers, with and without mips, exact; BC1-BC3 encoded and random,
  with and without mips, equal to a separate reference decoder; BC7 mode 6 equal to a
  separate decoder of that mode; seven broken files (truncated, bad magic, ATI2, a cube
  map, 100000 wide, BC6H, a chain cut short) refused or cut to their whole levels;
  truncations and 20,000 corrupted headers each of three files without a crash. In the
  game, a pack of every texture 4x as BC1, BC2, BC3, BC7, R8G8B8A8 and B8G8R8A8, about
  half with mips, both headers: RAM identical; the frames 2.6 of 255 on average from the
  original (the PNG pack's 2.0, plus the block formats' loss); with S3TC hidden
  (`GCN_GL_NO_EXT`, so decoded on the CPU) one pixel more than 8 from the GPU's decode;
  prefetch the same frames; with a recoloured PNG beside each DDS, the DDS's frames; with
  59 of the DDS files broken, each named and its PNG drawn. GL ES (AMD's ES has S3TC and
  BPTC): RAM identical, compressed and with both hidden, the frames within ES's depth ties
  of desktop GL's.

### Checked against Dolphin

Dolphin 2609b (its window title; Windows, OpenGL, JIT, HLE), run with a scratch user folder
(`-u`), booting the disc with no input for 50 s and for 330 s (it reaches the game's idle
demo), against our build booting the same way to frame 3,000 and to 24,000:

- **Names.** Boot to the title: 30 textures each, 29 the same name. The one left on each
  side is a 4-bit intensity texture read from address 0 on the first frame, before the game
  has set that texture unit up, at 1024x1024 here and 512x512 there: the two start with the
  unit's registers in another state, which is no rule of naming. To the demo: 1,258 of our
  1,259 files (205 textures, 1,053 mip files) had a file of the same name in Dolphin's dump,
  the remaining one the texture above. Dolphin's 569 other files (86 textures) differ in
  their texture hash: all but one were dumped 120 to 170 s into its run, in a part of the
  demo our run did not reach (the demo it picks is not the same in both).
- **Dolphin's dump as a pack.** All 1,827 files indexed; on the replay of "Checked" above the 49 of its
  textures that replay draws were found and drawn, RAM at five frames identical, frame 900
  within 9 of 255 of ours (Dolphin's CMPR decode against ours). Booting to the demo, 232
  of its textures were read.
- **A DDS and a PNG of one name:** the first in path order, as now here (above). Until this
  check the DDS always won here, which differed from Dolphin where a PNG's path sorts first.
- **What Dolphin loads,** each in a pack of solid-colour files for every texture of the
  title screen, its frames dumped: BC1, BC2, BC3 and BC7 DDS, R8G8B8A8 and B8G8R8A8 DDS,
  PNG and interlaced PNG were drawn (the test colour over the whole title screen); BC4,
  BC5 and BC6H DDS were not, and the game's own textures were drawn. That is what this
  reader takes and refuses too.

### Making a texture pack

1. Turn on Dump textures (Graphics tab) and play through the parts of the game the pack
   should cover. The textures land in `textures/dump/<disc ID>/`, in the folder that holds
   settings.ini.
2. Pick the textures to change, edit or redraw them, at the same size or larger (2x or 4x
   of each side is usual; keep the shape). Keep the file name. Mip files (`_mip1` and on)
   can be left out, and are made from the top level; draw them only to make distant
   detail differ from a scaled-down top level.
3. Put the edited PNGs in `textures/load/<disc ID>/`, in any subfolders. A palette's hash
   can be replaced by `$` to match a paletted texture whatever palette it is drawn with.
   A DDS (BC1, BC3 or BC7 with a full mip chain, saved under the same name with `.dds`)
   loads faster and takes less memory on the graphics card than a PNG; most image editors
   and texture tools save one.
4. Turn on Load custom textures. Changes to the folder are seen when loading is turned
   off and on again. The menu shows how many textures the folder has and how many have
   been read.

A pack made for Dolphin goes in the same folder as it is, PNG and DDS files alike.
