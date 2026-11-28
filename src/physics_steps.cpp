// Physics in steps of the console's length at a raised refresh rate.
//
// The game's physics runs N passes a frame (N a global, 4), each over 1/N of the frame's
// measured time: the loop in fn_80077940 (800779B8..800779D8) ticks the physics world,
// fn_80088DF0, once a pass. A tick finds the contacts and solves each island of touching
// bodies implicitly in the pass's length, so how a contact pushes bodies apart depends on
// that length through the whole solve, not through one term that could be rescaled
// (docs/dev/progress.md, "Route 1"). At 360 Hz a pass is 0.7 ms against the console's
// 4.2 ms, and a hit throws Shrek about twice as high.
//
// So above the console's rate the passes keep the console's length -- a field over N --
// and the loop runs as many of them as the frames' time has accumulated: two a frame at
// 120 Hz, one at 240, two every three frames at 360. The rest of each frame, and what
// the game does with the frame's time after the loop, are as before. The loop runs under
// step_override(1), so a site of recomp/steps.txt that a pass reaches takes its whole
// console step there: the pass count already brings it to the console's rate.
//
// At the native rate (and below it) the loop is the game's own, instruction for
// instruction. A switch in the menu, off by default: it is logged (it changes what the game
// does), and a log that does not name it replays at the default, so every log recorded
// before it replays as it was recorded. The Modern PC preset turns it on.
//
// Smooth physics motion (a second switch, used only with the first). With passes of their
// own length the bodies move on the frames a pass runs, at 240 Hz: at 360 Hz one frame in
// three shows them where they were. The game draws its objects from copies it makes during
// its update (every reader of a body's state runs under the update, none under the drawing,
// from GCN_STACKS), so the blend has to be in the bodies for the update after the loop. The
// integrator's entry (fn_80230BDC, the body in r3: position at +0xA0, velocity +0xAC,
// orientation quaternion +0xB8, turned when the word at +0x08 is set) records each body
// before its pass; after the loop every body the last pass moved is set to the blend of its
// last two passes, by the time not yet stepped over a pass -- so the frames show the bodies
// one pass behind, evenly; and before the next loop the exact state goes back, for the
// passes alone to work on. A body is written only while its memory holds exactly what was
// recorded or written there, so a body the game moved or freed in between is left as the
// game has it. The update between two loops sees the blended bodies: up to a pass (4.2 ms)
// behind.
#include "game_options.h"
#include "runtime.h"
#include "recomp.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_map>

namespace {

bool g_on = false;
// Seconds of the game's frame time not yet stepped. Kept at 0 while the passes are the game's
// own, so a switch turned on starts from a whole pass; the switch's apply leaves it alone, as
// the menu may apply a value that has not changed.
double g_acc;
double g_h = 1.0;      // the pass length this frame
uint32_t g_count;      // passes this frame; ~0u for the game's own count
bool g_overridden;

// The console's pass: its field, as the float the game measures it in, over N.
double console_pass(double n) {
    return (double)(float)((double)(float)(1.0 / 59.94) / n);
}

// Smooth physics motion.
bool g_smooth = false;
uint32_t g_pass;       // passes run so far, numbering them
uint32_t g_iter;       // the loop's bound read this frame so far
struct Body {
    float pre[7];      // position, quaternion: before its last pass
    float prev[7], cur[7], wrote[7];
    uint32_t pass;     // the pass that last moved it
    bool rot;          // the physics turns it (else its orientation is the game's)
    bool wrote_pos, wrote_quat;
};
std::unordered_map<uint32_t, Body> g_bodies;
constexpr uint32_t kPos = 0xA0, kQuat = 0xB8, kRotFlag = 0x08;

bool in_ram(uint32_t a) { return a >= 0x80000000u && a + 0x100 < 0x81800000u; }
// Words [from, to) of a body's state: 0-2 its position, 3-6 its quaternion.
void read_words(uint32_t b, float* v, int from, int to) {
    for (int i = from; i < to; i++) {
        uint32_t w = LD32(b + (i < 3 ? kPos + 4 * i : kQuat + 4 * (i - 3)));
        memcpy(&v[i], &w, 4);
    }
}
void write_words(uint32_t b, const float* v, int from, int to) {
    for (int i = from; i < to; i++) {
        uint32_t w;
        memcpy(&w, &v[i], 4);
        ST32(b + (i < 3 ? kPos + 4 * i : kQuat + 4 * (i - 3)), w);
    }
}
bool holds(uint32_t b, const float* v, int from, int to) {
    float now[7];
    read_words(b, now, from, to);
    return memcmp(now + from, v + from, sizeof(float) * (to - from)) == 0;
}
// Every blended body back to its exact state. A position the game has written since is the
// game's, and the body is dropped; an orientation the game has set is left as it set it.
void restore_all() {
    for (auto it = g_bodies.begin(); it != g_bodies.end();) {
        const uint32_t b = it->first;
        Body& r = it->second;
        if (r.wrote_quat) {
            r.wrote_quat = false;
            if (holds(b, r.wrote, 3, 7)) write_words(b, r.cur, 3, 7);
            else read_words(b, r.cur, 3, 7);
        }
        if (r.wrote_pos) {
            r.wrote_pos = false;
            if (!holds(b, r.wrote, 0, 3)) { it = g_bodies.erase(it); continue; }
            write_words(b, r.cur, 0, 3);
        }
        ++it;
    }
}
void blend(double alpha) {
    for (auto it = g_bodies.begin(); it != g_bodies.end();) {
        const uint32_t b = it->first;
        Body& r = it->second;
        if (r.pass != g_pass || !holds(b, r.cur, 0, 3)) { it = g_bodies.erase(it); continue; }
        if (memcmp(r.prev, r.cur, sizeof(float) * 3) != 0) {
            for (int i = 0; i < 3; i++) r.wrote[i] = (float)(r.prev[i] + (r.cur[i] - (double)r.prev[i]) * alpha);
            write_words(b, r.wrote, 0, 3);
            r.wrote_pos = true;
        }
        if (r.rot && holds(b, r.cur, 3, 7) && memcmp(r.prev + 3, r.cur + 3, sizeof(float) * 4) != 0) {
            // The shorter way round, normalised.
            double d = 0, q[4], n = 0;
            for (int i = 0; i < 4; i++) d += (double)r.prev[3 + i] * r.cur[3 + i];
            const double sgn = d < 0 ? -1.0 : 1.0;
            for (int i = 0; i < 4; i++) {
                q[i] = r.prev[3 + i] + (sgn * r.cur[3 + i] - r.prev[3 + i]) * alpha;
                n += q[i] * q[i];
            }
            if (n > 0) {
                for (int i = 0; i < 4; i++) r.wrote[3 + i] = (float)(q[i] / std::sqrt(n));
                write_words(b, r.wrote, 3, 7);
                r.wrote_quat = true;
            }
        }
        ++it;
    }
}

struct Options {
    Options() {
        menu::add_toggle("physics_steps", "Physics at 60 FPS steps",
                         "On: above 60 FPS the physics keeps its 60 FPS step and runs it\n"
                         "as often as time allows (240 times a second), so collisions, hits and launches\n"
                         "push as hard as at 60 FPS. Objects moved by the physics then update 240 times a\n"
                         "second.\n"
                         "Off: the physics takes four steps every frame, as the game has it. Above 60 FPS\n"
                         "each step is shorter and hits throw harder. At 60 FPS the two are the same.\n"
                         "Recorded in the input log, so a replay plays the same either way.",
                         false, [](bool on) { g_on = on; }, "Emulation", true);
        menu::add_toggle("physics_smoothing", "Smooth physics motion",
                         "With Physics at 60 FPS steps on, above 60 FPS: what the physics moves is shown\n"
                         "blended between its 60 FPS steps, so it moves on every frame. It is then shown a\n"
                         "60 FPS step (4 ms) behind, and the game's own code sees it there too between steps.\n"
                         "Off: it moves only on the frames a step runs.\n"
                         "Recorded in the input log, so a replay plays the same either way.",
                         false, [](bool on) { g_smooth = on; }, "Emulation", true);
    }
} g_options;

}  // namespace

// Whether bodies are blended between passes now: the game's code sees them up to a pass
// behind (src/framerate.cpp, air_check).
extern "C" bool phys_smoothing_active() { return g_on && g_smooth && vi_rate_scale() > 1.0; }

// At 800779A4, in place of the pass length's divide (the frame's time in f30, N as a
// float in f0, the length to f31).
extern "C" void phys_steps_begin(CPU* c) {
    const double dt = c->f[30].d, n = c->f[0].d;
    // The passes work on the bodies' exact state.
    if (!g_bodies.empty()) restore_all();
    g_iter = 0;
    if (!g_on || !(vi_rate_scale() > 1.0) || !(n >= 1.0 && n <= 64.0) || !(dt > 0.0)) {
        const double h = (double)(float)(dt / n);
        c->f[31].d = h;
        c->ps1[31] = h;
        g_count = ~0u;
        g_acc = 0;
        g_bodies.clear();
        return;
    }
    const double h = console_pass(n);
    g_acc += dt;
    // A hair under a whole pass counts as one: the frames' times are floats, and six of a
    // sixth of a field may sum a few ulps short of it.
    double k = std::floor(g_acc / h + 1e-4);
    // Never more than a few console frames' worth at once: what is left over after a long
    // stall is dropped, as the game's own clamp on the frame's time does.
    const double most = 4.0 * n;
    if (k > most) { k = most; g_acc = 0; }
    else g_acc = std::max(0.0, g_acc - k * h);
    c->f[31].d = h;
    c->ps1[31] = h;
    g_h = h;
    g_count = (uint32_t)k;
    step_override(1.0);
    g_overridden = true;
}

// At 800779BC, the loop's bound (the game's N, read from its global).
extern "C" uint32_t phys_steps_count(uint32_t n) {
    if (g_count == ~0u) return n;
    // Read before each pass and once more at the end: a pass about to run gets its number.
    if (g_iter++ < g_count) g_pass++;
    return g_count;
}

// At 80230BF4, in the integrator, with the body in r3 (and in place of its copy to r30).
extern "C" void phys_steps_integrate(CPU* c) {
    const uint32_t b = c->r[3];
    c->r[30] = b;
    if (!g_smooth || !g_overridden || !in_ram(b)) return;
    Body& r = g_bodies[b];
    read_words(b, r.pre, 0, 7);
    r.pass = g_pass;
    r.rot = LD32(b + kRotFlag) != 0;
}

// At 800779DC, after the loop, whichever way it ended.
extern "C" void phys_steps_end(void) {
    if (!g_overridden) return;
    step_override(NAN);
    g_overridden = false;
    if (!g_smooth) { g_bodies.clear(); return; }
    // The bodies the last pass moved: the state before it and after it. A frame without a
    // pass keeps the last ones, and the blend goes on from there.
    if (g_count > 0)
        for (auto& kv : g_bodies)
            if (kv.second.pass == g_pass) {
                memcpy(kv.second.prev, kv.second.pre, sizeof(kv.second.pre));
                read_words(kv.first, kv.second.cur, 0, 7);
            }
    blend(std::clamp(g_acc / g_h, 0.0, 1.0));
}
