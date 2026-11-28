// Frame rates above the console's (gcn-recomp: vi_set_rate_scale, the menu's Refresh rate,
// and vi_set_rush, which shows a late frame at once).
//
// The game times itself by the clock: its main loop (8000A738..8000A78C) measures the
// frame, clamps it and hands it to every system, and a timed text box and the intro movies
// last as long at 120 Hz as at 60. What does not are the steps it takes once a frame
// regardless of the time, listed in recomp/steps.txt and scaled by the step scale (gcn-recomp
// runtime/step.cpp). The scale is this frame's length against the console's field: at a
// steady 120 Hz one half, and with late frames shown at once whatever each frame took --
// never more than one step a frame, as on the console, where a frame that took two fields
// still took one step. It is measured in guest time, so a replay scales the same.
#include "runtime.h"
#include "gx/render.h"
#include "recomp.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace {

uint64_t g_last;
uint32_t g_frame_no;   // guest frames, for air_count below

void frame(uint32_t) {
    g_frame_no++;
    const uint64_t now = now_ticks();
    const double nominal = 1.0 / vi_rate_scale();
    double s = nominal;
    if (g_last && now > g_last) {
        // A field is not a whole number of ticks, so a frame of exactly one field measures
        // a hair off 1 / rate; snapped to it, a frame at the native rate scales by exactly
        // 1, and a float step there is bit for bit what it was unscaled.
        s = (double)(now - g_last) * 59.94 / (double)TB_FREQ;
        const double fields = std::round(s / nominal);
        if (fields >= 1.0 && std::fabs(s - fields * nominal) < 1e-3 * nominal) s = fields * nominal;
    }
    g_last = now;
    // Never less than a field: a frame that ends sooner (the world map hands over two in one
    // field at times) still took a whole step on the console, and at the native rate the
    // scale is then exactly 1.
    step_set_scale(std::clamp(s, std::max(nominal, 0.05), 1.0));
    step_frame();
}

struct FrameRate {
    FrameRate() { gx::set_guest_frame_hook(frame); }
} g_frame_rate;

}  // namespace

// A fixed substep the game runs at least once a frame (patches.txt). A loop that steps an
// effect in substeps of a constant length until it has covered the frame's time runs one
// whole substep in a frame shorter than it, so above the rate where the frame and the
// substep meet the effect runs faster than time: a 10 ms substep at 360 Hz ran 10 ms of the
// effect every 2.8 ms frame. Where the loop loads its substep, the length is scaled by the
// step scale, so the loop takes the 60 Hz frame's substeps in proportion: at 360 Hz two of a
// sixth the length each frame, as many a second of game time as at 60 Hz. At 60 Hz the
// scale is exactly 1 and the loop is the game's own.
extern "C" void fixed_substep(CPU* c, uint32_t pc, int fr, uint32_t ea) {
    const uint32_t w = LD32(ea);
    float h;
    memcpy(&h, &w, 4);
    const double v = (double)(float)(h * gcn_step_scale(pc, 1.0));
    c->f[fr].d = v;
    c->ps1[fr] = v;
}

// A per-frame step handed to a shared routine in a register (patches.txt): where the caller
// moves its step into the argument, the move takes the step scale with it, so a routine some
// callers hand an amount of time and others an amount per frame steps by time for all of
// them. At the scale 1 it is the plain move.
extern "C" void scaled_move(CPU* c, uint32_t pc, int fd, int fs) {
    const double s = gcn_step_scale(pc, 1.0);
    if (s == 1.0) { c->f[fd].u = c->f[fs].u; return; }
    c->f[fd].d = (double)(float)(c->f[fs].d * s);
}

// The bellyflop's gate in the jump, fall and wall-jump states (patches.txt). Each state counts its own
// updates (+8 of the state, steps.txt 80294EE0 and 80297870, scaled while Input buffering is
// on), and takes a newly pressed X only from a count past 1: not on the state's first
// update. At 60 Hz that refuses only an X seen with the takeoff (or before the fall's first
// frame, when the jump's own update has already had it), since the next frame comes 16.7 ms
// later. Scaled, the count reaches 2 only on the second frame a 60 Hz frame ends in, 6 to 11
// frames after the state began at 360 Hz, and a press is newly pressed for one frame only:
// an X in the first 17-31 ms after the takeoff, or after the jump turned into the fall at its
// top, did nothing at all. So the gate also counts the state's frames: where each count is
// stored, the frames its state has run are noted, and where the gate loads the count, a
// state past its first frame passes it. While the count's site is not scaled (60 Hz, or
// Input buffering off) the gate loads the count as it is.
namespace {
struct AirCount {
    uint32_t ea, frame, frames, value;
    double t60;   // the state's time since its first frame, in 60 Hz frames
};
AirCount g_air[3];   // the jump's, the fall's and the wall jump's (steps.txt 80296200)
AirCount& air_slot(uint32_t site) { return g_air[site == 0x80297870u ? 1 : site == 0x80296200u ? 2 : 0]; }
}  // namespace

// At the store of a state's count (site: its step's address): a count at another address,
// one not stored in the previous frame, or one lower than last time is a new state.
extern "C" void air_count(uint32_t site, uint32_t ea, uint32_t value) {
    AirCount& a = air_slot(site);
    if (a.ea != ea || value < a.value || (a.frame != g_frame_no && a.frame + 1 != g_frame_no)) {
        a.frames = 1;
        a.t60 = 0;
    } else if (a.frame + 1 == g_frame_no) {
        a.frames++;
        a.t60 += gcn_step_scale(site, 1.0);
    }
    a.ea = ea;
    a.frame = g_frame_no;
    a.value = value;
}

// At the gate's load of the count: past 1 once the state has run a second frame.
extern "C" uint32_t air_gate(uint32_t site, uint32_t ea) {
    const uint32_t v = LD32(ea);
    if (v > 1 || gcn_step_scale(site, 1.0) >= 1.0) return v;
    const AirCount& a = air_slot(site);
    return a.ea == ea && a.frame == g_frame_no && a.frames > 1 ? 2u : v;
}

// The ground checks of the jump and the wall jump (patches.txt): from a count past 1 (either of
// their two counts), each looks for a contact facing up, which ends it. The counts are scaled
// (Input buffering), so the checks come at least a 60 Hz frame after takeoff. With Smooth
// physics motion the game's own code sees the bodies blended up to a physics pass (a quarter
// of a 60 Hz frame) behind, and its contact queries with them: a jump taken off a frame or two
// after a landing still found the floor there at 360 Hz, and was cut to a short hop. So while
// smoothing is in force the checks also wait until a 60 Hz frame and a pass have passed since
// the state's first frame. Otherwise, and at 60 Hz, the count is as it is. `ea` is the
// address of the state's first count (+8), by which its frames are known; `v` the count the
// check compares.
extern "C" bool phys_smoothing_active();
extern "C" uint32_t air_check_value(uint32_t site, uint32_t ea, uint32_t v) {
    if ((int32_t)v <= 1 || gcn_step_scale(site, 1.0) >= 1.0 || !phys_smoothing_active()) return v;
    const AirCount& a = air_slot(site);
    return a.ea == ea && a.frame == g_frame_no && a.t60 < 1.25 - 1e-6 ? 1u : v;
}
extern "C" uint32_t air_check(uint32_t site, uint32_t ea) { return air_check_value(site, ea, LD32(ea)); }
