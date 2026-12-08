// Video Interface: retrace interrupts and framebuffer registers.
#include "../runtime.h"
#include <algorithm>
#include <atomic>

static uint16_t g_vi[0x80];
static uint64_t g_frame_start;
static constexpr uint64_t kFieldTicks = (uint64_t)(TB_FREQ / 59.94);
// A field's length at the current rate (vi_set_rate_scale).
static uint64_t g_field_ticks = kFieldTicks;
static double g_rate_scale = 1.0;
double input_setting(const char* key, double value);   // input_log.h
void vi_set_rate_scale(double n) {
    if (!(n >= 0.25 && n <= 20.0)) return;
    n = input_setting("vi_scale", n);
    g_rate_scale = n;
    g_field_ticks = (uint64_t)((double)kFieldTicks / n + 0.5);
}
double vi_rate_scale() { return g_rate_scale; }
std::atomic<uint32_t> g_vi_retrace_count{0};
std::atomic<uint32_t> g_vi_xfb_addr{0};

static void vi_update_irq() {
    bool any = false;
    for (int i = 0; i < 4; i++) {
        uint16_t hi = g_vi[(0x30 + 4 * i) >> 1];
        if ((hi & 0x8000) && (hi & 0x1000)) any = true;
    }
    pi_set_interrupt(INT_VI, any);
}

// Which field of an interlaced frame is being scanned out: 0 the first, 1 the second.
static int g_field;

static bool vi_progressive() { return (g_vi[0x02 >> 1] >> 2) & 1; }

// Late frames shown at once (vi_set_rush). A retrace that comes while the guest is busy is
// one its frame has missed; the game then waits for the one after, a whole field later, so
// a frame a little over a field long is shown two fields after the last -- at 240 Hz a
// 6.4 ms frame took 8.3, and the rate fell to whatever multiple of the field the frames
// happened to need. With rush on, the guest's next idle wait after a missed retrace gets
// a retrace at once (vi_rush_retrace, from idle_hint): a late frame is shown when it is
// done, a frame on time still waits for its retrace, and the refresh rate is a cap rather
// than a grid. Decided in virtual time, so a replay makes the same decisions. A game that
// paces itself by counting retraces rather than by the clock sees them come unevenly.
static bool g_vi_rush, g_vi_missed;
static uint64_t g_vi_gen;   // the retrace event that is current; an earlier one is dropped
bool cpu_in_idle();
static void vi_retrace();
static void schedule_retrace(uint64_t at) {
    const uint64_t gen = ++g_vi_gen;
    event_schedule(at, [gen] { if (gen == g_vi_gen) vi_retrace(); });
}
void vi_set_rush(bool on) {
    on = input_setting("rush", on ? 1.0 : 0.0) != 0;
    g_vi_rush = on;
    if (!on) g_vi_missed = false;
}
bool vi_rush() { return g_vi_rush; }
bool vi_rush_retrace() {
    if (!g_vi_missed) return false;
    g_vi_missed = false;
    schedule_retrace(now_ticks());
    return true;
}

// The rush applies only to a field at least this long (400 Hz and below). It can save no
// more than a field a frame, so at a rate in the hundreds it buys little -- 5% at 1000 Hz on
// a desktop -- and there it changed what a game did: at 1000 Hz, with frames of about 1.4 ms
// of guest time, a game's jump came out half its height whatever the button's hold, where
// the same replay at 360 Hz, or at 1000 Hz without the rush, jumped full height.
constexpr uint64_t kRushMinField = TB_FREQ / 400;

namespace gx { extern std::atomic<uint32_t> g_frames_submitted; }

// GCN_VI_SCALE_AT=<frame>:<multiple>: the refresh rate changed at that submitted frame, as
// the menu's slider does in the middle of a run. A route recorded at one rate is played to
// a moment and the next stretch run at another from the very same state, for comparing a
// game's behaviour at two rates where a replay at the other rate from the start would part
// from its recording before reaching it (diagnostics.md, "A sweep").
static void vi_scale_at() {
    static uint32_t at = 0;
    static double to = 0;
    static bool parsed = [] {
        const char* e = getenv("GCN_VI_SCALE_AT");
        return e && sscanf(e, "%u:%lf", &at, &to) == 2;
    }();
    // GCN_VI_RUSH_AT=<frame>:<0|1>: the late-frame rush turned off or on there. The rush
    // follows the host's speed, so a run under it repeats only as long as nothing changes
    // how fast the host goes; off from the switch on, what follows runs on guest time alone
    // and repeats exactly whatever the diagnostics around it cost.
    static uint32_t rush_at = 0;
    static int rush_to = -1;
    static bool rush_parsed = [] {
        const char* e = getenv("GCN_VI_RUSH_AT");
        return e && sscanf(e, "%u:%d", &rush_at, &rush_to) == 2;
    }();
    const uint32_t f = gx::g_frames_submitted.load(std::memory_order_relaxed);
    if (rush_parsed && rush_to >= 0 && f >= rush_at) {
        fprintf(stderr, "[vi] late-frame rush %s from frame %u\n", rush_to ? "on" : "off", rush_at);
        vi_set_rush(rush_to != 0);
        rush_to = -1;
    }
    if (!parsed || !to || f < at) return;
    fprintf(stderr, "[vi] refresh rate x%g from frame %u\n", to, at);
    vi_set_rate_scale(to);
    to = 0;
}

static void vi_retrace() {
    vi_scale_at();
    g_frame_start = now_ticks();
    // While the guest loads (clock_loading, cpu.cpp) the retrace keeps the console's rate and
    // is never rushed: a loading screen that counts retraces runs at the console's pace.
    const bool loading = clock_loading();
    g_vi_missed = g_vi_rush && !loading && g_field_ticks >= kRushMinField && !cpu_in_idle();
    g_field = vi_progressive() ? 0 : g_field ^ 1;
    g_vi_retrace_count++;
    uint32_t tfbl = ((uint32_t)g_vi[0x1C >> 1] << 16) | g_vi[0x1E >> 1];
    g_vi_xfb_addr = (tfbl & 0x10000000) ? ((tfbl & 0xFFFFFF) << 5) : (tfbl & 0xFFFFFF);
    // Raise display interrupts 0 and 1 if enabled.
    for (int i = 0; i < 2; i++) {
        uint16_t& hi = g_vi[(0x30 + 4 * i) >> 1];
        if (hi & 0x1000) hi |= 0x8000;
    }
    vi_update_irq();
    schedule_retrace(g_frame_start + (loading ? kFieldTicks : g_field_ticks));
}

void vi_init() {
    if (const char* e = getenv("GCN_VI_SCALE")) vi_set_rate_scale(atof(e));
    if (const char* e = getenv("GCN_VI_RUSH")) vi_set_rush(atoi(e) != 0);
    g_vi_missed = false;
    schedule_retrace(now_ticks() + g_field_ticks);
}

// Back to power-on, for a restart in this process (restart_in_process in hle_os.cpp). The
// retrace count goes on: it is the frontend's, not the guest's.
void vi_restart() {
    memset(g_vi, 0, sizeof(g_vi));
    g_frame_start = 0;
    g_field = 0;
    g_vi_xfb_addr = 0;
}

// The framebuffer the VI scans out: its address in RAM (as of the last retrace) and its
// width in pixels, PICCONF.WPL (reads per line, 16 pixels each). 0 before the game sets
// them.
uint32_t vi_xfb_addr() { return g_vi_xfb_addr.load(); }
uint32_t vi_xfb_width() { return ((g_vi[0x48 >> 1] >> 8) & 0x7F) * 16; }

// The lines the VI scans out: ACV per field, two fields unless progressive (DCR.NIN).
uint32_t vi_display_height() {
    uint32_t acv = (g_vi[0x00 >> 1] >> 4) & 0x3FF;
    return vi_progressive() ? acv : acv * 2;
}

// Where the beam is, as the VI counts it: (vertical << 16) | horizontal, both from 1. A
// line is two half-lines of HLW (HTR0) horizontal counts each, and a field is 525 half-lines
// (524 progressive). An interlaced frame counts its lines through both fields, 1..525, so
// the second field starts half way along line 263 -- where the SDK puts the display
// interrupt that marks it, and how VIGetNextField tells the fields apart. Counting each
// field from line 1 with the horizontal count fixed at 1 made every field the first, and
// a movie player that waits for the second to start never did.
static uint32_t beam_position() {
    uint32_t hlw = g_vi[0x06 >> 1] & 0x1FF;
    if (!hlw) hlw = 429;
    uint64_t per_field = (uint64_t)(vi_progressive() ? 524 : 525) * hlw;
    const uint64_t field = g_field_ticks;
    uint64_t t = std::min<uint64_t>(now_ticks() - g_frame_start, field - 1);
    uint64_t pos = g_field * per_field + t * per_field / field;
    return (uint32_t)((pos / (2 * hlw) + 1) << 16 | (pos % (2 * hlw) + 1));
}

uint16_t vi_read16(uint32_t off) {
    off &= 0xFF;
    switch (off) {
    case 0x2C: return (uint16_t)(beam_position() >> 16);  // DPV: vertical count, 1-based
    case 0x2E: return (uint16_t)beam_position();          // DPH: horizontal count, 1-based
    case 0x6E: return 0;  // DTV status: no component cable
    default: return g_vi[off >> 1];
    }
}

void vi_write16(uint32_t off, uint16_t v) {
    off &= 0xFF;
    if (getenv("GCN_VILOG") && off < 0x40 && g_vi[off >> 1] != v) fprintf(stderr, "[vi] reg %02X = %04X\n", off, v);
    g_vi[off >> 1] = v;
    if (off >= 0x30 && off < 0x40) vi_update_irq();
}
