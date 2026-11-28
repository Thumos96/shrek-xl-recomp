// Input logging and replay.
//
// A run leaves behind a record of every controller state the game polled, keyed by the
// poll's sequence number, so that the same route can be played again without a human at
// the controls -- "get me to the boss" rather than scripting a handful of presses. With
// the virtual clock (runtime.h) the guest's timeline is a function of its own execution,
// so the Nth poll of a replay is the same instant in the game as the Nth poll of the
// recording, and the replay is exact. The log also records the run's start time, which
// the replay feeds to the RTC, so even the calendar looks the same to the game.
//
// Version 1 logs (keyed by presented frame, recorded under the host clock) still load;
// they replay approximately, as they always did.
//
// A log is a directory:
//   inputs.txt       one line per change of pad state (see the file's own header)
//   memcard_a.raw    the memory card as it was when the run started, if there was one
// A replay restores that card to a scratch copy so that the run sees the same saves and
// the real card is untouched.
#pragma once
#include "hw/pad.h"
#include <cstdint>
#include <string>

// Start recording into `dir` (created). `memcard_path` is copied in as the snapshot when
// it exists. Returns false, and records nothing, if the directory cannot be made.
bool input_log_start(const std::string& dir, const std::string& memcard_path);

// Whether logs are written at all: the desktop's Debug > Save input logs (off by default),
// which the frontend reads before the start, with GCN_SAVE_INPUT_LOGS=0|1 overriding it. `parent`
// is where a log started at a restart goes when the run started none, and `memcard_path`
// the card it snapshots. Turned off while a log is being written, that log is ended there
// (input_log_end). Turned on, nothing starts until the next in-process restart that keeps
// RAM (input_log_restart) or the next launch: a log has to begin where its replay can,
// at a cold boot or a restart. A frontend that never calls this logs as it starts logs. It
// changes nothing the game does, so it is not a logged switch.
void input_log_configure(bool enabled, const std::string& parent, const std::string& memcard_path);
void input_log_set_enabled(bool enabled);
bool input_log_enabled();

// Load `dir` for replay. The card snapshot, if any, is copied to `dir`/memcard_replay.raw
// and `memcard_out` receives that path; the frontend points the EXI card at it before
// boot. Returns false if there is no inputs.txt.
bool input_replay_load(const std::string& dir, std::string& memcard_out);

// A restart in this process that keeps RAM, met while a replay is loaded (hle_os.cpp): if a
// log beside the one being replayed, later by name, began at a restart with the clock where
// it stands now (its `# restart` line), the replay goes on with it through the restart, as
// the recorded session did -- RAM, card and everything else as the replay has them, which is
// what the session had. A session's logs then replay as one, exactly, from its cold boot,
// where a replay of one level's log alone starts from its restart_ram.bin and parts from its
// recording within a few hundred frames. True when it found one.
bool input_replay_chain();

// Marks where the run ended: the log's last line is otherwise the last *change*, and a
// replay would hand control back to the live pad there, which can be well before the end.
// Called on a normal exit and from the crash and check handlers, so that a replay holds
// the last state up to the instant the run stopped.
void input_log_end();

// A restart in this process that keeps RAM (hle_os.cpp) ends the log and calls this: while
// logs are enabled, a new one is started beside the last one (or in input_log_configure's
// `parent` when the run started none), counted from zero as a new run's is, with the clock
// there recorded (# restart). Returns its directory, where the caller writes the RAM the
// restart begins with as restart_ram.bin, or "" when not logging. A game that loads its
// levels by restarting is otherwise logged only up to the first.
std::string input_log_restart();

// A line `# mark <poll> <frame>` in the log, for finding a moment in it later: F9 on the
// desktop.
void input_log_mark();

// The clock a replayed log started at a restart begins at; false for any other log.
bool input_replay_restart_point(uint64_t& count, uint64_t& ticks);

// Called by the SI layer each time the guest polls a pad, with the live state in `s`.
// While a replay is loaded and not yet past its end, overwrites `s` with the logged state
// for `chan` and returns true; past the end the live controller takes over again and this
// returns false. Either way the state the guest will see is recorded, when logging.
bool input_pad_poll(int chan, PadState& s);

// Whether a replay is in progress (loaded and not yet past its last poll).
bool input_replay_active();

// Poses the game's hooks read on the guest thread (vr::hand_pose and vr::eye_views in
// vr_game.h) are input too: a game that aims from a controller or culls to the viewer's
// head steers its simulation by them, and a replay without them parts from the recording
// as soon as they matter. Each read is counted per kind, in the order the guest makes
// them, and a change in what a read returned is logged against that count
// (`pose <kind> <read> <valid> <values...>`); a replay answers the Nth read of a kind
// with the state its log had at N, so a hook sees exactly what it saw. Only reads from
// the guest thread are logged: a frontend's own reads do not reach the game. A log
// without pose lines, or one that has run out, leaves the live poses in force.
// `valid` and the `n` floats are the live result on entry and the result to use on
// return; returns true when a replay supplied it.
bool input_pose(const char* kind, bool* valid, float* v, int n);

// Switches that change what the game does (menu::add_toggle with `logged`) are input too:
// a run made with one on parts from a replay made with it off at the first moment it
// matters. Each is recorded as `option <poll> <key> <0|1>`, from that pad poll on, and set
// by its toggle's `apply` on the guest thread at the start of that poll; a replay sets it
// at the same polls, and holds one its log does not name at the switch's default -- a log
// from before the switch existed replays as it was recorded, whatever settings.ini says.
//
// The value a logged switch starts the run with, which the caller applies before the guest
// starts: in a replay the log's (its record at poll 0), else `def`; otherwise `want`. It is
// recorded at poll 0.
bool input_option_start(const char* key, bool want, bool def);
// A change asked for while the game runs (the menu): applied and recorded at the next pad
// poll. False, and nothing changes, while a replay is setting the switches.
bool input_option_change(const char* key, bool value);
// Whether a replay is setting the logged switches (in progress, not yet past its end).
bool input_option_replayed();

// Settings that shape the guest's timeline without being the game's own: the refresh rate
// (vi_set_rate_scale), late frames shown at once (vi_set_rush) and the CPU speed
// (clock_set_cpu_scale). A replay made at other ones than its recording's parts from it,
// so each setter passes its value through here: it is recorded as `setting <poll> <key>
// <value>` when it changes (and every log starts with them as they stand), and while a
// replay is in progress the value returned is the recording's, put in force before the guest
// starts and at the polls the recording changed it. One the environment sets for the run
// (GCN_VI_SCALE, GCN_VI_SCALE_AT, GCN_VI_RUSH, GCN_VI_RUSH_AT, GCN_CPU_SCALE) is left as
// it says: that is how a log is replayed at another rate on purpose.
double input_setting(const char* key, double value);

// The clock's catch-up jumps (clock_pace in cpu.cpp): a jump of `edges` back-edges made
// when the guest's back-edge count was `at`. Recorded so that a replay makes the same
// jump at the same count, which keeps it exact: the guest then reads the same time base
// at every instruction. A log without any (recorded before version 3, or on a host that
// kept up) replays without any.
void input_log_jump(uint64_t at, uint64_t edges);
// The count the next recorded jump is due at, UINT64_MAX when none: the clock polls there.
uint64_t input_replay_next_jump_at();
// If a recorded jump is due at `count` (or was passed), takes it and returns its size.
uint64_t input_replay_take_jump(uint64_t count);
