# Diagnostics and measurement

How to drive a game without a controller, record and replay a run, measure the port, and
find out which guest code or which draw is responsible for something. Environment variables
are `GCN_*`; none of this is needed to play.

## Input logging and replay

The desktop frontend can record the controller state the guest polled, keyed by the poll's
sequence number, into `saves/inputs/<timestamp>/inputs.txt`, with a snapshot of the memory
card beside it. The path is printed at startup. Whether it does is the options menu's
Debug > Save input logs (`[debug] save_input_logs` in settings.ini), off by default: a log
and its card copy, and at each in-process restart another with about 24 MB of RAM, add up
over a player's sessions to gigabytes, and only matter for a bug report.
- `GCN_SAVE_INPUT_LOGS=1` (or `0`) overrides the setting for one run, so a test script
  records a log without touching settings.ini. (Not `GCN_INPUT_LOG`, which scripted input
  already uses for printing each press.)
- `--no-input-log` and `--input-log=<dir>` (which also names the directory) override both.
- Turned off from the menu while a log is being written, the log ends there with its `# end`
  line. Turned on, nothing starts until the next in-process restart that keeps RAM or the
  next launch: a log has to begin where its replay can, at a cold boot or at a restart.
- It changes nothing the game does, so it is not a logged switch (below). Nothing else the
  runtime writes by itself is under it: the save directory's `restart_ram.bin` is how a
  restart in a new process gets its RAM and is removed once read, and the other dumps are
  each asked for by their own variable or written on a crash.
- A frontend that never calls `input_log_configure` (the headset builds) logs as it did.

`--replay=<dir>` plays a log back, whatever the setting says: the guest reads the logged
controller instead of the live one until the log runs out, then the live controller takes
over. The run uses a scratch copy of the logged card (`memcard_replay.raw` in the log
directory), so the real card is never touched and the replay sees the same saves the
original did. A replay is recorded as a new log while logs are on, so a route can be
extended by replaying it and then playing on.

A replay is exact. Guest time is virtual (see "The clock" below): it is a function of what
the guest executes, not of the host's clock, so the Nth pad poll of the replay is the same
instant in the game as the Nth poll of the recording, every timed event (retrace, DVD
completion, decrementer) lands on the same instruction, and the RTC is started from the
recording's start time, which the log carries. A replay therefore reproduces the recording
bit for bit, including a crash at its end, unless the runtime itself has a nondeterministic
path -- which is then the bug to find. `--fast` runs a replay as fast as the host allows;
the game still sees 60 Hz.

Logs recorded before the virtual clock (version 1, keyed by presented frame) still load and
replay approximately, as they always did.

Pad polls are the SI's own, on a 120 Hz timer of virtual time, not the game's reads, so a
log keyed by them replays at the same instants on a game patched to run at a different
frame rate (`GCN_CPU_SCALE`, below): the inputs land at the same virtual times, and what
differs from there is the game's own doing.

The log format is text: a header (version, game, start time and its epoch), then one line
per change of a channel's state --
`poll frame chan connected buttons stick_x stick_y cstick_x cstick_y trig_l trig_r`, in
hex -- the clock's catch-up jumps where they happened (`jump <back-edge count> <edges>`,
decimal; see "The clock" below), and, when the run ended in a way the runtime saw (a
normal exit, a fault, a failed guest check or an interrupt), a final `# end <poll> <frame>`. A replay holds the last
state up to that end before handing over to the live pad; without the marker it hands over
at the last change, which can be well before where the run stopped, so a log that lacks
one (a run killed from outside) can be given one by hand. Lines can be edited or written
by hand; `frame` is for the reader.

A game's switch that changes what the game does rather than how it looks -- one that brings
back how a per-frame step behaved, say -- is input as much as the pad: a run made with it on
parts from a replay made with it off at the first moment it matters. Such a switch is
registered as logged (`menu::add_toggle(..., logged = true)`, game_options.h), and its state
is in the log as `option <poll> <key> <0|1>`: the value the run started with at poll 0, then
each change made from the menu, which waits for the next pad poll and takes effect at the
start of it, on the guest thread. A replay sets it at the same polls and holds a switch its
log does not name at the switch's default, so a log from before the switch existed replays
as it was recorded whatever settings.ini says; while the replay lasts the menu shows the
switch greyed out. A log started at an in-process restart begins with the switches as they
stood (input_option_start, input_option_change). A switch that is renamed, or whose sense is
turned round (on came to mean what off did), keeps its old key as an alias
(`menu::add_toggle_alias(old_key, key, inverted)`): a log's `option` line and a settings.ini
line under the old key set the switch it now is, to the value that does what the old one
did, so logs and settings saved before the change still play and load as they did. A
settings file with both keys keeps the new one's.

The desktop prints `[input] controller: <name>` when it opens a game controller. A pad
plugged in before the start arrives as an SDL event at the start; the menu's screens that
run before the game's loop (the first-boot screen, the shader compile screen) queue such
events again for it, and a run whose controller does nothing with no such line is the sign
that something took the event first (2026-11-23: the compile screen did).

F9 on the desktop writes `# mark <poll> <frame>` into the log: press it when something
goes wrong, and the moment can be found in the log, and in a replay, afterwards.

A game that restarts itself in this process keeping its RAM -- one that loads its levels
that way -- used to end the log at the restart, so nothing played after the first level
load was logged. Now the log ends there and a new one starts beside it (input_log_restart),
counted from zero as a new run's is, with the RAM the restart begins with as
`restart_ram.bin` and a `# restart <back-edge count> <ticks>` line: the clock there, since
the time base runs on through an in-process restart while a fresh process starts at zero.
`--replay=<dir>` of such a log boots from its `restart_ram.bin` (left in place) and starts
the clock at that point (pacing counts from there too: until 2026-11-23 a paced replay of
such a log slept until the host had run as long as the recording had before its restart,
minutes, before its first frame); the line's frame lines the two up (replay frame N is the run's
frame N plus it). Such a replay is deterministic, but it starts from a fresh boot, which
does not rebuild everything the in-process restart carried on (RAM dumps of one against the
recording differed in a 512 KB block and scattered heap words), so it may part from its
recording.

**A session replays exactly from its first log.** When a replay meets the restart its log
ended at, it looks for a log beside it, later by name, whose `# restart` line is the clock
where it stands, and goes on with that one through an in-process restart, as the session did
(input_replay_chain): `--replay=<the session's cold-boot log>` plays every level of it in
turn, the RAM, card and everything else carried as the session carried them. A replay that
has parted from its recording reaches the restart with another clock and ends there, as
before. Tested on a session of three logs (a cold boot and two level loads, 10842 frames at
360 Hz): the chained replay ended on the log's last poll and frame and showed what the video
of the session showed at its end.

**The settings that shape the timeline are in the log.** The refresh rate
(`vi_set_rate_scale`), late frames shown at once (`vi_set_rush`) and the CPU speed
(`clock_set_cpu_scale`) decide where retraces and pad polls fall in the guest's time, and a
replay made at other ones parts from its recording within a few hundred frames, whatever
else is right. Each setter passes its value through `input_setting`: every log starts with
them (`setting 0 vi_scale 6.0060060060060065`, `setting 0 rush 1`, `setting 0 cpu_scale 8`),
a change from the menu adds a `setting <poll> <key> <value>` line, and while a replay is in
progress the setters take the recording's values instead of settings.ini's. One the
environment sets for the run is left as it says (`GCN_VI_SCALE`, `GCN_VI_SCALE_AT`,
`GCN_VI_RUSH`, `GCN_VI_RUSH_AT`, `GCN_CPU_SCALE`): that is how a log is replayed at another
rate on purpose. A log from before 2026-11-27 has no setting lines and replays at the
replayer's settings, so give it the recording's: the user's at 360 Hz with late frames at once
needs `GCN_VI_SCALE=6.0060060060060065 GCN_VI_RUSH=1` (360/59.94, not 6.006). With late
frames off instead, a replay of such a log parted at frame 24; with them on, at frame 367.

A replay records its replayed clock jumps into its own log as well (clock_pace), so a log
made while replaying -- a route played on from a replay -- replays exactly in its turn; until
2026-11-27 only live jumps were recorded, and such a log parted at once.

A headset's poses are input too. A game hook that reads the controllers or the eyes on
the guest thread (`vr::hand_pose`, `vr::eye_views`) and steers the game by them -- aiming
a weapon from a hand, culling to where the viewer is looking -- makes the simulation
depend on them, and a replay without them parts from its recording as soon as that
matters: a session that fought its way through a room replays into standing still and
dying. So every such read is counted per kind (`hand0`, `hand1`, `eyes`) in the order the
guest makes them, and a change in what a read returned is logged against that count
(`pose <kind> <read> <valid> <values...>`, floats printed to round-trip exactly); a replay
answers the Nth read of a kind with the state its log had at read N, so the hook sees
exactly what it saw, in the harness as much as in the app. Reads from a frontend's own
threads are not logged, since they never reach the game. A log without pose lines (version
3 or earlier) or one that has run out replays with the live poses, as before. An eyes line
is over 300 characters; until 2026-10-15 the reader took lines of 256, cut every one, and
replayed the eyes as live without a word (the hands, shorter, were fine). It takes 2 KB
now and refuses a log with a longer line rather than replaying it half-read. Until the
same day a pose logged as lost (`pose eyes 17116 0`, no values) was not replayed at all: the
replay answered only records with a full set of values, so every stretch of lost tracking
went to the live pose -- in the harness its stand-in eyes, tracked and level -- and an hour's
session, with 123 such stretches, parted from its recording within minutes. A lost pose now
replays as lost.

A replay that parts from its recording says so, once: `[input] the replay has parted from its
recording: <what> at poll <n> (frame <f>), recorded between polls <a> and <b>`. Each jump and
each pose record carries the polls of the pad lines either side of it in the log, so when the
replay makes a recorded jump, or answers a pose read with the record logged at that read, at a
poll outside that span, the guest has done a different amount of work, or read the poses a
different number of times, than it did when recording. Before it the only sign was a
replay that went somewhere its player never went, minutes after the cause. The usual causes
are the game's own: a hook steering the simulation by something a replay does not
reproduce (the render thread's progress, say), or a diagnostic that reads a pose itself, so
that a run recorded with it on replays only with it on.

## Scripted input

`GCN_INPUT="frame:BUTTON:duration,..."` presses buttons at given submitted-frame counts; `+`
joins buttons (`A+B`), and `SL SR SU SD` push the control stick all the way, or as far as a
number after them says (`SR19`, 19 of 127). Presses are counted in
submitted frames, not wall-clock: display copies the guest has issued. For most games that
is one per presented frame, but a game that renders its frame in parts (graphics.md, "Frames
rendered in parts") issues several, so its count runs several times ahead of the frame
numbers the dumps carry; `GCN_INPUT_LOG=1` shows the count. It prints each press as it fires. A
scripted press is recorded in the input log like any other, so a script is one way to make
a log.

An item that starts with `@` is timed in guest seconds instead: `@40:START:0.15` presses
START at 40 s of virtual time for 0.15 s. That is the form for a stretch that hands over no
frames to count (logos, a loading screen) and for the same moment at any refresh rate,
where a frame count drifts with the frame rate. `GCN_INPUT_LOG=1` prints the seconds beside
the frame count.

## Frame dumps

`--hidden --dump-dir=DIR --dump-every=N` runs with the window hidden and writes every Nth
presented frame as a PNG. `GCN_DUMP_RANGE=a-b` restricts that to a window of frames.
`--headless` runs the guest with no renderer at all.

## Input latency

`GCN_LATENCY=<file>` (`1`: `latency.txt`) writes timestamps (steady clock, microseconds) along
the path from a press to the screen (latency.h):
- `press event`: the window's button or key event, as the frontend takes it from SDL;
- `press sample`: the frontend setting the pad with a button the last setting lacked;
- `press poll <frame>`: the SI's first poll that returns it, with the guest's count of
  submitted frames at that moment;
- one line per presented frame, numbered as `GCN_INPUT` counts frames: the guest's display
  copy, the front end reaching it, the transform handing it to the renderer's queue, the
  render thread taking it, `render_execute` returning, the GPU finishing it (a GL timestamp
  query, put on the CPU's clock), `SwapBuffers` called and returned, and a check of a 128x72
  copy of the picture, read back a few frames late so that nothing waits for it (desktop GL
  only);
- every 5 s on stderr, how often the frontend set the pad and how long a press waits for that
  on average (half a gap, weighted by the gap's length).

A press is easiest to time from a script (`GCN_INPUT`, so `sample` is when it fires) on a
screen that is still apart from what the press changes. The frame that shows it is found
once from frame dumps (`GCN_DUMP_RANGE` around a press; the dumps' numbers trail the
frame numbers by about two). It is the game's own count, so the same in every run and in an
emulator. From there each stage is the frame's timestamp minus the sample's. When the
picture is still apart from the press, the frame check finds it too: the first frame after
the poll whose check differs from the one before.

What it showed (2026-11-24, desktop GL, a 360 Hz display, windowed):
- The guest polls the pad twice a field ("Input logging and replay"), so a press waits up to half
  a field for a poll: 0.6 ms median at a 360 Hz refresh rate, 4.3 ms at 60.
- From the guest's display copy to `SwapBuffers` returning takes 0.6 ms (front end 0.01,
  transform 0.05, the queue 0.01, the renderer's GL calls 0.5, the swap 0.02), and the GPU
  is done 1.6-2.4 ms after the calls. None of the queues holds a frame when the renderer
  keeps up.
- With V-Sync off a swap never waits. With V-Sync on and the game at the display's rate, a
  swap waits 1.2 ms and the frame reaches the GPU's end 2.2 ms later: the driver holds one
  frame.
- The frontend sets the pad once a turn of its loop, so a press waits half a turn. A turn
  was a frame, or 4 ms with no frame to draw: 1.4 ms on average at 360 Hz, 2.3 ms at 60.
  The wait for a frame is 1 ms now (`GCN_RENDER_WAIT_MS`), which Windows' timer makes
  1.6-2 ms: 0.9 ms at 360 Hz, 1.1 ms at 60, at the same frame rate. Replays are unchanged:
  they feed the guest the logged pad at its poll, whenever the frontend set the pad.

Not measured: the display's own delay (scan-out, the desktop compositor in a window) and
the controller's (USB polling, the driver). Both need a camera or a capture device.

## Recording a movie

`--record=<file>` makes a movie of what the window shows -- in a headset (`--vr`) that is
the left eye, or the screen while the game is flat -- with exactly what went to the audio
device (`runtime/record.cpp`). The frames are read back at the source's own resolution
into a `--record-size=WxH` movie (2560x1440 by default): a picture about as tall as it is
wide, an eye, fills it, cropped about its centre (a Quest 3's eye at 1.4x is 2889x3180, so
2889x1625 of it); a wider one, a 4:3 screen, is fitted with bars. They are placed on a 60
fps timeline by the clock, repeated or skipped to keep to it whatever rate they arrive at
(the compositor runs at 72 or 90 Hz), and piped to ffmpeg, which must be on the PATH
(`GCN_FFMPEG` names another). The audio is written beside the movie from the first frame
on, and muxed in when the game quits, offset by when its first block came after the first
frame. Quitting normally matters: a killed process leaves `<file>.video.mkv` and
`<file>.audio.wav` unmuxed, and a game's reset loses them where it relaunches the process.

In theater the left eye is not something the app has: the panel is a quad layer, and the
compositor draws it. The first version recorded the panel's own image, so a theater
stretch played back as a flat game filling the frame, while the viewer had seen a screen
hanging on black that moved as they did. Now, while a recording runs
(`Platform::mirror_view`), the frontend draws the quad again itself, every display frame:
the panel's latest image (copied out as it is drawn, since a released swapchain image is
the runtime's) at the layer's pose and size, through the left eye's located pose and field
of view, on black, in an eye-sized target (`compose_view` in `openxr/xr_frontend.cpp`).
The window shows the same view during a recording. What it lacks is the compositor's own
work: lens distortion, which a flat movie wants left out anyway, and the timewarp between
the predicted pose and the one at display.

The encoder is the first of `h264_nvenc`, `h264_amf` and `libx264` (superfast) that a
one-frame trial can open, or `GCN_RECORD_VCODEC`'s ffmpeg arguments as they are. A
`h264_nvenc` newer than the NVIDIA driver fails that trial (the ffmpeg of 2026-10 wants
driver 610, and Quest Link holds this machine's at 591), and AMD's encoder on a Ryzen's
own graphics, idle while the NVIDIA card drives the headset, takes it at no cost to the
game. The readback is asynchronous (pixel buffers, fenced and mapped three frames later),
and a writer thread pipes the frames; when ffmpeg falls behind, a frame is not kept and
the next one is repeated for it, so the movie keeps time. The count is printed at the end:
on a 35-second flat run through AMF with four frame buffers, 39 of 2,103 frames, hence
eight.

## The eye preview

`--eye` renders through the stereo path into an offscreen target and shows that in the
window instead of the flat frame: the eye sits where the game's camera is, looking straight
ahead with a 90 degree field, so a change to the VR renderer can be looked at on a desktop
before it goes near a headset. `--first-person` puts the eye wherever the game project's eye
hook says (`render_set_eye_hook` in `runtime/gx/render_gl.h`: the renderer asks the game, per
frame, for a view transform and the draws to leave out, and a game without a hook keeps the
chase camera). With `--dump-dir`/`--dump-every` the eye's frames are written as `eye_NNNNN.png`.
An eye frame presents nothing through the EFB, so the renderer steps its presented count
once per eye frame instead, and `GCN_DRAWLOG=<n>` names the frame `eye_<n>.png` shows (it
logged nothing in the eye preview before 2026-10-12, the count never moving).

## On a headset

A game built with `ANDROID_PACKAGE` has two device-side tools besides the app.

`<game>_egl` is the GL ES renderer on a headless EGL pbuffer, run over `adb shell` from a
directory holding the image (`game.iso` or `game.ciso`). `--dump-dir`/`--dump-every`,
`--seconds=N`, `--frames=N` and `--scale=N` work as on the desktop. `--eye` renders through
the stereo path instead, with the VR settings the headset uses (the game's defaults, then
`./vr.txt` if present): `--eyes=2` renders both eyes, `--eye-size=WxH` and `--msaa=N` match
the headset's target, `--eye-yaw=deg`/`--eye-pitch=deg` turn the head (dump at two yaws:
anything that does not move is head-locked), `--eye-fov=UP,DOWN` gives the eye a
headset's asymmetric field in degrees (45,45 by default; a Quest 3's is about 43,52, and
the HUD frame is sized from the larger, so where a 2D element lands against the world can
only be checked with the field the headset has), `--eye-pos=X,Y,Z` moves the head that far
from the game's camera in metres (a step to the side is what tells near from far: a
rotation shows no parallax), and `--first-person` with `--fp-window=a-b`
calls the game's `set_first_person` hook. `GCN_EYE_GPU=1` times the eye passes,
`GCN_EYE_MORPH=0,0.5,1` dumps the theater/stereo morph at those points beside the flat
frame, and `GCN_STEREOLOG=1` prints the game's `wants_stereo` answer whenever it changes,
and in the harness its `wants_panel_pair` answer too (`panel pair` or `panel flat`), asked
every frame even in `--eye`. A replay should be checked in `--eye`, because the game reads the
eyes' poses there as it does in a headset: without them the replay parts from the recording.
The desktop build honours `GCN_STEREOLOG` too, numbering frames as its dumps are, so a
game's stereo hook can be checked against a replayed route without a device.
`GCN_RAMSNAP=<dir>` (with `GCN_RAMSNAP_EVERY`, `GCN_RAMSNAP_RANGE=a-b`) writes the low 8 MB
of guest RAM beside the frames, for finding the state such a hook reads.
`GCN_THEATER_STEREO=<metres>` draws the flat frame as the stereo pair the headset hangs on
its panel with `theater_stereo` (see "The theater panel as a stereo pair" in `graphics.md`),
the eyes that far apart; the dumps come as `frame_NNNNN_l.png` and `_r.png`, and the
desktop window shows the right eye's. `GCN_RESCALE=<frame>:<scale>` (the harness) changes
the internal scale before that presented frame, as the app does when it moves between
stereo and theater, so the first frame after the change can be dumped.

The app has no environment of its own, so `gcn_env.txt` in its files directory
(`/sdcard/Android/data/<package>/files/`), one `KEY=VALUE` per line, is put into it before
the runtime starts; `gcn_input.txt` there holds a `GCN_INPUT` script, and `GCN_REPLAY=<dir>`
in the env file replays an input log relative to that directory. Its log is
`adb logcat -s <game>`, with a line every second: compositor and game frames, the longest
wait between game frames, the render thread's time per stereo frame, how many display frames
each game frame stayed up (`held 1:a 2:b 3:c 4+:d`; even pacing is all one column), the
eyes' GPU time and the resolution dynamic resolution drew them at (`graphics.md`, "Dynamic
resolution"), and the sound ring's underruns and lowest fill in that second. The compositor's
own `VrApi FPS=` line beside it has the clocks and the app's GPU time (`App=`). Raise the
buffer first (`adb logcat -G 64M`) and capture it as the session runs: with `GCN_FRAMETIME`
on it laps even that in minutes. The variables the env file sets are read on first use, so
they all work in the app; until 2026-10-18 `GCN_FRAMETIME`, `GCN_XFSTATS` and
`GCN_APPLYSTATS` were read during static initialisation, before the env file was applied,
and could not be turned on there at all.

Every runtime thread names itself (`top -H`, the profiles): `guest` for each of the guest's
host threads, `gx-frontend`, `gx-transform`, and on a headset `xr-frame-loop`. The OpenXR
frontend hands those roles to the runtime as thread hints (`thread_hints` in vr.txt,
`XR_KHR_android_thread_settings`); a Quest 3 accepts the main and renderer ones and refuses
the workers. Turning them off and on made no difference to a replayed session's frame rate.

`GCN_XR_INPUT_LOG=1` (either frontend) prints every button action's state on change:
*inactive* means the runtime has bound it to nothing present, which is how an API layer
eating an input shows. Each implicit layer's manifest names a `disable_environment`
variable; setting those one at a time finds the one responsible. On PC, `XR_RUNTIME_JSON`
picks a runtime for one launch and Meta's `OculusMirror.exe` shows what its compositor sends
to the headset; on either platform `GCN_XR_SRGB=0` takes a linear swapchain (see `graphics.md`,
"PC VR").
`GCN_GL_DEBUG=1` on the desktop makes a debug context and prints the driver's errors and
high- and medium-severity messages, each distinct one counted rather than repeated.
`GCN_AUDIO_DEVICE=<name>` opens that SDL output device instead of the default (the PC VR
shell picks the headset's on Meta's runtime by itself).

## Measuring the guest

`GCN_PROFILE=<file>` (Linux and Android) samples the host's program counters with a profiling
timer while `<game>_bench` or `<game>_egl` runs and writes a histogram at the end; it needs no
perf permissions, which a Quest's shell does not have. On Windows the desktop takes it too: a
thread suspends every other thread about once a millisecond and reads its instruction
pointer, and the dump names each sample through DbgHelp and sums by function and thread
(`<count> <percent> <thread> <function>`), so it wants a build with a PDB (/Zi, /DEBUG; a
game project's build-prof.cmd). `GCN_PROFILE_SECONDS=<n>` writes the profile n seconds into
sampling, for a run that is killed rather than closed. Waiting threads are sampled too: leave
out the wait functions (Nt/ZwWait..., Sleep, Delay) when reading a thread's busy share. With
`GCN_TIMESCALE=0` (unpaced) the busiest thread is the one that sets the frame rate. `GCN_PROFILE_LINES=1` sums by source
line instead, for samples DbgHelp gives a neighbour's name: code with no symbol of its own,
such as the C runtime's. `_NLG_Return2` is the name it gives to anything in
`VCRUNTIME140.dll`, whose internals have no public symbols: in profiles of the transform it
has been MSVC's `lrintf`, and later `memcpy`'s small-size path -- busy work both times, not
a wait. `GCN_PROFILE_ADDR=1` shows the module and offset of such a sample, and
`GCN_PROFILE_CALLER=1` takes every sample outside the executable as the return address on
top of its stack, which names the caller of a leaf routine such as that `memcpy` path (a
sample in a routine that has pushed something gets a meaningless address instead). The
profiler's samples also misjudge how busy a thread is when the machine is loaded: the
sampler gets the CPU mostly when others block, so a thread is caught waiting more often
than it waits. A thread's own CPU time (`ProcessThread.TotalProcessorTime` in PowerShell,
read at two moments) is the measure of that, and the samples say where it goes.
When no thread is near 100% busy, the threads' busy times added up against the host's
hardware threads say whether the machine itself is the limit; `GCN_XF_DEPTH=n` (default 1)
lets n frames wait for the transform, which on an eight-thread desktop at that point only
made the threads compete (147 to 138 FPS unpaced). The kernel rounds the timer, so the
counts are proportions rather than milliseconds. `GCN_PROFILE_DELAY=<seconds>` starts
sampling later, to profile one stretch of a route. `tools/profile_report.py <file>
<unstripped binary> --addr2line=<llvm-addr2line>` sums it by function, overall and per
thread; with `--symbolizer=<llvm-symbolizer> --outer=1` instead it names each sample by the
outermost function of its inline chain -- the recompiled function a guest load was inlined
into, rather than `LD32`. Symbolise against the binary that was profiled: any other build
puts samples in the wrong functions. Both device tools take `GCN_REPLAY=<dir>` to drive a run
with an input log, and the harness `--fast` to run unpaced; `GCN_INPUT_LOG=<dir>` has the
harness record its own run's log, as the app does. A log's directory holds the card the run
started with (`memcard_a.raw`), and a replay uses it: copy the directory, not just the log.
With `--eye` the harness draws the EFB at the game's `stereo_scale`, as the app does in
stereo, unless `--scale` says otherwise. A game that reads its own frame back -- an id
buffer it picks a scan target from -- sees other pixels at another scale and goes another
way; a headset session replayed at scale 1 parted from its recording a few minutes in.

The GX front end runs on a thread of its own and the vertex transform on worker threads (see
"Threads" in `graphics.md`). `GCN_GX_SYNC=1` puts the front end back on the guest thread,
`GCN_XF_SYNC=1` runs the transform per draw there, and `GCN_XF_THREADS=N` sets how many
threads share the transform of a frame (by default half the hardware threads, 2 to 4; 2 on Android).

`GCN_STALLS=1` prints, every 60 frames, the milliseconds per frame each thread spent
waiting on another at each place one can block: the guest on the front end (its queue
full, a draw-done, a draw-sync token read), the front end on the transform, the transform
on the renderer, and how many token reads were answered a frame behind
(`GCN_GX_TOKEN_LAG`, see "Threads" in `graphics.md`). A thread's frame time minus its
stalls is its own work, which is what tells the stage that sets the pace from the ones
waiting on it. `GCN_GX_TOKEN_EAGER=1` makes the guest wait for the front end at every
token, as it once did.

`GCN_DL_CACHE` sets how the skim's display-list cache checks that a kept list is unchanged
(`graphics.md`, "The display-list cache"): `hash` (the default), `compare` (byte for byte,
for ruling out a hash collision when a frame looks wrong), or `0` to inline every list as
before.

Which stage sets the pace is easy to misread. In an unpaced harness run the guest does not
wait at the end of a frame (`kFeMaxFrames` applies in real time only), so it runs ahead and
its stalls read zero, and a profile's share per thread (CPU time, sampled) tells how busy
each thread was only relative to the others. `GCN_SCHEDLOG=1` in the headset app prints, once a
second, each named thread's run time, its time spent runnable waiting for a core, and the
core it last ran on (`/proc/self/task/<tid>/schedstat`); run time per presented frame is
each stage's real cost there, and a thread near 16.7 ms of it a frame at 60 is the one that
sets the pace. `GCN_SWITCHLOG=1` prints, per frame, how often the baton passed between the
guest's host threads and what the handoffs cost, which neither a profile nor the stall
counters see.

To measure a change against the app's conditions without the app, run the harness with
`taskset 38` (the three cores a Quest 3 app gets) and an input log, unpaced, and sample
each thread's `utime + stime` from `/proc/<pid>/task/*/stat` every couple of seconds. The
difference across a stretch of frames is each thread's CPU per frame there. It is the
steadier figure: between identical runs a stretch's frame rate moves by 1-2 fps, its
guest milliseconds per frame by about 2%. Check that a speed change is exact by dumping
frames of the stretch (`GCN_DUMP_RANGE`) from both builds and comparing the files: they
must be byte-identical, and the replay must not report that it parted.

A replay in the app runs at its recording's pace, not its own: the recorded catch-up jumps
are made and the pacer sleeps whenever the build is faster than the one that recorded, so
its frame rate is the recording's. It still gives each thread's work per frame. For the
app's own capacity, replay unpaced (`GCN_TIMESCALE=0` in `gcn_env.txt`).

`<game>_bench` runs the game with no graphics, audio or input, unpaced, and reports how fast
the guest advances; `--warmup=N` (default 8) excludes boot from the steady-state figure. Its
last column is the guest's work per presented frame in loop back-edges, the figure the
virtual clock's tick-per-edge constant is tuned against.

## The recompiled code's speed

Three things set how fast the generated C runs, measured on a desktop running a game whose
CPU skinning function was a seventh of its guest thread's time:

- Guest memory at a fixed address (`GCN_MEM_BASE`, Android and 64-bit Windows). With the
  base in a global pointer, every guest store -- through a `uint8_t*`, which may alias
  anything -- made the compiler load the pointer again for the next access.
- One inline test per access (recomp.h, `GCN_RAM_FAST`): cached main RAM is a compare, the
  load and a byte swap; everything else (hardware registers, mirrors, the locked cache, the
  page table) is one call out of line, the write-gather pipe excepted. With the MMIO and
  page-table tests and their calls inline in every access, a large function had calls all
  through its loops and MSVC kept its registers on the stack around them.
- Registers in locals (`regcache` in the game's options.txt, recomp/regcache.py): each
  function keeps the guest registers it uses in C locals and brings the CPU structure up
  to date only around what can see it (calls, the interrupt poll's slow path, returns).
  On its own it changed nothing measurable under MSVC; with the two above, the skinning
  function went from 14% to 8% of the guest thread and the game thread stopped being the
  slowest stage. It must leave a replay bit for bit the same: RAM dumps of a replayed
  route (`GCN_RAM_DUMP_AT`, `--fast`) from a build with and one without should match.
  Only frames the replay still drives compare: once it has finished, live input and the
  clock's catching up with the host make two runs of the same build differ.
  Since then each call stores back only the registers that may differ from the structure
  and reloads only those that may be read before they are next assigned, from two passes
  over the function's control flow (regcache.py, `_prune`); before, it stored every
  register the function writes and reloaded every one it uses, some thirty each way at a
  call in a large function, a sixth of the guest thread's time in recompiled code. The
  generated C shrank by 30% (130 to 92 MB for one game), and unpaced a scene's guest ran
  10% more game time per second. `regcache_full` in options.txt goes back to storing and
  reloading everything, for telling a difference from the passes.
- Compares tested where they are branched on (recomp.py, `ppc.compare_of`): a conditional
  branch on a field that a compare set earlier in the same straight run -- no label, call,
  or write to that field or to the compared registers in between -- tests `a < b` (or `>`,
  `==`, unordered) itself instead of the field's bit, so the branch no longer waits for the
  field to be assembled. The field is still set for anything else that reads it, and is
  now assembled as flags side by side (`CMPS`, `fcmp`) rather than a chain of selects.
  `no_fuse_compares` in options.txt turns the first part off.
- The back-edge count in a local (regcache.py, `vc_`): `g_vcount` is volatile, so every
  loop iteration loaded, added and stored it, and a tight loop carried its count through
  memory. A function with back-edges now counts in a local, stored with the registers at
  calls, returns and the interrupt poll, and by the `_V` forms of the memory accesses
  (recomp.h) before an access leaves main RAM, since the hardware registers read the time.
  Nothing else writes the count; another host thread that reads it sees it up to a
  function's loops late, which nothing guest-visible depends on.
- `stack_in_ram` in options.txt: loads and stores through r1 (`_SP` forms in recomp.h) go
  straight to main RAM with no range test and no slow path. Prologues and epilogues are
  mostly these. Only for a game whose stacks are all in cached main RAM; a
  `GCN_TRACE_CALLS` build stops with a message at any r1 access outside it.

  Those three together, on a desktop at a level's start (unpaced, CPU 3x, 360 Hz, two runs
  each, back to back): 0.765 to 0.834 game seconds per host second, 203 to 220 fps. A
  replayed route's RAM was identical at five frames. The guest thread is then about three
  quarters recompiled code, with no function above 8%.

Where the guest thread goes after that, in a game whose GX front end, decode and transform
are off it (unpaced, the guest is the one stage near 100% busy). The profile is by source line
(`GCN_PROFILE_LINES=1`, `GCN_PROFILE_CALLER=1`), and each line of the generated C is one guest
instruction, so a script that reads the instruction word in a sampled line's `/* PC INST */`
comment can sum the samples by kind of instruction and by what the line carries, printing
only the totals. In one such profile, 80% was generated code:
- loads 25% (17 points through registers other than r1, the game's own data, and 5 through
  r1), stores 13%;
- calls 17%: the lines with a call and its flush and reload 10%, the callees' prologues,
  epilogues and entry loads 7.5%. Calls to leaves of up to 32 instructions were about 3% of
  that. The prologues are spread over thousands of small functions, most of them with few
  floating-point registers, so it is not the saving of xmm6-15;
- branches 8%, compares 5% (fused), float arithmetic 9%, float compares 2%;
- the GX command path on the same thread 13% (the skim and the display-list cache, the
  gather pipe's lines, the FIFO's partial-command buffer): runtime work, not generated code.
Three changes came of it, each exact (a replayed route's RAM at five frames and eleven
frames identical):
- `inline_leaves[=N]` in options.txt (recomp.py, `inline_body`): a `bl` to a leaf of at most
  N instructions, 32 by default, gets the callee's body pasted in instead. A leaf here calls
  nothing (no `bl`, no tail call, no `bctr`, no helper handed `c` but the paired-single
  loads and stores, `FCTIW` and `FPSCR_READ`) and returns only by `blr`, which becomes a jump
  to just after the call. LR is set as the call set it, and `ENTER`/`EXIT` push and pop the
  callee in a tracing build. Under regcache the body then works on the caller's locals.
  13,000 calls were inlined in one game, and its generated C grew from 97 to 109 MB.
  Unpaced: 326 to 330 fps in three alternating rounds. At 64 instructions (18,400 calls, 143
  MB of C, a 63 MB executable) it was no faster than 32.
- Indirect calls look the callee up inline (`call_fn` in recomp.h, from the table in cpu.cpp)
  and go through `call_indirect` only when the slot is empty; before, each was two C calls.
  `no_inline_lookup` in options.txt goes back.
- `FCTIWZ` is one `cvttsd2si` and a test of its out-of-range result, without three
  branches before it; and the display-list cache's map hashes its key with one multiply
  instead of MSVC's byte-at-a-time FNV (1.6% of the thread).
  Those last three together: 330-331 to 332.3 fps.

**Guest registers in C arguments between generated functions: designed, not built.** The
idea was to keep the CPU-structure entry (`void fn_X(CPU* c)`) for everything that is not a
direct call: the function table, `call_indirect`/`call_fn`, mid-function entries, HLE
replacements, the `OSSaveContext` functions regcache skips, a tracing build's `ENTER`. Each
regcache'd single-entry function would get a second, internal entry that takes the registers
the dataflow says it reads in C arguments and returns what it writes, and a direct call
between two such functions would use it, so the caller neither flushes nor reloads around
it. Two things decide what that can save.

- *What must be in the structure during the call.* Whatever the callee can reach that is
  handed `c` sees the whole register file. The interrupt poll on a back-edge, any runtime
  helper, any call further down: an interrupt saves the interrupted context into an OSContext
  in guest RAM, and a context switch longjmps away with it, so every register the caller
  holds dirty must be in the structure first, or the saved context, and so RAM, differs.
  The flush can only be skipped for a callee whose whole call tree reaches nothing of the
  sort. After such a call the reload can likewise be limited only to what the tree writes.
- *What C arguments carry on the host.* The Windows x64 convention passes four integer or
  four floating-point arguments in registers and returns one value; everything past that
  goes through the stack, which is memory, as the structure is. On average a sampled call
  stored 11-17 registers and reloaded 13-17.

Measured (the guest-thread profile above, with `inline_leaves` on, direct calls only): call
lines with their flush and reload were 3.2% of the thread, the callees' prologues,
epilogues and entry loads 5.4%. Of that, the calls whose callee's whole tree is free of
polls, helpers and indirect calls -- the only ones where the flush can go -- were 1.1% and
2.1%; the rest, 5.6%, must flush as now whatever the convention. And for those calls the
gain would be smaller than inlining them, which removes the flush, the reload, the call and
the prologue altogether: raising `inline_leaves` from 32 to 64 instructions inlined 5,400
more such calls (calls to leaves of 33-64 instructions, 1.6% of the thread by the same
attribution), and was within noise (+0.3%). Samples on a call's line and on a callee's
braces pay for more than the call: they absorb the latency of the work around them.

So the C-argument convention was not built. Its exact form could save at most a share of
about 3% of the thread that, removed completely, measured as nothing. The one exact part
that needs no new convention would do as well: a call to a callee whose tree is free of
barriers flushes only what the tree reads, and afterwards drops from dirty and reloads only
what it writes (a summary per function, from the call graph). It is bounded the same way,
and is not built either. What would move the call overhead is fewer calls, which inlining
covers where it pays, or fewer barriers, which exactness forbids.

## The clock

Guest time is virtual by default. Every backward branch in recompiled code counts one
back-edge, and the time base is that count times a constant (`TICKS_PER_EDGE` in
`cpu.cpp`); events are due when the count reaches them, and the SDK's idle spin
(`idle.txt` in the game's tables) jumps the count to the next event instead of iterating.
The host is held to real time by sleeping when virtual time runs ahead. So the game's view
of time depends only on what it executed, which is what makes replays exact; the cost is
that a scene heavier than a frame's budget of back-edges looks to the game like a dropped
frame, at a threshold set by the constant rather than by the real console.

When the host cannot keep up, virtual time **catches up**: once it has fallen more than
4 ms behind the wall clock, it jumps to it (`clock_pace` in `cpu.cpp`). The game's next
reading of the time base then sees the frame it really took and steps the simulation
accordingly, as it would on a console that dropped a frame; the AI DMA's blocks come due
together and are delivered at speed, so the sound carries on; the retrace is late once.
Without this the game ran at full speed in slow motion and the sound, produced a virtual
block at a time, came up short of the device's real seconds -- audible dropouts whenever a
scene was heavy. Each jump is written to the input log (`jump <count> <edges>`) at the
back-edge count it was made at, and a replay makes exactly the recorded jumps at exactly
those counts and none of its own, so a replay stays exact; a log with none replays as
before. A host more than 100 ms behind is re-anchored rather than caught up (a load, a
shader build). `GCN_CATCHUP=0` keeps the slow-motion behaviour; `GCN_CLOCKLOG` counts the
jumps and their total.

While the guest waits idle (between frames, before the retrace it waits for) a shortfall
is caught up as soon as it passes 0.3 ms, not 4. A game that steps its world by the time a
frame took moves things on screen evenly only if each frame's step follows the host time
the frame is shown for. With the 4 ms threshold alone, a host a little slower than a raised
refresh rate gave most frames a field's step and every third or fourth one a field plus
4 ms: at 360 Hz on a desktop that managed 276 FPS, the frames' virtual steps ran from 2.0 to
7.0 ms (5th to 95th percentile) against 3.6 ms of host time each, changing by 55% of a step
from one frame to the next on average, and a character the camera follows showed a double
image. Caught up in the idle wait, the same run's steps ran 3.35-4.05 ms, within 5% of their
host times, changing 3% from frame to frame. It costs about one jump a frame in the log
when the host is behind (270 a second there; about 22 a second at 60 Hz on a host that
keeps up, where frames stayed 16.66-16.70 ms). A jump in the middle of a frame's work still
waits for 4 ms, since it lands in whatever the game was timing. `GCN_PACELOG=1` prints, per
submitted frame, its virtual and host time since the last and the jumps so far.

**A jump is not a dropped frame.** The guest waits in real time at the end of a frame for
the stages after it (`kFeMaxFrames`), and virtual time does not move while it waits, so a
jump follows; the frame still lands on its retrace. In a headset most of a heavy second can
be jumps -- 300-400 ms of every second at a full 60 frames, 600-870 ms in a scene running at
40-55 -- so counting a log's jump lines as lost time, as was once done here, reads a session
that ran at 59 frames a second as one at 45. The frame rate a session really ran at is its
presented frames per virtual second (`GCN_CLOCKLOG` on a replay, which reproduces virtual
time exactly), or its frame count over the wall-clock length of the session.

**The sound across a jump.** The blocks that came due during a jump are owed, and the AI
DMA delivers them as soon as the guest has queued the next buffer (`aid_start_block`,
`aid_block_done` in `hw/dsp.cpp`). They were once spaced a quarter of a block apart in
virtual time, to give the guest time to queue, which repaid three milliseconds of backlog
for every one the guest ran: once jumps passed 75% of virtual time the backlog outgrew that
and passed the 100 ms limit, past which it is thrown away, and the sound cut out for a fifth
to two fifths of every second. `GCN_CLOCKLOG` now prints, after each second's line, the
sound the DMA delivered in it (`[clock] audio N frames`), which should be the DMA's rate;
before the fix a replay of such a scene showed 18,700-29,000 frames a second of 32,000, and
after it the full rate through every second. What is left: a guest that fills its buffers
from its main loop rather than in the interrupt has not refilled when blocks come so close
together, and the DMA plays the same buffer again (as the hardware does when nothing new was
queued); in a slow scene that is about one block in ten, heard as crackle. Holding a block
back until the guest had queued the next one, measured in what the guest executed, was tried
and was worse: such a guest queues only after the DMA has moved on. `GCN_AIDWAV=<file>`
writes every block the DMA delivers (raw 16-bit stereo at the DMA's rate, little endian),
and `<file>.txt` each block's start, length, virtual time, whether it was delivered catching
up, its address and whether the guest had queued the next one; it works in the benchmark,
so a replay's sound can be checked block by block for repeats and broken joins.

**A jump stops at the next event.** A catch-up jump goes no further than the next timed
event or the decrementer, and none is made while an event is already due or while an
interrupt is waiting for the guest, whether or not it can take one now (`jump_room` in
`cpu.cpp`); the poll that held it back asks for the next back-edge's poll, which goes on
catching up. Before,
every event a jump passed came due at once, and the guest took only the interrupt of the
highest priority. A game writing its memory card while the host was behind showed it:
every idle wait jumped, every jump brought the card's next interrupt due, the guest took
that one each time, and the audio DMA's interrupt waited 44 ms while the DMA played one
5 ms block nine times over (a buzz). Replays are unchanged: they make the jumps their logs
recorded.

The interrupt counts while MSR[EE] is clear as well. A host stall that falls where the guest
has interrupts off (in a callback, or waiting on the renderer from one) leaves virtual time
behind with an interrupt waiting that the guest cannot take yet. Jumped across, the stall
passed one event at a time with nobody answering: the audio DMA's next buffer was never
queued, and it played the same 5 ms block once for every 5 ms the host had stalled, a
200 Hz buzz (eight repeats for a 50 ms render stall, with EE clear and the DSP interrupt
pending at every one). Held back, the shortfall waits for the guest to turn interrupts on
and is then made up an event at a time, the guest answering each; under the same stalls
the DMA repeated nothing, delivered its full rate every second, and virtual time kept to
the host's.

**A jump cut short is chased.** A jump that stopped short of the host, at an event or held
back by an interrupt, asks for a poll at the very next back-edge (`g_chase` in `cpu.cpp`),
which jumps on as soon as the event has fired and its interrupt has been answered. At
first it asked with `irq_request` alone, which `irq_poll` undid in the same poll by setting
the limit afresh after running the due events, so the next try came at the next event the
guest reached by running: catching up went one event per event, and kept up only where
events came often. At a CPU speed of 8, a guest waiting on the clock in a busy loop (a
movie timed by it) kept real time with the retrace at 360 Hz but ran at three fifths of it
with the retrace at 60; chased, it keeps real time at either, and the frame rate elsewhere is
unchanged. The extra polls change nothing but the jumps, which the log records, so replays
are unchanged too. A buzz of this kind shows in `GCN_AIDWAV`'s index as a run of blocks at one
address with the queued flag clear.

The memory card itself was why that host was behind: the whole image (512 KB) was written
to disk and renamed into place after every 128-byte page the game programmed, on the guest
thread, hundreds of times for one save. The file is now written by a thread of its own
(`hw/memcard.cpp`), which takes the latest image each time it starts a write;
`exi_card_sync()` waits for it, before a log copies the card, before the card is opened
again at a restart, and at every exit. A save that took the host 746 ms for 600 ms of
virtual time now takes 443 ms.

`GCN_DSPMAILLOG=<file>` logs the DSP's side of the audio handshake with the virtual time:
the mail both ways, the control register's writes (the guest acknowledging an interrupt),
the interrupts raised and the AI DMA's starts and queued addresses. An interrupt raised and
not acknowledged for longer than a block (5 ms) is a guest that did not get to answer it;
the AID dump's index (`queued` 0) shows the DMA playing the old buffer meanwhile.

The sound ring between the DMA and the device keeps a cushion (`audio.cpp`), 100 ms by
default and `GCN_AUDIO_CUSHION_MS` to change it. Running dry, it stays silent until the
whole cushion is back, so every underrun is a gap at least that long; 60 ms, as it was, did
not ride through the 40-60 ms a guest waits on a slow render stage.

`GCN_CPU_SCALE=N` (or `clock_set_cpu_scale` from a game's sources) makes the emulated CPU
N times as fast as the console's: the ticks per edge are divided by N, so the same frame of
work takes 1/N of the virtual time. A game that paces itself on the retrace and is patched
to wait for one field instead of two needs this, or the virtual clock itself makes its
frames two fields long; 2 is the most the clock resolves (one tick per edge). The scale can
change while the game runs: the clock keeps a base (ticks and count at the last change) and
counts from there at the new rate, so the time already elapsed keeps its value and the
pending limit is recounted. It did not at first -- virtual time was simply the count times
the ticks per edge -- and a switch a few minutes into a paced run rescaled all of that time:
halving it put every pending timer minutes away, doubling it put the guest minutes ahead of
the host and the pacer slept at every poll, and either way the game stood still for about as
long as it had run. An unpaced run never shows this, since its idle jumps cross any gap at
no cost, which is why switching mid-run looked safe in the harness.

**Loading.** A game that shows a screen of its own while it loads hands over no frames until
it is done, and what it does meanwhile goes by the CPU speed and the retrace: its loading is
work, which a raised CPU speed shortens, and a screen it animates by counting retraces (a
picture book turning its pages, say) runs as many times faster as the refresh rate is above
the console's. `clock_set_loading_after(seconds)`, from the game's sources, counts the guest
as loading once it has handed over no frame (`gx_frames_submitted`) for that much virtual
time; until its next frame the retrace comes at the console's 59.94 Hz and is never rushed
(`hw/vi.cpp`), and the CPU runs at the console's speed (or the speed set, if lower), so a
load and its screen take as long as on the console. `clock_set_fast_loading(true)` keeps
the CPU speed set during a load instead, so the load is as short as that speed makes it
while a retrace-counted screen still keeps the console's pace. Not the most the clock
allows: a screen that waits on the clock in a busy loop costs the host the CPU speed's
multiple in work per second of guest time, and at 64 a desktop kept a logo movie at a
fourteenth of real time. It is off by default (0 seconds): a game whose play has frames
that long would count them as loads. Pick the threshold above the game's longest frame in
play. The decision follows the guest's own frames and virtual time, so a replay makes the
same one, and fast loading is the game's own setting to record in the input log.
`GCN_CLOCKLOG=1` prints where each load starts and ends, and the CPU speed it ran at.

`GCN_CLOCK=host` restores wall-clock time (the ticker thread polls for due events every
200 µs). `GCN_TIMESCALE=N` paces virtual time at N× real time (0: unpaced; `--fast` on
the game, and the benchmark's default). `GCN_CLOCKLOG=1` prints once per virtual second how
virtual and host time compare, the work per presented frame and the sound delivered.

`GCN_FRAMETIME=1` prints a line per frame from each thread: the guest's interval between
presents and how much of it the GX front end took, the batch's shape, and the renderer's
time to issue it (`[rt]` for the flat pass, with the texture and vertex uploads' share and
the EFB copies'; in stereo `[eye-rt]` adds, per eye, the flat pass's time and the eye's
own). The `[rt]` line ends with the sizes of the batch's vertex and index uploads and of the
raw bytes of the draws the vertex shader decodes (graphics.md, "Vertex decode on the GPU"),
which take no vertices. A batch whose textures took more than 5 ms also gets an `[rt-tex]` line: how many
textures were deleted and in what time, and how many were uploaded, their size and time. `GCN_XFSTATS=1` prints, per frame over every 64, what the vertex transform was asked
for: vertices, how many carried a normal, how many had a lit colour or alpha channel,
light evaluations, texgens, the texgens with a post matrix or an emboss, and the texgens
the vertex shader generates instead (graphics.md, "Texgens on the GPU") -- which is
what decides where the transform's time goes. `GCN_APPLYSTATS=1` prints every 64th frame, per pass, how
many state applications there were and which groups of GL state each actually sent --
program, projection, viewport, TEV registers, textures, samplers, blend and so on, and
`texgen`, the draws whose texgen matrices had to be sent -- which
is what a state application costs on a given game. `GCN_GPU_LIGHT=0` lights every draw on
the CPU and `GCN_GPU_TEXGEN=0` generates every texgen there, the vertex work as it was
before each moved into the vertex shader: for telling a rendering difference from one of
them, frames dumped from a replay either way should be identical (see "Frame dumps").
`GCN_PACKED_DECODE=0` decodes every draw into the transform's input vertex again, instead of
straight into the packed vertex the GPU reads (graphics.md, "Decoding into the packed
vertex"); frames and RAM should be identical either way. `GCN_GPU_DECODE=0` decodes every
draw on the CPU again rather than in the vertex shader (graphics.md, "Vertex decode on the
GPU"), and `=1` leaves only the lit draws with normals there, which is all a GL without
`GL_ARB_gpu_shader5` does; frames and RAM should be identical either way, and the renderer
says on its first line why it holds the decode back when it does (`[gl]`). Both change the
vertex shader, so the first run after a switch builds every program again: compare warm
runs. `GCN_GPU_DECODE_MERGE=0` makes a command of each run of such draws that read the same
arrays, as before parts (graphics.md, "Parts of a command"): more draws, the same frames, and
no change to the vertex shader. `GCN_EYE_FULLFLAT=1` and
`GCN_EYE_KEEPDEPTH=1` undo the two stereo savings described in `graphics.md`, for
measuring them.

### GL calls

`GCN_GLSTATS=1` counts every GL call by entry point and prints, every 64th flat pass, the
average per pass: the total, each entry point's count, and how many draws came straight
after another draw with no call between them, which is the most that merging draws could
take out. `GCN_GLSTATS=2` also times each call, which is the CPU time this thread spent in
the driver for it. The driver's own threads are not counted, and the timing adds some 40 ns a
call. It works by swapping glad's entry-point pointers for counting thunks when the variable
is set (`gl_stats_install` in gl_load.cpp). The extension entry points the renderer looks up
itself (`gl_proc`) are counted the same way. Without the variable nothing is swapped. Calls
from every thread are counted, but only those between the start and end of a pass are
reported. Not on macOS, which has no loader.

`GCN_GL_BATCH=0` turns off what cut the renderer's calls (graphics.md, "The renderer's GL
calls"): the active texture unit's shadow, units bound through `ARB_multi_bind`, the sampler
left on an empty unit, and the mapped vertex upload. Frames and replay RAM should be
identical either way. `GCN_GL_UPLOAD=0|1|2|3` picks how the vertices and indices are
uploaded, whatever `GCN_GL_BATCH` says: 0 is `glBufferData`, 1 is persistent buffers
(`ARB_buffer_storage`; `1c` adds `GL_CLIENT_STORAGE_BIT`), 2 is `glBufferSubData` and 3 is
an unsynchronised `glMapBufferRange` (the desktop default); the raw bytes of the draws the
vertex shader decodes go the same way. A run's CPU numbers are best
read from per-thread CPU time, where the driver's threads are the unnamed ones. In
`[rt]` lines, the vertex upload is the same in every mode.

### GL ES on the desktop

`<game>_gles` (`ninja <game>_gles`; never built by default) is the desktop executable with the
GL ES renderer, on an ES 3.2 context the desktop driver makes (AMD's Windows driver does). It
takes the same arguments, replays and dumps, so the frames of the renderer that Android and
the headsets run can be compared with the desktop build's without a device (graphics.md,
"GL ES"). Give it its own working folder: its shader cache holds other programs and binaries.

`GCN_GL_NO_EXT=<name>[,<name>...]` hides extensions from the renderer's checks (`gl_has_ext`),
to try its fallbacks on a GL that has them: `GL_EXT_blend_func_extended`,
`GL_EXT_clip_cull_distance`, `GL_EXT_texture_filter_anisotropic`, `GL_EXT_buffer_storage` /
`GL_ARB_buffer_storage`, `GL_KHR_parallel_shader_compile`, `GL_ARB_multi_bind`,
`GL_ARB_gpu_shader5`. It hides them from the renderer only: a shader's own
`#ifdef GL_EXT_clip_cull_distance` still sees the driver's.

## The sound mix

The DSP is emulated at a high level (`hw/dsp_hle.cpp`): the boot ROM's handshake, then the
ucode the game booted, picked by a hash of it -- the same hash Dolphin's ucode table uses
(`HashEctor`), logged by `--log=dsp` as `boot ucode: ... hash=XXXXXXXX`. AX (`hw/ax.cpp`)
follows Dolphin's AX HLE version for version, and its versions differ in ways that change
the mix, so it keys on that hash as Dolphin does:

- **4E8A8B21, the 2001 AX**: no low-pass filter in the parameter block (its loop counter is
  word 93) and the first mixer-control layout: main L/R always, bit 0 AuxA, bit 1 AuxB, bit 2
  surround (with the aux buses' surround), bit 3 every ramp, bit 4 Pro Logic II mixing, where
  the low bits mean something else. No compressor.
- **Every later GameCube AX**: a low-pass filter at words 93-96, the loop counter at 97, the
  compressor command (0x12) and a bit per bus: 0x1 main L, 0x2 main R, 0x4 main S, 0x8 their
  ramps; 0x10 AuxA L, 0x20 AuxA R, 0x40 their ramps, 0x80 AuxA S, 0x100 its ramp; 0x200 AuxB L,
  0x400 AuxB R, 0x800 their ramps, 0x1000 AuxB S, 0x2000 its ramp. 0x4000 (Pro Logic II: the
  AuxB buses take the surround input) is not modelled, as in Dolphin.

Until 2026-11-24 every AX was read as the 2001 version. A later version's voices came out
wrong in both ways the hardware's mix has: a voice with bit 0x10 (AuxA L) was taken for a Pro
Logic II voice, which in the 2001 layout has no surround send, so its main S was dropped; and
every voice was mixed to main L and R whatever its bits said. A list that begins by setting
main L and R from the surround buffer the last frame's output uploaded (0x07 reading the
address the output command, 0x0E, writes surround to) hears the surround bus in both channels
one frame (5 ms) late, on the hardware as here; with the S sends gone, that centred,
slightly delayed copy was missing, and what was left was wider and pulled to one side. How
it was found, and the numbers: the parameter blocks' mixer-control words matched the new
layout exactly where each voice's volumes were non-zero (a voice with only R volumes had
0x2/0x20/0x400 and no 0x1/0x10/0x200), and on the same idle demo, against Dolphin's DSP dump,
the L/R correlation, side/mid ratio and 5 ms autocorrelation came back to Dolphin's. On the
stretch that lined up best (25 s of demo, 0.82 sample correlation at 60 Hz): Dolphin L-R
+1.77 dB, correlation 0.764, side/mid -8.4 dB, 5 ms autocorrelation 0.38; before, +5.09 dB,
0.549, -4.4 dB, 0.17; after, +1.84 dB, 0.767, -8.5 dB, 0.39. Over a whole demo pass the
5 ms term still came out a little higher than Dolphin's (0.22-0.23 against 0.19 at 60 Hz,
0.29-0.32 at 360 Hz with the CPU at 8x), but there the game's own sounds differ: Dolphin's two
passes of the demo measure the same, ours do not, so that is the game's timing, not the mix.

Also as Dolphin, for every version: each bus a voice is mixed to keeps the last sample in the
block's depop words (41-49: main L, AuxA L, AuxB L, main R, ... AuxB S), which the AX library
reads to ramp out a voice that stopped; the volume envelope is signed; each voice's
contribution is clamped to 16 bits; a stream that loops counts it in the loop counter. The
compressor scales main L/R by a 5 ms ramp from the table the command names, the attack ramp
chosen by how far the last release had got, whenever either passes the threshold.

**Not modelled** (nor in Dolphin's HLE): the initial time delay (ITD, word 27 on: the
hardware's interaural delay for a 3D voice), and Pro Logic II's AuxB input. **Different from
Dolphin**: sample-rate conversion is linear for the polyphase mode too (Dolphin uses the
4-tap filter from `dsp_coef.bin` when it has one, and its linear mode interpolates between
the oldest two of the last four samples, about two input samples later than ours); and 0x10
(`MIX_AUXB_LR`) adds AuxB R back into main R, where Dolphin subtracts it.

The mix runs a 5 ms DSP frame per command list, at the AI DMA's pace in virtual time; nothing
in it counts video frames, so the refresh rate and the CPU speed do not move it.

**Looking at it.** `GCN_AXSTATS=1` prints every 400 frames (2 s): the voices running, the
peak, the version (`v2001`), which commands the lists used and how many voice-frames ran with
each mixer-control word. `GCN_AIDWAV=<file>` is the DSP's output, the same point as Dolphin's
DSP dump (see "The clock" for its index file); `GCN_WAV=<file>` is what went to the device,
the DSP's output resampled to 48 kHz with the streamed disc audio mixed in.

**Comparing with Dolphin.** With `[DSP] DumpAudio = True` (and `DumpAudioSilence = True`, so
its timeline has no gaps) in a scratch user folder's `Dolphin.ini` (`-u <folder>`), Dolphin
writes `Dump/Audio/<id>_<time>_dspdump.wav` (the DSP's output, L/R, a 32,028 Hz header) and
`..._dtkdump.wav` (streamed disc audio) separately; a killed process leaves the header's sizes
unwritten, so read the data after its 44 bytes. Booted with no input, both reach the same
logos, movie and idle demo, a few seconds apart for load times: align each stretch by its
envelope (10 ms RMS, log, cross-correlated), then to the sample on the mid signal. A demo
whose sounds start at the same game frames in both lines up to about 0.6-0.7 normalised
correlation; a pre-rendered movie's audio, to the sample. Compare the L-R level, the L/R
correlation, side/mid and the mid signal's autocorrelation at the lags that matter (here
5 ms) rather than the samples: the game's own timing still differs by a few milliseconds.
The output backend acts after the dump, on the way to the speakers; so would DPL2 decoding,
but Dolphin runs its decoder only with the DSP on LLE (`ShouldUseDPL2Decoder` is
`DPL2Decoder && !DSPHLE`, and its audio settings grey the box out under HLE), so with HLE a
`DPL2Decoder = True` in `Dolphin.ini` changes nothing and Dolphin plays the plain stereo.

### Surround

The options menu's Emulation tab has **Surround: Off / Pro Logic II** (`sound.surround = off`
or `pro_logic_ii` in settings.ini; `GCN_SURROUND=0|1` for one run; off by default and in no
preset). Off plays the mix as it is. Pro Logic II decodes the 48 kHz stereo, after the DSP
and the streamed disc audio are mixed, to 5.1 (`audio.cpp`, "Surround"): a time-domain
active matrix decoder written from the published description of Pro Logic II (K. Gundry, "A
New Active Matrix Decoder for Surround Sound", AES 19th International Conference, 2001), not
from any decoder's code. In short: the passive matrix (C = 0.707 (L+R), Ls = 0.8165 L -
0.5774 R, Rs = 0.8165 R - 0.5774 L, at sqrt(2/5) so that a diffuse input keeps its power),
steered by dominance. The left/right and centre/surround dominances come from the powers of
L, R, L+R and L-R, smoothed fast (5 ms) and slow (60 ms), the fast one followed when it moves
far from the slow one. Together they place the dominant signal on the matrix's circle, where
it is panned at constant power between the two speakers either side, by the square of how
dominant it is. The surrounds keep the polarity of their side, so a rear source comes back
out of phase in a downmix. The LFE stays silent: Pro Logic II has none, nor has Dolphin's
decoder as Dolphin sets it up (FreeSurround with its bass redirection off).

What the device gets: one whose shared-mode format has 6 channels is opened with 5.1 (FL FR
FC LFE BL BR); one with 8 or more with 7.1, the surrounds on the sides as Dolphin's 5.1 layout
puts them on a 7.1 device; a stereo one gets the 5.1 mixed back down as cubeb mixes
Dolphin's float 5.1 on a stereo device: L = FL + 0.707 FC + 0.707 SL (+ 0.707 LFE), R
likewise, with no normalisation. The setting reopens the device when it changes. The movie
recorder and `GCN_WAV` take that stereo whatever the device; `GCN_SURROUND_WAV=<file>` writes
the six channels (raw 16-bit, 48 kHz, FL FR FC LFE SL SR); `GCN_AUDIO_CHANNELS=<n>` stands in
for the device's channel count, so the 5.1 and 7.1 paths can be tried with SDL's disk driver
(`SDL_AUDIODRIVER=disk`, `SDL_DISKAUDIOFILE=<file>`). The guest never sees any of it: the
decoder runs in the device's callback, on what the DMA has already delivered.

Checked (2026-11-24): synthetic sources land where the matrix puts them (centre to FC and
back unchanged in the stereo downmix; hard left/right to FL/FR; L = -R split equally to the
surrounds and back 3 dB down, still out of phase; Pro Logic II's encoded Ls and Rs to their
own speaker with about 55 dB of separation; diffuse noise -4 dB on each of the five, its power
kept). On a game's own mix, mostly centred, the stereo downmix came out about 2 dB louder
than the plain stereo (cubeb does not normalise). The decoder runs at about 150x real time on
one thread. At 360 Hz with the CPU at 8x, a cold boot with it on had the same single underrun
and the same click-detector count as with it off (3,245 against 3,257 in 200 s, the game's
own transients), its stereo equal to its six channels mixed down to within rounding, and the
7.1 path through SDL's disk driver bit-exact against `GCN_SURROUND_WAV`. Replays are unchanged:
the decoder never touches the guest.

## Textures

`GCN_TEXLOG=1` prints a line per decoded texture: frame, id, guest address, format, size and
how many top-level texels are not black -- which tells a texture the game never wrote (all
zero) from one the shader mishandles. For an indexed texture it adds the palette entries the
texels use, decoded, and which palette variant this is. `GCN_TEXDUMP=<dir>` writes each
texture's top level as `<dir>/tex_<id>.png`, alpha forced opaque.

The texture cache checks a texture's texels once per frame, assuming a game does not rewrite
a texture between two draws of one frame. `GCN_TEXHASH_ALWAYS=1` checks on every lookup; if
an artifact goes away under it, the game is doing exactly that. (Palettes are not subject to
this: an indexed texture is decoded once per distinct palette its texels see, so a font drawn
black for a shadow and then white in the same frame gets both.)

An EFB copy lives on the GPU and is never written to RAM, so a lookup at its address returns
the copy -- until the RAM there changes. The copy's destination is fingerprinted when it is
made and checked once a frame (every lookup under `GCN_TEXHASH_ALWAYS`); when it differs, the
game has loaded something else into that memory, and the copy is dropped so the texture is
decoded from RAM. Before this a copy outlived its memory: a texture loaded where an old copy's
buffer had been was drawn as that copy -- black, or a stale screen -- for as long as it was in
use, which every lookup prolonged.

### Texture packs

graphics.md, "Texture packs", has the options, the names and how a pack is made. For one run,
over the settings: `GCN_DUMP_TEXTURES=1`, `GCN_LOAD_TEXTURES=1` and
`GCN_PREFETCH_TEXTURES=1` (or `=0` to turn one off); they also start them in a frontend with
no options menu. `GCN_TEXPACK_AT=<frame>:<dump><load><prefetch>,...` sets all three as the
menu would at those frames of the front end, each a digit 0 or 1 (`700:010` turns loading on
at frame 700), so that a change can be tested from a replay. Each change is printed:
`[texpack] f700: dump 0, load 1, prefetch 0 (GCN_TEXPACK_AT)`.

`GCN_DDS_CHECK=1` (desktop GL) samples each block-compressed DDS replacement as the GPU
decodes it and compares it with the runtime's decoder: `[dds-check] 256x256 BC3: n of m
texels differ from the GL's decode, by at most d`, with each channel's count and the first
texel that differs. A few units of difference in BC1-BC3 are the GPU's rounding; BC7 should
match exactly (graphics.md, "Texture packs", "Loading").

stderr has, under `[texpack]`: how many textures and files the pack folder holds when it is
read; each pack file that cannot be read, with why, once (a DDS's PNG used instead where
there is one); each time the readers catch up, how many of the pack's textures have been
read in all (`custom textures read so far`), which counts the replacements a run found; a `_mipN` that is not half the
level above; and, while dumping, each time the writers catch up, how many textures and
files have been dumped and how long the writing took, all told. At a normal exit the dumps
still queued are waited for (up to 10 s) and the total printed. A run killed meanwhile
leaves no half-written file: each PNG is written under another name and renamed.

A replay stays exact with either on: the front end's texture cache is the host's, and
dropping and decoding it again changes no guest memory. Run a dump or a pack from a scratch
working folder, with its own `saves/` and `settings.ini`, like any test; the dump goes into
that folder's `textures/`. A dump is disc data: count it, never quote or commit it.

## Finding a draw or a function

- `GCN_DRAWLOG=<frame>` lists every draw in one frame with its index, its projection (type
  and the XF scales and offsets, since a frame may use several), its depth band and
  view-space box, and its textures by id and content hash (the hash is the same in every
  run; an EFB copy is starred); in stereo it also prints, per draw the eye makes, which
  layer the eye gave it (`[eyedraw]`: world, sky, the foreground or HUD bands, the HUD
  frame). `GCN_DRAW_SKIP=a-b` then drops a range of them, in the eyes too, to attribute a
  piece of the image to the draws that made it.
- `GCN_PIXEL=x,y[;x,y...]` (EFB pixels) with `GCN_DRAWLOG` reads each listed pixel back
  after every draw of that frame and prints it, colour and 24-bit depth, whenever it
  changed, with the draw's index: which draws touch a pixel and what each leaves there,
  from one frame. This is what found a shadow pass darkening a whole terrain -- the draw
  that blackened the ground was six indices long, and every probe before it had been read
  through later draws that painted over it. With MSAA on the probe reads the resolve
  (graphics.md, "MSAA"): the colour averaged, the depth the nearest sample, which inside a
  surface is a little nearer than the pixel-centre depth MSAA off gives (by 0x8 to 0x14C of
  the 24 bits, measured at four points of a frame), the colours the same. GL ES reads no
  depth back through `glReadPixels`, so there it prints the colour only.
- `GCN_COPYDUMP=<dir>` with `GCN_DRAWLOG` writes every texture copy made in that frame
  as it was produced, twice: its colour, and its alpha as grey (`copy_<frame>_<n>_tex<id>`).
  `GCN_COPYDUMP_SIZE=WxH` writes every copy of that size instead, in whatever frame: a
  render to texture done once, at a moment that differs from run to run, is caught
  without knowing the frame.
- `GCN_DRAWLOG_COPY=WxH` logs, like `GCN_DRAWLOG`, every batch holding a copy of that
  size, and `GCN_PIXEL` probes it too. Both forms of the log list the copies between the
  draws (`[copy] after draw n`, with the copy's texture id and format, and `depth` for a
  copy of depth), give each draw's
  whole projection (the last two figures are the z scale and offset), mark a draw made
  with clipping off `noclip`, and print the q of the first texture coordinate.
- `GCN_COPYLOG=1` also says how many draw commands the batch holds since its last copy
  and the front end's running draw count (`draws=`, `seq=`): a copy with nothing drawn
  before it, or a count that does not move between copies, means the draws never
  reached the parser. It also prints each copy written back to RAM
  (`gx::set_copy_writeback`) as the guest thread lands it, or drops it because the game no
  longer wants it, with how many of its bytes are not zero.
- The draw log's verbose form (`GCN_DRAWLOG_VERBOSE=1`) also prints the pixel format and
  each bound map's mode register (wrap, filters, LOD bias) and image format; for an EFB
  copy, the format it was copied in and whether it is read through a palette
  (`fmt7=8(copy 10 pal4)`: a 4-bit intensity copy bound as CI4).
- `GCN_LIGHTLOG=<min verts>` prints, once per distinct lighting setup (channel controls,
  materials, ambients, light colours and attenuations; a light's position and direction
  move every frame and are not part of it), the channel and light registers of a draw of
  at least that many vertices, with the raw colours of its first vertices, how many
  distinct alphas they carry, the colour layouts and -- live, so only under
  `GCN_XF_SYNC=1` -- the colour arrays. A draw here is a front-end draw, before the batcher
  merges runs of them: a terrain of thousands of six-vertex tiles never reaches a
  threshold its merged draw-log entry would.

## Reading a TEV program

Each of these regenerates the fragment shaders (the cache keys programs by their source,
so the variants never mix with the real ones).

- `GCN_TEV_STOP=<n>` ends every program after stage n and writes out what
  `GCN_TEV_REG` selects: 0-3 the TEV registers (prev, c0, c1, c2), 4 the texel the stage
  sampled, 5 its rasterised colour, 6 its konstant, 7 and 8 the two vertex colours as the
  fragment sees them; `GCN_TEV_ALPHA=1` shows the alpha as grey. The value is written
  opaque, so a blended draw covers whatever was under it. `GCN_TEV_STOP_STAGES=<n>`
  confines the stop to programs of exactly n stages, so a later draw of as many stages
  or more does not paint its own probe over the one wanted.
- `GCN_SHOW=prev|c0|c1|c2|konst|col0|col1|stages` (with `GCN_SHOW_ALPHA=1`) replaces the
  final colour without changing control flow -- every stage, the alpha test and fog
  still run -- so it cannot perturb what it measures. `stages` paints the program's stage
  count as a grey level, n/16, which says which program drew each pixel.
  `GCN_SHOW_STAGES=<n>` confines it to programs of exactly n stages;
  `GCN_SHOW_MIN_STAGES=<n>` leaves programs of fewer stages alone, which keeps a
  one-stage full-screen blit from painting its own value over everything.
  `GCN_SHOW_SPLIT=<x>` shows the value only right of EFB column x (in the target's own
  pixels: 640 is the middle at `--scale=2`), so the probe and the normal image are read
  off one frame. Since GCN_SHOW writes an opaque colour too, a blended draw that touches a
  pixel last covers it; `GCN_PIXEL` is the tool when that is the question.
- `GCN_TEX_WHITE=1` makes every texture sample opaque white, leaving a draw's colour to
  its channels and konstants; `GCN_RAS_WHITE=1` does the same to the rasterised colour.
- `GCN_DUMP_SHADERS=1` prints every program's source as it is compiled, which at start-up
  is all of the cache: the one wanted is found by its stage count and the maps it samples.
- The frame a run presents at a given count is not the same moment in every run: under
  load, or flat out (`--fast`), the attract sequence drifts by hundreds of frames, and
  two runs reach "frame 10600" in different scenes. Probes that compare pixel values
  across runs are unsound; the split, the stop by stage count and `GCN_PIXEL` all exist
  so that one run answers the question.
  `GCN_DRAWLOG_VERBOSE=1` adds each draw's TEV setup (stage orders, colour and alpha
  combiners, konst selectors, the colour registers and konsts, alpha test, Z and blend
  modes), for a draw with indirect stages its indirect registers (`indmtx=` the three
  matrices, `indcs=` the coordinate scales, `iref=` the stages' maps and coordinates,
  `indcmd=` each TEV stage's indirect command) as the raw BP words, and its first vertices
  with colours and texture coordinates.
- `GCN_MTXLOG=<frame>` prints the position matrix and projection of every draw in that frame;
  `GCN_PNMLOG=a-b` lists the position matrices used over a window of frames.
- `GCN_WATCH=a,b,c` (with `GCN_MTXLOG` set) prints those guest addresses every frame;
  `GCN_PEEK=a,b` prints them in the crash dump.
- `GCN_RAM_DUMP_AT=<frame>,...` writes the guest RAM at the end of each of those submitted
  frames (the count `GCN_INPUT` keys on) to `GCN_RAM_DUMP_DIR` as `ram_<frame>.bin`, from
  the guest thread; for finding a game's variables by comparing its memory over a scripted
  run. The log line names the presented frame it was taken at too, the number the frame
  dumps carry, so a dump can be matched to what was on screen. The dump is physical RAM: a
  game that maps memory through its page tables has its paged variables wherever their
  pages happen to be, and its page table (in the dump too) says which virtual page each is.
- `GCN_TOKLOG=1` prints every PE token as it is signalled, and every draw-done (finish)
  as it is raised and acknowledged, with a note when one is raised while the last is
  still pending.
- `GCN_COPYLOG=1` logs EFB copies; `GCN_GXSTATS=1` prints per-frame GX counts.
- `--sample` reports once a second which guest functions each guest thread is in, by
  walking the guest's own stack; names come from the game's `symbols.txt`.
- Build with `-DGCN_TRACE_CALLS=ON` to keep a real guest call stack, printed by the crash
  dump (`GCN_TRACE_DEPTH` sets how many frames). Compiling with `-DGCN_WATCH` adds
  `GCN_COUNT=addr,...` (call counts per function, printed on interrupt),
  `GCN_WATCH_ADDR=<hex>` (report every change to that word; a page-mapped address is read
  with `vm_peek32` and is silent until the game maps it) and the store histogram below.
- `--log-all` enables every log category, including the DSP mailbox and DVD reads (off by
  default, since the game reads the disc every frame);
  `--log=exi,dsp` enables just those (`cpu os hw dvd gx vi si exi dsp ai thr`).
- Build with `-DGCN_GUEST_CHECKS=ON` to call the game project's consistency check (a
  function installed with `debug_set_guest_check`, which inspects the guest's own data
  structures and reports the first thing wrong) at every interrupt poll, after every
  runtime write into guest memory (DVD, ARAM and locked-cache DMA) and at every presented
  frame. The first failure prints what was wrong, where in the runtime it was noticed and
  the thread dump, then exits (`GCN_GUEST_CHECK_CONTINUE=1` to carry on instead). Since a
  replay is exact, the way to a heap corruption is: replay the run with the checks on,
  read the corrupted word's address off the report, replay again on a `-DGCN_WATCH` build
  with `GCN_WATCH_ADDR=<that>` and the store that did it is named. A check that fires
  right after a DMA names the runtime itself.
- `GCN_GUARD=<hex address>` watches one word at the same points without any build option:
  every interrupt poll, every presented frame, and after each of the runtime's own writes
  into RAM (DVD, ARAM and locked-cache DMA, EFB copy write-back, `dcbz`). Each change is
  printed with where it was noticed, and a runtime write that covers the word is named as
  it happens. A change noticed at a poll or a frame was the guest's own store, made since
  the last check; `GCN_RAM_DUMP` at the crash and the guest's stack (back chain at r1,
  saved LR at +4) take it from there.

## Shader builds and stalls

- `[stall]` lines: a frame the renderer took more than 50 ms over (the desktop frontend's
  `render_execute`, a headset's eyes) is reported with the programs started in it and the
  time that took, the first draws of a program and blend state, the draws left out, the
  states drawn with the universal shader (and how many of them because the program was not
  warmed for the draw state) and the programs left for the next start (graphics.md, "The
  universal shader" and "Warming programs"). `GCN_STALL_MS=N` reports frames over N ms
  instead. Counting them over a run with the cache file (`saves/shaders.bin`) moved aside is
  the measure of shader stutter; with `GCN_FRAMETIME=1` as well, a frame the renderer drew
  quickly but the guest waited long for (its `[ft]` interval) is a build the driver made at
  the swap rather than in the draw.
- `GCN_FIRST_DRAWS=1` times each program's first draw in each draw state, the GL finished
  before and after it (`[first-draw] program N, state S: T ms`): what a GL that builds where
  a program is used spends there. It is how the draw state's fields were found.
- `GCN_UBERSHADER=0|1|force`: the options menu's Shader compilation for this run --
  Synchronous, Hybrid (the default) or Exclusive. Forced and normal runs give the same
  frames and RAM, which is how its exactness is checked; it is off while `GCN_TEV_STOP`,
  `GCN_SNAP`, `GCN_SHOW` or `GCN_FLAT` is set, since it does not follow them. The menu's
  other choice, Compile shaders at start, is `graphics.compile_shaders_at_start` in
  settings.ini.
- `GCN_SHADER_THREAD=1` builds programs on the shader thread, in a second context, even
  where the GL has `KHR_parallel_shader_compile`. `GCN_SHADER_DEFER=1` leaves every program
  the cache lacks for the next start, drawing it with the universal shader meanwhile; `=0`
  never does, even on a GL whose completion query is seen to build the program.
  `GCN_ASYNC_SHADERS=0` builds every program in its frame again.
- `GCN_SHADER_NONCE=1` puts a comment unique to the run into every fragment shader, so
  the driver's own shader cache holds none of them: the run compiles as a first run after
  an install or a driver update does. Do not delete the driver's cache for this: it is the
  player's. A copy of the exe under another name starts with a cold driver cache on AMD's
  driver too; a rebuild of the same exe in place does not. With the cache file aside as well, that is a cold
  start; with the cache file only aside, the driver's cache usually makes each build a few
  milliseconds.
- `GCN_GPUTIME=1` (desktop) times each frame's rendering on the GPU with a timer query and
  prints the average every two seconds (`[gpu] N frames, X ms a frame`); for a GPU cost the
  frame rate does not show, when the guest thread sets the pace. It measures from when the
  GPU reaches the start of the frame, so anything that makes the driver send the frame's
  first commands early counts the CPU's time after that as the GPU's. A fence at the start
  of the frame did that on AMD's driver and read 2.4 ms for 1.35 (graphics.md, "The
  renderer's GL calls").
- `GCN_FRAMETIME=1` also prints each program as it is built in its frame or comes back
  from the background, with the time it took.
- `GCN_MSAA=<1|2|4|8>` gives the EFB that many samples for the run, over the options menu's
  MSAA (which it shows, greyed); 1 is off, and more than the GL allows is capped
  (graphics.md, "MSAA"). `GCN_MSAA_AT=<frame>:<samples>` changes it before that presented
  frame, the way the menu does in the middle of a run, so that a change can be tested from a
  replay: a route's frames after a change at frame 600 were identical to a run at the new
  setting from the start, either way. stderr says `[gl] EFB: MSAA 4x` (or `no MSAA`) at each
  change, and in the middle of a run how long warming the universal shader for the new count
  took. MSAA is not input: a replay gives the same RAM with any setting (checked on three
  routes with 4x), and frames that differ only along edges: under half a percent of a
  frame's pixels by more than 32 levels.

## Finding a game's per-frame steps

A game that steps its simulation by per-frame constants runs at double speed when paced
at twice its native frame rate; running it at that rate for real means finding every step
and halving it. The mechanism is in three parts: a static candidate list that the game
project makes from the generated C (a store of a value computed from the old value at the
same address: `x += t`, `x *= k`, `x = x*k + b`, or an integer `x += 1`), two runs of a
`-DGCN_WATCH` build that narrow it, and the recompiler's `steps.txt`, which scales what is
left.

- `GCN_STORE_HIST=<from>-<to>` (debug build) counts how often each store site in the
  recompiled code ran between those two presented frames and prints the table when the
  window closes, one `[sthist] <pc> <count> <streak>` line per site. A site that ran once
  per frame of the window is a per-frame step; one that ran two hundred times is in a loop
  over objects or vertices; one that did not run is not in this scene. The streak counts
  the frames it ran in that directly followed another frame it ran in, which tells a step
  that is only active for part of the window (a countdown runs on consecutive frames) from
  one that fires on events.
- `GCN_STORE_HIST_PCS=<file>` (hex addresses, one per line) adds, for every address one of
  those sites wrote, who else wrote it: `[stwr] <addr> <pc>:<count> ...`. That tells a
  value carried from frame to frame (its only writers are steps) from a temporary that
  something assigns afresh each frame before a step adds to it, which must not be scaled.
- `GCN_READERS=<file>` (hex guest addresses or `lo-hi` ranges, one per line) is the
  readers' side: within the same window, which code loads those addresses, printed as
  `[readers] <addr> <pc>:<count> ...`. It answers where a value whose unit the frame rate
  changes (a speed the game measures as this frame's position minus the last one's) is
  consumed, which no static search tells apart from the other structures with a float at
  the same offset.
- `steps.txt` in the game's tables lists, per instruction address, which operand (`A`, `B`
  or `C`) carries the value from the previous frame. The recompiler emits that instruction
  through `runtime/step.cpp` (`ppc.translate_step`): `x += t` becomes `x += s*t`, `x *= k`
  becomes `x *= k^s`, `x = x*k + b` keeps its fixed point and approaches it at `k^s`, and an
  integer increment is taken on every `1/s`-th frame. The game sets `s` with
  `step_set_scale` (0.5 at twice the native rate) and calls `step_frame()` once a game
  frame. A patch in `patches.txt` at the same address wins.
- A third column gives the power of `s` a site takes, 1 when absent. A game that
  integrates a body by Verlet (`x += (x - x_prev) + F`, the displacement carried whole and
  the force acting over the square of the step) is not a rate: the force's additions are
  listed with power 2 and the position step is left alone, and the speed the game then
  derives (`x - x_prev`, in units of the step) is stored with the letter `R` and power -1,
  which scales the whole result back to the game's units for everything that reads it. The
  letter `P` on an add or subtract raises operand B to the power instead of scaling it,
  for the `1 - k` that sits beside a `k * x` when a damping is split into the part kept
  and the part lost. Those sites are read out of the code, not found by the histogram,
  and the game project keeps them in a table of their own that its emitter copies in.
- `GCN_STEP_SKIP=<file>` leaves the listed sites (hex addresses or `lo-hi` ranges) unscaled
  and `GCN_STEP_ONLY=<file>` scales only those: how a site that breaks the game is bisected
  out of a list of hundreds without a rebuild.
- `step_set_site_scaled(pc, false)` (runtime.h) leaves one site unscaled from the game's own
  code: a switch that brings back how a step behaved at one step a frame, for a player who
  wants the game as it was at high frame rates. Such a switch changes the game, so it is a
  logged one (see "Input logging and replay").
- `GCN_STEP_POW=<file>` (lines of `<hex address> <power>`) gives the listed sites that power
  instead of the table's, for trying a reading of a site -- a force as a rate, a difference
  converted or not -- against a run at the native rate before it goes into the table.
- A body the game integrates in N passes a frame, each pass a complete step of a fixed
  size (its forces, dampings and constraint corrections all inside the pass), is not
  served by scaling the sites in the pass: that runs N passes of size s per paced frame,
  N/s a game frame, and the dampings and corrections act too often, so the body is
  stiffer and more damped than the game's. It runs as the game's own with N*s passes
  of the original size per paced frame: the game patches the count and brackets the
  loop with `step_override(1)` and `step_override(NAN)`, under which every site returns
  the scale 1. Only what runs once a paced frame outside the loop (a control law, a
  measurement over the frame) keeps the table's scaling. A writer watch on one
  accumulator over a frame (`GCN_WATCH_ADDR`) shows the passes directly: the same
  sequence of stores N times between two frame marks.
- `GCN_STEP_SEEN=1` prints each listed site the first time it runs (`[step] site <pc> first
  runs at frame <n>, scaled`) and again the first time it runs while an override is in
  force (`under an override`). A site that shows up under the override is inside such a
  loop: once the loop runs its passes at their own size, the table's scaling no longer
  applies to it there, and an entry added for it before the loop was patched may have no
  work left to do.

What this cannot tell apart on its own is a counter from a cursor: an integer stepped by
four was a buffer offset whose halving faulted the GX flush, and one stepped by another
word was a sum that stalled the game, so the game project's list keeps integer steps to
those that count by one. The method and what it found are in the game project's notes.

### A sweep: the same scene at two refresh rates

The histogram finds steps one scene at a time, from a stretch the player has already
noticed. A sweep compares a whole scene run at the native rate with the same scene at k
times it, and lists every site that still counts frames:

- `GCN_STORE_RATE=<from>-<to>` (watch build) records, for every store site in the
  recompiled code, how often it changed the value at its address in that window of
  submitted frames and by how much: changes, the frames it changed in, how many of those
  directly followed another (the streak), the median and mean size of a change, the
  commonest change, and the last address it changed. Printed once the window closes, as
  `[strate]` lines, to stderr or to `GCN_STORE_RATE_OUT=<file>`. The old value comes from a
  shadow of main RAM taken when the window opens and kept up to date by every store, so a
  write the recompiled code does not make (DMA, an HLE'd copy) shows as one odd change at
  the next store there. Three kinds of store are counted apart and left out of the sizes:
  a word last written earlier in the same frame (`refills`: a buffer cleared or rebuilt each
  frame and then added to says nothing about frame-to-frame motion), a word that goes from
  one main-RAM address to another (`pointers`), and nothing outside main RAM. A change also
  counts as a read-modify-write when the same word was loaded within the last 256 accesses,
  which tells the step from what is computed from it.
- `GCN_STORE_RATE_VI=1` counts the window, and the per-frame figures, in VI retraces
  instead: a movie or a loading screen shown straight from the XFB submits no frames. (Mind
  the frame numbers of dumps too: during such a movie the presented count moves only when
  a new picture is shown, so a movie whose pictures are few looks short in dump numbers
  while lasting as long in time. Time it by the clock, a paced run and the dumps' file
  times, before calling it fast.)
- `tools/store_rate.py <native> <fast> [--steps=steps.txt] [--ram=<RAM dump>]` compares two
  tables whose windows cover the same game time (frames a-b and a*k-b*k). A site that
  changes k times as often per second with the same typical change counts frames (`FRAMES`;
  `FRAMES?` when it ran to its end inside both windows, a fade that finished, so it changed
  as often in both); one whose change is 1/k the size is scaled by the frame's time already
  (`time`). By default it lists read-modify-write sites that changed on consecutive frames
  and leaves out integers that change by 2^24 or more (addresses, handles, a random
  number's state). With `--ram` it adds the step to list in `steps.txt`: it follows the
  stored register back (through register copies, sign extensions and masks) to the add,
  subtract, multiply or multiply-add one of whose operands was loaded from the address the
  store writes, and prints that instruction and the operand's letter, or `?` when the code is
  not of that shape -- usually because the stored value was loaded from somewhere else: a
  copy, whose step, if any, is upstream. It prints every such instruction before the store,
  comma-separated: a value that rises by one amount and falls by another has an add on
  each branch into the one store, and all of them are steps. List them all. With only one
  listed, that branch is scaled and the other still counts frames, so the value's shape
  over a cycle changes, not only its speed: a sparkle's brightness that rose at the frame
  rate and fell at the scaled rate sat at full strength through most of its cycle, and
  the sparkle was drawn several times its size.
- A site that shows `time` in one scene and `FRAMES` in another is a shared routine some
  callers already hand the frame's time; it is not a step to list.
- The scene has to be the same at both rates. Pad polls come twice a field, so at k times
  the rate an input log's polls are k times as many: a log replayed at another rate has to
  have its poll numbers multiplied by k (and its clock jumps, which belong to the recorded
  run, dropped), or it runs out k times too early. A `GCN_INPUT` script scales by k as it is.
- Who reads a candidate's address (`GCN_READERS` with a `GCN_STORE_HIST` window) sorts out
  most of the rest: a count read only by its own increment changes nothing, and one read
  only by the game's copy and free routines is bookkeeping.
- `GCN_STORE_FREEZE=<file>` (store addresses, one per line), from frame
  `GCN_STORE_FREEZE_AT`, keeps each listed store's first value at every address it writes
  and undoes every later write, so frames dumped with and without it show what the site
  moves. Only between runs that are otherwise frame-exact: hidden runs under load were not
  always, and `GCN_ASYNC_SHADERS=0`, `GCN_VI_RUSH=0` and a quiet machine helped; a headless
  run is.
- `GCN_WATCH_ADDR` lines carry the submitted frame they happened in.
- `GCN_VI_SCALE_AT=<frame>:<multiple>` changes the refresh rate at that submitted frame, as
  the menu's slider does mid-run. A recording replayed at another rate from the start parts
  from it long before a rare moment (a launch pad, one boss's hit); played at its own rate
  to just before that moment and switched there, both rates start from the very same state.
  The input log's poll numbers after the switch have to be rescaled by the same factor, from
  the poll the switch falls on (pad polls follow the rate). Under the late-frame rush a run
  depends on host timing, so the two runs only start identical when both log per frame the
  same way (`GCN_MTXLOG` with `GCN_WATCH` made a watch build follow the release build's path).
- `GCN_STORE_VALUES=<file>` (store addresses or `lo-hi` ranges) with
  `GCN_STORE_VALUES_AT=<from>-<to>` (watch build) prints every value those stores write in
  the window, `[stval] <frame> <pc> <address> <value>`: for a value computed and consumed
  within one frame (an impulse a hit hands the physics), which no RAM dump catches. The
  printing slows the window, which under the late-frame rush moves events in it; keep the
  window short and check the event still happens in it.
- `GCN_VI_RUSH_AT=<frame>:<0|1>` turns the late-frame rush off (or on) at that submitted
  frame. Under the rush a run follows the host's speed, so anything that slows the host --
  a diagnostic's logging, a heavier build -- moves what happens next; off from a frame just
  before the moment being studied, everything after it runs on guest time alone: two runs,
  and a release and a watch build, were bit-identical there while they were not with it on.
- `GCN_WATCH_STACK=1` (watch build) adds the guest call stack, innermost first, to every
  `GCN_WATCH_ADDR` change: which caller of a shared helper made it, when several paths write
  the same value.
- `GCN_STACKS=<file>` (watch build; lines `<hex pc>` for a store site, `ea <hex address>`
  for every store to that address) prints each distinct guest call stack that reaches one,
  once: `[stacks] <frame> <pc> <address>: <stack, innermost first>`. `GCN_STACKS_FROM=<frame>`
  starts it at that submitted frame, and `GCN_STACKS_MAX` (default 200) caps how many are
  printed. With `ea CC008000`, the GX write pipe, it names the routines a frame draws
  from. A reader's site is given by a store in the same routine. Comparing the two sets of
  stacks shows which code runs in the drawing and which in the game's update: a game that
  copies its objects' state during the update and draws from the copies can only be shown
  something different by changing the state before the update makes its copies, not while
  it draws.
- `GCN_STEP_LISTS_FROM=<frame>` makes `GCN_STEP_SKIP` and `GCN_STEP_ONLY` act only from that
  submitted frame on: a route that the listed steps shape from the start (a jump's height
  decides where the player lands) reaches the moment as always, and only there are the
  lists tested -- whether a listed step is in some effect's path, say.
- A per-frame push that a game adds to a body's velocity while a contact lasts (a vent, a
  current, a conveyor) is a step like any other: six pushes at six times the rate. It shows
  as a velocity that rises by the same amount each frame at both rates while the contact
  lasts; `GCN_WATCH_ADDR` on that velocity names the store, a store histogram of the contact
  frames against the frames before names the code that runs only then.

A step listed in `steps.txt` is only exact at the native rate if the scale the game sets
there is exactly 1. A scale measured as a frame's length in ticks times the native rate
over the time base is not: a field is not a whole number of ticks, and a float step then
moves by 0.9999999 of itself, which shows in a replay's RAM within a few hundred frames.
Snap a measured scale that is within a hair of a whole number of fields to it.

## Motion telemetry

`runtime/telemetry.h`: a game publishes its vehicle's motion once a game frame, and
`--telemetry[=host:port]` on the desktop (or `GCN_TELEMETRY`, empty for the default) sends it
as SimRacingStudio's custom-game API packet to `127.0.0.1:33001`. `GCN_TELEMETRY_LOG=1`, or
`log 1` in `telemetry.txt`, prints what is sent twice a second, plus every ease to or from rest
and every crossfade.

The motion never steps where the game did not: a motion platform moves a person. The output
eases to and from rest and crossfades across anything the game marks
`Motion::discontinuity`. It is not limited in range or rate unless a `telemetry.txt` key
asks (`max_angle`, `angle_rate`, `yaw_rate`, `max_accel`, `accel_rate`; 0, the default, is
none): a platform has its own travel and speed, and the limits, which used to be on, only
made the motion tamer than the game's. The reasons are in `publish()`. A game still has to
mark its own discontinuities and must not difference across a pause: a frozen vehicle reads
as a dead stop. Noise the game sends arrives as noise; smoothing is the game's.

`yaw` is the angle the platform itself turns to, never the vehicle's heading: a platform
turns a couple of dozen degrees at most, so yaw is always relative, and the game decides
when there is any -- the nose against the way the vehicle is moving in a slide, a spin --
from what a driver feels through the seat. There used to be a `yaw_heading` flag that took
a heading and washed it out instead (`yaw_washout_s`). It turned the platform with every
corner, which was jarring, and game after game had to be moved off it onto the slip; it is
gone, so that a new game does not start from it.

Two things more are the game's to choose. `suspension` (each wheel's compression, with
`has_suspension`) is the road texture: the springs' movement about their running mean, on
heave, pitch (front against rear) and roll (left against right), so the bumps come through
as the wheels met them; it goes into the packet's suspension fields too. A game without
suspension to read gives `roughness` (0 to 1) instead, and gets bumps of random size ringing
in a damped spring over a finer grain, growing with speed. Without either a platform sits
dead still on a straight; with filtered noise alone it felt like noise, all one note. `rpm`, `max_rpm` and `gear` go to the packet for a shaker's engine
effect: SimRacingStudio plays a recorded engine (an FMOD car-engine event, by rpm) on the
shakers' sound card, so a step in the revs is a thump. The revs ease to rest with the motion,
winding down when a race ends or pauses and back up after, rather than cutting out. `telemetry::set_default` gives a key a game's own default, which `telemetry.txt` still
overrides: a vehicle's gains, or a faster `yaw_rate` for a spin.

The packet is version 102 of SRS's "api" format. Its layout comes from SRS's own listener,
which unpacks it with Python's `struct` format `3sI50s50s50sfffifffffffffffIIII` and no
byte-order prefix, so in Python's native alignment: 236 bytes, a pad byte after the `api` tag
and two after the three 50-byte strings. Field names, in order: tag, version, game, vehicle,
location, speed (km/h), rpm, max rpm, gear, pitch, roll, yaw, lateral velocity, lateral,
vertical and longitudinal acceleration, four suspension travels, four wheel terrains. A version
103 with longitudinal velocity, steering angle, fan powers and wind direction also exists. Its
field order is not known, so it is not sent. A listener that decodes with that same format string
is the way to test without moving a rig, given SRS holds 33001: send to another port.

## The command stream

When the GX parser derails -- a draw in a vertex format the game never set, or a partial
command it waits on forever (`FIFO parser waiting on a ...-byte partial command`) -- the
question is whether the bytes it was handed are the game's. `GCN_FEED_DUMP=<path>` writes
every byte handed to the parser, in order, with a `<path>.idx` of `offset address length`
per chunk, so the stream can be decoded offline and each offset mapped back to the FIFO
address it came from. `GCN_FIFO_DUMP=<path>` writes the GP FIFO's memory, base to end, in
the FIFO dump that the interrupt and fault handlers print. `GCN_RAM_DUMP=<path>` writes the
guest RAM when `call_indirect` finds no function at its target, for seeing what the code
there is and where it came from.

## Logs

Debug > Save logs (`[debug] save_logs` in settings.ini, off by default) writes everything
the runtime prints to `logs/<date>-<time>.txt` in the working folder, one file a launch. The
newest 20 are kept. It is meant for a player to send with a bug report from a machine the
developer doesn't have.
- `GCN_SAVE_LOGS=1` (or `0`) overrides the setting for one run.
- **When it starts:** with the setting on, right after the crash handlers are installed,
  before the disc is checked, so a failed start is logged too. Turned on in the menu, it
  starts at once. Turned off, it stops with the next launch, since the copy can't be undone
  in a running process.
- **How it works:** the platform points stdout and stderr at a pipe, and a thread copies what
  comes through to the console and to the file (`plat_tee_output`). So every message the
  runtime, a game's hooks and SDL print reaches the file as it is, with no logging call
  changed. Both streams are unbuffered from then on. `plat_exit_now` and an ordinary exit wait
  up to a second for the pipe to drain (`plat_tee_flush`), so a crash report printed just
  before the end isn't lost. On Windows the pipe's reading end is overlapped: on a
  synchronous handle the drain check would queue behind the copying thread's blocked read
  and never return, which a hidden run shows as a hang at exit.
- **The header:** the app and when it started, the game and disc ID, the host
  (`plat_host_info`: OS and version, CPU and threads, RAM on Windows), the graphics card,
  driver and OpenGL version, and settings.ini without the disc image's path. `[log] booting`
  names the image file without its folder.
- `[gpu] vendor / renderer / OpenGL version` is printed at every start, with or without a
  log.

The log can still name folders where another message prints a path, which the tooltip
says.

## Panics and faults

A game's `OSPanic` should be listed in its `hle.txt`: the replacement prints the message and
a guest backtrace and exits, instead of spinning in `PPCHalt` looking like a hang. The report
goes to stderr, to the crash record (first line only) and to `<save dir>/panic.txt`, which is
the one to read on a device after the fact. A host fault inside guest memory prints the
guest address and every thread's registers.

Any other crash prints a `CRASH:` line first.
- **On Windows** (the unhandled exception filter), the line has:
  - the exception's name and code;
  - the address of the faulting instruction, as module + offset (`<game>.exe+0x...` or,
    say, a graphics driver's DLL), which says whose code failed;
  - the thread;
  - for an access violation, whether it was a read, a write or an execution, and of what
    address.

  The backtrace then walks the faulting thread's own stack from its registers
  (`StackWalk64`), not the handler's, and names each frame's module too.
- **`abort()` and `std::terminate`** print their own `CRASH:` line and a backtrace, then end
  the process with exit code 3 themselves, rather than going on to Windows Error Reporting.
- **On Linux,** SIGSEGV, SIGBUS, SIGILL, SIGFPE and SIGABRT print the signal and its address.
- `GCN_CRASH_AT=<frame>` crashes on purpose at that presented frame (counted from the
  start, not the title bar's fps count, which resets every two seconds), with a write to
  address 0; `GCN_CRASH_AT=<frame>,abort` calls `abort()` instead. Use it to check the crash
  report and that it reaches the log.

`OSResetSystem` belongs in `hle.txt` too. Games return to their title by resetting the
console, after a death or a quit, and the runtime emulates no reboot. Left to the SDK, a
restart clears the exception and interrupt tables at 0x80003000 on its way to loading the
apploader, and the next interrupt calls a null handler (`call_indirect: no function at
00000000`, with an OS idle loop for its LR). The replacement prints `[reset] the game reset
the console (restart, code N)`, closes the input log and hands over to the frontend's reset
handler (`set_reset_handler`). The headset app starts its activity again in a new
process, and the harness and the benchmark exit 0. `GCN_RESET_AFTER=<seconds>` makes one
reset happen that far into guest time, for trying a frontend's restart without playing to
one.

The desktop restarts in its own process, in the same window (`set_restart_in_process`), for
a restart and a hot reset alike; a game that changes levels by restarting would otherwise
close and reopen the window every time. `guest_reset` does it on the guest thread that
called `OSResetSystem`:

- the GX front end finishes the commands it was handed, and the CP, the PE, the gather
  pipe and any pending EFB copy write-backs go back to power-on;
- RAM, ARAM and the locked cache are cleared (RAM is kept for a game that asks, below);
- every pending event is dropped, and the PI, VI, SI, EXI, AI, DSP (with the ucode it
  had booted), DI (with its audio stream), the MMU and the bound modules and RELs go back
  to how a new process finds them; the time base runs on, as it does on the console;
- the disc is booted again (`boot_disc`), every other guest thread is retired, a new boot
  thread starts at the entry point, and the old thread exits.

It prints `[reset] restarting in this process`. The window, the GL context and what the
renderer has cached, the audio device, the controllers and the memory card stay. The input
log ends at the reset: a replay starts from a cold boot, which the restarted game is not.
`GCN_RESTART=relaunch` runs a new process instead, as before; `GCN_RESTART=process` turns
the in-process restart on for a frontend that would relaunch. A replay still ends at a
reset.

## The options menu

F1 opens the desktop's options menu (`runtime/menu.cpp`, Dear ImGui 1.91.9, fetched at a
pinned release by the build); F1 or Esc closes it. While it is open the game reads a pad
with nothing pressed. It sets the window mode (windowed, borderless fullscreen, exclusive
fullscreen at the desktop's mode), the internal resolution (1x to 6x of 640x480, applied
between frames), V-Sync (adaptive where the driver has it), the aspect ratio (4:3; 16:9, 16:10 or
21:9 widescreen, `gx::set_widescreen`, graphics.md "Widescreen", which also makes a window
that shape; or the 4:3 frame stretched to the window, `gx::render_set_stretch`;
`GCN_ASPECT=16:9` and the like set it for one run without touching the file), an FPS counter, and the emulated
CPU's speed (1x, 1.5x, 2x, 3x, 4x or 8x: `clock_set_cpu_scale`, as `GCN_CPU_SCALE`, which
overrides the saved speed for that run). A game that waits for the next refresh when a
frame's work overruns one drops frames in heavy scenes on the console too; the faster CPU
keeps its full rate for longer. The clock's ticks per back-edge are fixed point, so a speed
past 2x (under one tick per edge) is as exact as any other. At 8x a frame's work takes a
small part of a field (a game whose heaviest walk needed 160% of one at 1x needed 14%), less
virtual time than the host takes to do it, so the clock catches up (below) about once a
frame: what is left to limit the frame rate is the host's own speed. Those catch-ups are not
dropped frames and the sound keeps its rate (`GCN_CLOCKLOG`). No speed raises a game above
the rate it paces itself to: that is the refresh rate, a slider on the menu's Emulation tab (60 Hz as
the console's 59.94, up to 360 Hz; Unlimited framerate takes it to 1000 Hz, which with late
frames shown at once lets every frame through as soon as it is done: `vi_set_rate_scale`, up to
20 times the console's, as `GCN_VI_SCALE=<multiple of 59.94 Hz>`,
which overrides the saved rate for that run). The VI then retraces that much more often. A
game that waits for the retrace and steps its simulation by the time a frame took runs at
up to that many frames a second at its own speed -- measured on one: a timed text box and
the intro movies lasted the same virtual time at 120 Hz as at 60 -- while a game that steps
by the frame runs that much faster (that needs a frame-rate unlock instead: "Finding a
game's per-frame steps"). The rate a host holds is set by its real time per frame: a frame
that misses its retrace waits for the next, so a rate a little past what the host manages
gives about half of it. On an eight-thread desktop running a game whose frames took 6.5-7 ms
of host time, 120 Hz held 120 and 144 Hz gave 80. "Show late frames at once" (the menu;
`vi_set_rush`, `GCN_VI_RUSH=1`) turns the refresh rate from a grid into a cap: a retrace
that comes while the guest is busy is one its frame missed, and the guest's next idle wait
gets a retrace at once instead of a field later. A game that waits for the retrace after
the one it missed otherwise shows a frame a little over a field long two fields after the
last; at 240 Hz a desktop gave 112-140 FPS depending on the CPU speed it ran at, and with
this 159-163 at any of them. Decided in virtual time, so replays keep it; a game that counts
retraces rather than reading the clock sees them come unevenly. It applies only to fields of
2.5 ms or more (400 Hz and below; vi.cpp, kRushMinField): at the 1000 Hz of Unlimited it
bought 5% and made a game's jumps come out half height in a replayed session of light
frames (about 1.4 ms of guest time each), which the same replay at 360 Hz, or at 1000 Hz
without it, did not. Scaling a per-frame counter in that game's jump (its steps.txt) made
some of those jumps full again but not all: frames of about a millisecond still shortened
one and lowered others by a tenth, so the limit stays. The step scale a game
derives from its frame time (rather than the refresh rate) keeps such a game's per-frame
steps right under it; integer steps accumulate the scale (step.cpp) so a varying one keeps
its sum. The SI polls the pads twice a field at
any rate, as the hardware does in step with the VI: polled at a fixed 120 Hz, a game running
faster read its pad twice between polls, the SDK reported a transfer error, the game took
that as nothing pressed, and a held button came and went (a pause menu toggled while Start
was held). Twice a field still left the odd read with no poll since the last -- one or two
in half a minute of play at 240 Hz and CPU 8x, frames coming faster than polls -- and a
press that met one registered twice (a menu opened and closed within four frames). So a
read of the status register that finds no new poll on an enabled channel now has one land
there and then (si.cpp): on the console a poll is never that far from a read, and it
follows the guest's own reads, so replays stay exact. The pacer sleeps to within 1.5 ms of
its moment and yields the rest, since a host sleep can wake a millisecond late, which a
60 Hz field absorbs and a 144 Hz one (6.9 ms) does not; before that 120 Hz held 118 and
144 Hz 70. A change made from the menu is not in
the input log, so a replay of that run drifts from the change on -- except a game's logged
switches (see "Input logging and replay"). A game
project adds switches of its own with `menu::add_toggle` (`game_options.h`, part of the core
runtime so a game's sources link in every target) from a static initializer; they are
listed in the menu's tab they name (Graphics unless they say Display or Emulation), and
`GCN_OPTIONS=<key>=<0|1>,...` sets them for one run without touching the file; the menu
is in tabs, and `GCN_MENU_TAB=<name>` opens it on one for `GCN_MENU_SHOT`. A switch that leaves draws out uses
`gx::render_set_draw_filter`, which is asked about every draw's pixel state in every view. Everything is saved to `settings.ini` in the working
directory, beside `controls.txt`, and applied at start; a resolution there replaces
`--scale`. `GCN_MENU_OPEN=1` starts with the menu open, and `GCN_MENU_SHOT=<file.png>`
writes the window, menu and all, 300 presented frames in, so the menu can be looked at
from a run with no one at the keyboard. `GCN_SETTINGS=<file>` reads and writes another
settings file for the run.

A game project can offer presets, sets of settings picked in one go
(`menu::add_preset(name, help, {{"section.key", "value"}, ...})`, game_options.h), each value
named as settings.ini names it: the runtime's own (`graphics.per_pixel_lighting`,
`emulation.refresh_rate`, ...) and the game's switches (`game.<key>`). The menu lists them
in a Preset row above the tabs and shows the one every value of which the settings match --
compared as settings.ini would spell both, so `4` and `4.0` are the same CPU speed, and no
resolution set is the one the frontend chose -- or Custom when they match none. Picking one
applies its values as their controls would and saves; a logged switch among them changes at
the next pad poll as from the menu. A game with no presets has no row.

A settings.ini older than a setting or a game switch lacks its line, and would otherwise
read as Custom once a preset names the new one. So the lines a file lacks (`kNewerKeys` in
`menu.cpp`, and every game switch, since a switch is always saved) all take their values
from the first preset that the file matches with them left out; with none, each keeps its
default (`load_newer_keys`). Adding a switch to a preset then turns it on for players
whose file was saved under that preset, and leaves it off for the rest. The values are
taken before the switches are applied, so a switch's own code sees the preset's value.
Before, the newer keys were looked up one at a time, each against the others' defaults, so
a file older than two of them matched no preset.

The first launch shows a screen in the window before the game starts (menu::first_boot):
the player picks their copy of the disc -- the system's file dialog (Windows' own;
zenity, kdialog or osascript elsewhere), a typed path, or a file dropped on the window --
which is checked as the start-up check does, by the disc ID the game project gives
gcn_add_game; it says that F1 opens the options menu; and it offers the game's presets and
Custom. Start (enabled once the disc is right) saves the disc's path as `image=` under
`[general]` in settings.ini, and a later start with no image on the command line uses it
before the build's own default. It shows when there is no settings file yet, or when no
usable disc is found and none was named; never in a replay, a `--hidden`, `--headless` or
`--vr` run or a recording. `GCN_FIRST_BOOT=1` shows it anyway, `=0` never.

The Graphics tab's Texture packs options (Dump textures, Load custom textures, Prefetch custom
textures; graphics.md, "Texture packs") take effect at once and show, below them, how many
textures have been dumped this session, how many the pack folder has and how many of those
are read.

The Debug tab holds Save input logs ("Input logging and replay" above), and a game's own
switches that name the Debug section (menu::add_toggle). Like the rest, it is saved in
settings.ini; it is in no preset.

### Controls

The menu's Controls tab maps the keyboard and the game controller to the GameCube pad
(`runtime/pad_bindings.*`): one binding per GameCube input for each, A, B, X, Y, Z, Start,
the D-pad, L and R (the trigger's click: a key or button bound to one presses it all the way,
analog value too), L and R analog (the trigger's travel), and the two sticks -- by their four
directions on the keyboard, by an axis each way on the controller. A binding is changed by
choosing it (click, Enter, or A on a controller) and pressing what it should be: a key for the
keyboard's, a button, a trigger or a stick pushed past half way for the controller's (a stick
axis asks to be pushed right or up, and the end it was pushed to becomes the GameCube's
positive end, so a stick can be turned round). Esc or five seconds cancels, Delete leaves it
unbound; F1 and Esc themselves cannot be bound. An axis counts only when it is pushed from
rest, so a trigger held as the capture began is not taken. Sliders set the controller's dead
zones (main stick, C-stick: a stick reads as centred until one of its axes passes it) and how
far a trigger bound to L or R is pulled before it clicks. Reset to defaults puts back the
frontend's original mapping, which is also what a player who never opens the tab has:
keyboard X/Z/C/S A/B/X/Y, D Z, Q/W L/R, Return Start, I/K/J/L the D-pad, the arrows the main
stick; controller A/X/B/Y as GameCube A/B/X/Y by position, RB Z, Start, the D-pad, the left
stick (dead zone 4000 of 32767), the right stick as the C-stick (1000), LT/RT as L/R (analog
past 1000, the click past 30000). A test against the old hard-coded mapping on an SDL virtual
controller gave the same pad state over 200,000 random states.

They are saved in settings.ini under `[controls]`, only what differs from the defaults
(`keyboard_<input>=<SDL scancode name>`, `controller_<input>=<SDL button>`, `<axis>+` or
`<axis>-` for half an axis, `<axis>` or `<axis> reversed` for a stick axis, `none`; dead zones
in percent; pad_bindings.h has the spelling), so a file without the section has the defaults
and a line that does not parse is reported and leaves its default. They are a player's
preference, not part of a preset, and `--vr` reads the controller through them too.
controls.txt (input_map.h) is applied on top as before.

A replay is not affected: the input log records the pad state the game polled, after the
bindings, so a log plays the same whatever they are (the farm replay gave identical RAM and
frames with every binding moved).

The menu itself is read from every controller as it is, not through the bindings (Dear
ImGui's gamepad navigation: the D-pad or left stick moves, A chooses, B backs out), so no
binding can leave it unusable; Back and Start together on any controller open and close it.
Navigation pauses during a capture and until the controller is let go after it, and buttons
held as the menu closes reach the game only once released, so the Start of Back+Start does
not pause the game.

If the game's controller is unplugged, another one plugged in takes over, and with none the
next to arrive does (`[input] controller removed: <name>`, then `[input] controller: <name>`).
Until 2026-11-23 the closed controller was kept, so one plugged back in was not opened again
(read from the code; the new path has not been tried with a pad unplugged).

The desktop reads the keyboard and controllers only while its window has focus, as games
do; the pad stays connected with nothing pressed. `GCN_BACKGROUND_INPUT=1` keeps them live
(a wheel or pedals that should not stop when another window is clicked). Scripted input
(`GCN_INPUT`) applies regardless, so a `--hidden` run still plays its script.

A restart leaves main RAM as it was on the console, and some games use that as a
handover. They copy their state somewhere the reboot does not load over, restart to come
back up on a clean heap (to start a new game, say), and read the state back. With a new
process each time, such a game finds nothing and comes back up at its title screen. A
game like that calls `set_restart_keeps_ram(true)` (`runtime.h`) from a static initializer
in its sources, or the run sets `GCN_RESTART_KEEPS_RAM=1`:

- On a restart (not a hot reset or shutdown) in the same process, RAM is simply not
  cleared. With a frontend that runs the game again in a new process, `guest_reset` writes
  main RAM to `<save dir>/restart_ram.bin`. It prints `[reset] main RAM kept for the
  restart`.
- Either way, it first sets the byte at 0x800030E2 in that RAM, as the SDK's own restart
  path (`__OSReboot`) does before loading the apploader. `OSGetResetCode` then reports
  `0x80000000`, a restart, which is how a game tells this boot from a cold one. The HLE
  replaces `OSResetSystem` before that path would have run.
- A game that sets a save region (`OSSetSaveRegion`) also tells the runtime where the SDK
  keeps that range: `set_restart_save_region(start_var, end_var)`, the two small-data
  variables `OSSetSaveRegion` stores into. The kept restart then copies the range to
  0x812FDFF0/0x812FDFEC and zeroes 0x817FFFF8-FF, as `__OSReboot` does. Without that,
  the next boot's `OSInit` clears the whole arena, the handed-over state with it, and
  the game reads zeros where its state should be.
- The next process puts that RAM back before loading the DOL over it, then deletes the
  file. It prints `[reset] restarted with main RAM as the game left it`.
- The file's header names the disc, so another game never loads it.
- `GCN_RESTART_RAM_SAVE=1` writes each in-process restart's RAM to
  `<save dir>/restart_ram_last.bin` as well. Copied to `restart_ram.bin`, it starts a later
  run at that restart: a level the game loads by restarting, without playing to it.
- It is off by default: a restart that starts empty is what every other game has been
  tested with.

## The guest heap

The SDK's OSAlloc keeps no record of who owns a cell, so when a game panics on a failed
`OSAllocFromHeap` the message is all there is. Two things fill that in, both in
`runtime/heap_trace.cpp`:

- Every panic report ends with the heaps walked out of guest memory: each heap's size, free
  total, number of free blocks and largest free block, and the allocated total -- which
  answers whether the heap was exhausted or fragmented. Any failed allocation prints the
  same, whether or not the game then panics.
- `GCN_HEAP=1` keeps a table of live cells keyed by the caller's return address and the one
  above it (games reach the allocator through thin wrappers), and prints it grouped by
  caller on any failed allocation or panic. `GCN_HEAP=<frames>` prints it every so many
  presented frames, to watch a trend before the crash.

Both need four one-line patches in the game's `patches.txt`, hooking `OSAllocFromHeap`'s
entry and both of its returns and `OSFreeToHeap`'s entry; the entry hook takes the address
of the SDK's `HeapArray` variable, which is where the report finds the heaps. Each line
keeps the instruction it replaces -- the first instruction of `OSAllocFromHeap` multiplies
r3 by 12 into r0, `OSFreeToHeap`'s copies the link register to r0, and the returns are plain
returns:

```
<OSAllocFromHeap>      heap_trace_alloc(c, <HeapArray var>); c->r[0] = (uint32_t)((int32_t)c->r[3] * 12);
<its NULL return>      heap_trace_alloc_result(c, 0); RET();
<its normal return>    heap_trace_alloc_result(c, 1); RET();
<OSFreeToHeap>         heap_trace_free(c); c->r[0] = c->lr;
```

`HeapArray` is the small-data word `OSAllocFromHeap` loads first, a word at an offset from `r13`, and
`r13` is set by `__start`. Without the hooks the panic report says the heaps were not traced.
