// GCN_STORE_RATE=<from>-<to> (GCN_WATCH builds): for every store site in the recompiled
// code, how often it changed the value at its address between those two submitted frames
// and by how much, printed once the window has closed. Two runs of the same scene, one at
// the native refresh rate and one at a multiple of it, then tell a per-frame step from one
// the game scales by the frame's time: a site that changes its value as often per frame at
// both rates and by the same amount each time counts frames, so it runs that much faster
// at the higher rate; one whose change shrinks with the frame is already at its own speed.
// tools/store_rate.py compares the two tables. See docs/diagnostics.md, "Finding a game's
// per-frame steps".
//
// GCN_STORE_RATE_VI=1 counts the window, and every per-frame figure below, in VI retraces
// instead of submitted frames: a game that plays a movie or shows a loading screen
// straight from the XFB submits no frames meanwhile, and its steps there run once a
// retrace, if at all.
//
// The value a store replaced is read from a shadow of main RAM: a copy taken when the
// window opens and kept up to date by every store the recompiled code makes. A write the
// recompiled code does not make (DMA, an HLE'd copy) leaves the shadow stale, so the next
// store there reports that write's change too; sites like that are rare and show it by a
// change that is not repeatable. Stores outside main RAM (the hardware, the locked cache,
// page-mapped memory) are not counted.
//
// Only a change to a value carried over from an earlier frame counts: one whose word was
// last written in an earlier frame (or before the window). A buffer the game clears or
// fills afresh each frame and then adds to is rewritten in the same frame, so the additions
// say nothing about how the value moves from frame to frame; such stores are counted as
// `refills` and nothing else.
//
// A word that goes from one address in main RAM to another (a buffer swapped with its
// twin, a list's next element) is a pointer, not a quantity; those stores are counted as
// `pointers` and nothing else.
//
// A change is also marked as a read-modify-write when the same word was loaded shortly
// before (within the last 256 loads and stores): `x += step` is one, and so is a value
// the game advances with a call in between, while a value recomputed from something else
// each frame and stored is not. That separates the steps themselves from everything
// derived from them (a colour computed from a fader is not a step of its own).
#ifdef GCN_WATCH
#include "runtime.h"
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

double vi_rate_scale();
namespace gx { extern std::atomic<uint32_t> g_frames_submitted; }
extern std::atomic<uint32_t> g_vi_retrace_count;

namespace {
constexpr uint32_t kRamSize = 0x01800000u;  // main RAM, 24 MB
constexpr int kBuckets = 256;               // |change| in quarter octaves, 2^-32 .. 2^32

enum Kind : char { kNone = 0, kB = 'b', kH = 'h', kW = 'w', kF = 'f', kD = 'd', kP = 'p' };

struct Site {
    char kind = kNone;
    uint32_t runs = 0, run_frames = 0;
    uint32_t changes = 0, change_frames = 0, streak = 0, rmw = 0, refills = 0, pointers = 0;
    uint32_t ea = 0;  // the address of its last counted change
    uint32_t last_run = 0, last_change = 0;  // frame + 1
    double sum = 0;
    double mode = 0;  // the commonest change, by majority vote, and how often it came
    uint32_t mode_votes = 0, mode_n = 0;  // since it last took the lead
    uint32_t hist[kBuckets] = {};
};

struct State {
    uint32_t from = 0, to = 0;
    bool open = false, printed = false, by_vi = false;
    std::vector<uint8_t> shadow;
    std::vector<uint32_t> written;  // per word of RAM: the frame it was last stored to, + 1
    std::vector<Site*> sites;  // per code word
    // Recent loads: word address -> the access count when it was loaded.
    static constexpr uint32_t kRecent = 1u << 14;
    uint32_t recent_ea[kRecent] = {}, recent_at[kRecent] = {};
    uint32_t clock = 0;
};
State* g = [] {
    const char* e = getenv("GCN_STORE_RATE");
    if (!e) return (State*)nullptr;
    State* s = new State;
    s->from = (uint32_t)strtoul(e, nullptr, 10);
    const char* dash = strchr(e, '-');
    s->to = dash ? (uint32_t)strtoul(dash + 1, nullptr, 10) : 0xFFFFFFFFu;
    const char* vi = getenv("GCN_STORE_RATE_VI");
    s->by_vi = vi && *vi && *vi != '0';
    return s;
}();

bool ram_off(uint32_t ea, uint32_t size, uint32_t* off) {
    if ((ea >> 28) != 0x8 && (ea >> 28) != 0xC) return false;
    uint32_t o = ea & 0x0FFFFFFFu;
    if (o + size > kRamSize) return false;
    *off = o;
    return true;
}

uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

// What a store instruction writes: its kind (and so its size), or kNone for one this
// does not follow (multiple-word and string stores, byte-reversed ones, paired stores
// of a quantised type).
char decode(const CPU* c, uint32_t i) {
    uint32_t op = i >> 26;
    switch (op) {
    case 36: case 37: return kW;
    case 38: case 39: return kB;
    case 44: case 45: return kH;
    case 52: case 53: return kF;
    case 54: case 55: return kD;
    case 60: case 61: return (c->gqr[(i >> 12) & 7] & 7) == 0 ? kP : kNone;
    case 4: {
        uint32_t xo = (i >> 1) & 0x3F;
        if (xo == 7 || xo == 39) return (c->gqr[(i >> 7) & 7] & 7) == 0 ? kP : kNone;
        return kNone;
    }
    case 31:
        switch ((i >> 1) & 0x3FF) {
        case 151: case 183: case 150: case 983: return kW;
        case 215: case 247: return kB;
        case 407: case 439: return kH;
        case 663: case 695: return kF;
        case 727: case 759: return kD;
        }
        return kNone;
    }
    return kNone;
}

uint32_t size_of(char k) { return k == kB ? 1 : k == kH ? 2 : k == kD ? 8 : 4; }

// The change from old to new, in the stored value's own terms; false if there is none.
bool change(char k, const uint8_t* o, const uint8_t* n, double* d) {
    if (memcmp(o, n, size_of(k)) == 0) return false;
    switch (k) {
    case kB: *d = (double)(int8_t)(uint8_t)(n[0] - o[0]); return true;
    case kH: *d = (double)(int16_t)(uint16_t)(((n[0] << 8) | n[1]) - ((o[0] << 8) | o[1])); return true;
    case kW: *d = (double)(int32_t)(be32(n) - be32(o)); return true;
    case kF: case kP: {
        uint32_t a = be32(o), b = be32(n);
        float fa, fb;
        memcpy(&fa, &a, 4); memcpy(&fb, &b, 4);
        if (!std::isfinite(fa) || !std::isfinite(fb)) return false;
        *d = (double)fb - (double)fa;
        return true;
    }
    case kD: {
        uint64_t a = (uint64_t)be32(o) << 32 | be32(o + 4), b = (uint64_t)be32(n) << 32 | be32(n + 4);
        double da, db;
        memcpy(&da, &a, 8); memcpy(&db, &b, 8);
        if (!std::isfinite(da) || !std::isfinite(db)) return false;
        *d = db - da;
        return true;
    }
    }
    return false;
}

double bucket_value(int b) { return std::exp2((b - kBuckets / 2 + 0.5) / 4.0); }

void print() {
    FILE* out = stderr;
    const char* path = getenv("GCN_STORE_RATE_OUT");
    if (path && !(out = fopen(path, "w"))) {
        fprintf(stderr, "[strate] cannot write %s\n", path);
        out = stderr;
    }
    fprintf(out, "[strate] window %u-%u rate %.4f%s\n", g->from, g->to, vi_rate_scale(), g->by_vi ? " retraces" : "");
    fprintf(out, "[strate] # pc kind runs run_frames changes change_frames streak rmw median mean mode mode_n refills pointers ea\n");
    for (size_t i = 0; i < g->sites.size(); i++) {
        const Site* s = g->sites[i];
        if (!s || !(s->changes + s->pointers)) continue;
        uint32_t half = (s->changes + 1) / 2, acc = 0;
        int b = 0;
        for (; b < kBuckets - 1; b++)
            if ((acc += s->hist[b]) >= half) break;
        fprintf(out, "[strate] %08X %c %u %u %u %u %u %u %.6g %.6g %.6g %u %u %u %08X\n", (uint32_t)(g_recomp_code_base + i * 4),
                s->kind, s->runs, s->run_frames, s->changes, s->change_frames, s->streak, s->rmw, bucket_value(b),
                s->changes ? s->sum / s->changes : 0, s->mode, s->mode_n, s->refills, s->pointers, s->ea);
    }
    fprintf(out, "[strate] end\n");
    if (out != stderr) fclose(out);
}

// The frame the run is in, opening and closing the window; false outside it.
bool in_window(uint32_t* frame) {
    uint32_t f = (g->by_vi ? g_vi_retrace_count : gx::g_frames_submitted).load(std::memory_order_relaxed);
    if (f < g->from) return false;
    if (f >= g->to) {
        if (g->open && !g->printed) {
            g->printed = true;
            print();
        }
        return false;
    }
    if (!g->open) {
        g->open = true;
        g->shadow.assign(g_mem, g_mem + kRamSize);
        g->written.assign(kRamSize / 4, 0);
        g->sites.assign((g_recomp_code_end - g_recomp_code_base) / 4 + 1, nullptr);
    }
    *frame = f;
    return true;
}
}  // namespace

void store_rate_load(uint32_t ea) {
    if (!g) return;
    uint32_t f;
    if (!in_window(&f)) return;
    uint32_t w = ea & ~3u, slot = (w >> 2) & (State::kRecent - 1);
    g->recent_ea[slot] = w;
    g->recent_at[slot] = ++g->clock;
}

// GCN_STORE_FREEZE=<file> (hex store addresses, one per line), from submitted frame
// GCN_STORE_FREEZE_AT (0 if unset): each listed store's first write to an address from then
// on is kept there, every later one undone, so what the site drives holds still. Frames
// dumped with and without it show what that is, without reading the code.
namespace {
struct Freeze {
    std::vector<uint32_t> pcs;
    uint32_t from = 0;
    std::vector<std::pair<uint32_t, uint64_t>> kept;  // ea -> the bytes first stored there
};
Freeze* g_freeze = [] {
    const char* path = getenv("GCN_STORE_FREEZE");
    if (!path) return (Freeze*)nullptr;
    Freeze* z = new Freeze;
    if (FILE* f = fopen(path, "r")) {
        char line[64];
        while (fgets(line, sizeof(line), f))
            if (uint32_t pc = (uint32_t)strtoul(line, nullptr, 16)) z->pcs.push_back(pc);
        fclose(f);
    }
    if (const char* e = getenv("GCN_STORE_FREEZE_AT")) z->from = (uint32_t)strtoul(e, nullptr, 10);
    fprintf(stderr, "[freeze] %zu store sites from frame %u\n", z->pcs.size(), z->from);
    return z;
}();

void freeze_store(const CPU* c, uint32_t pc, uint32_t ea) {
    bool listed = false;
    for (uint32_t p : g_freeze->pcs) listed |= p == pc;
    if (!listed || gx::g_frames_submitted.load(std::memory_order_relaxed) < g_freeze->from) return;
    char k = decode(c, mem_r32(pc));
    uint32_t off;
    if (!k || !ram_off(ea, size_of(k), &off)) return;
    for (auto& kv : g_freeze->kept)
        if (kv.first == ea) {
            memcpy(g_mem + off, &kv.second, size_of(k));
            return;
        }
    uint64_t v = 0;
    memcpy(&v, g_mem + off, size_of(k));
    g_freeze->kept.push_back({ea, v});
}

// GCN_STORE_VALUES=<file> (hex store addresses, one per line or `lo-hi` ranges) with
// GCN_STORE_VALUES_AT=<from>-<to> (submitted frames): every value those stores write in the
// window, as `[stval] <frame> <pc> <address> <value>` (a float for the float stores, a signed
// integer otherwise). For a value computed and consumed within a frame -- an impulse that a
// hit hands the physics, nowhere in RAM by the frame's end -- comparing these lines between
// two rates from the same state shows which step of the computation differs.
struct Values {
    std::vector<std::pair<uint32_t, uint32_t>> ranges;
    uint32_t from = 0, to = 0;
};
Values* g_values = [] {
    const char* path = getenv("GCN_STORE_VALUES");
    if (!path) return (Values*)nullptr;
    Values* v = new Values;
    if (FILE* f = fopen(path, "r")) {
        char line[64];
        while (fgets(line, sizeof(line), f)) {
            char* end;
            uint32_t lo = (uint32_t)strtoul(line, &end, 16), hi = lo;
            if (end == line) continue;
            if (*end == '-') hi = (uint32_t)strtoul(end + 1, nullptr, 16);
            v->ranges.push_back({lo, hi});
        }
        fclose(f);
    }
    if (const char* e = getenv("GCN_STORE_VALUES_AT")) {
        v->from = (uint32_t)strtoul(e, nullptr, 10);
        const char* dash = strchr(e, '-');
        v->to = dash ? (uint32_t)strtoul(dash + 1, nullptr, 10) : v->from + 1;
    } else {
        v->to = 0xFFFFFFFFu;
    }
    return v;
}();

void value_store(const CPU* c, uint32_t pc, uint32_t ea) {
    // The window first: outside it this costs one load, so a run under the late-frame rush
    // (whose path follows the host's speed) reaches the window as it would without it.
    uint32_t f = gx::g_frames_submitted.load(std::memory_order_relaxed);
    if (f < g_values->from || f >= g_values->to) return;
    bool listed = false;
    for (auto& r : g_values->ranges) listed |= pc >= r.first && pc <= r.second;
    if (!listed) return;
    char k = decode(c, mem_r32(pc));
    uint32_t off;
    if (!k || !ram_off(ea, size_of(k), &off)) return;
    const uint8_t* p = g_mem + off;
    if (k == kF || k == kP) {
        uint32_t w = be32(p);
        float x;
        memcpy(&x, &w, 4);
        fprintf(stderr, "[stval] %u %08X %08X %.7g\n", f, pc, ea, x);
    } else if (k == kD) {
        uint64_t w = (uint64_t)be32(p) << 32 | be32(p + 4);
        double x;
        memcpy(&x, &w, 8);
        fprintf(stderr, "[stval] %u %08X %08X %.9g\n", f, pc, ea, x);
    } else {
        int32_t x = k == kB ? (int8_t)p[0] : k == kH ? (int16_t)((p[0] << 8) | p[1]) : (int32_t)be32(p);
        fprintf(stderr, "[stval] %u %08X %08X %d\n", f, pc, ea, x);
    }
}
}  // namespace

void store_rate_store(const CPU* c, uint32_t pc, uint32_t ea) {
    if (g_freeze) freeze_store(c, pc, ea);
    if (g_values) value_store(c, pc, ea);
    if (!g) return;
    uint32_t f;
    if (!in_window(&f)) return;
    if (pc < g_recomp_code_base || pc >= g_recomp_code_end) return;
    Site*& sp = g->sites[(pc - g_recomp_code_base) / 4];
    if (!sp) {
        sp = new Site;
        sp->kind = decode(c, mem_r32(pc));
    }
    Site& s = *sp;
    uint32_t off;
    if (!s.kind || !ram_off(ea, size_of(s.kind), &off)) return;
    g->clock++;
    s.runs++;
    if (s.last_run != f + 1) { s.run_frames++; s.last_run = f + 1; }
    uint8_t* old = &g->shadow[off];
    const uint8_t* now = g_mem + off;
    double d;
    bool changed = change(s.kind, old, now, &d);
    uint32_t old_word = s.kind == kW ? be32(old) : 0;
    memcpy(old, now, size_of(s.kind));
    uint32_t* stamp = &g->written[off / 4];
    bool carried = *stamp != f + 1;
    *stamp = f + 1;
    if (s.kind == kD && off / 4 + 1 < kRamSize / 4) stamp[1] = f + 1;
    if (!changed) return;
    if (!carried) { s.refills++; return; }
    if (s.kind == kW) {
        uint32_t a = old_word - 0x80000000u, b = be32(now) - 0x80000000u;
        if (a < kRamSize && b < kRamSize) { s.pointers++; return; }
    }
    s.ea = ea;
    s.changes++;
    if (s.last_change != f + 1) {
        if (s.last_change == f) s.streak++;
        s.change_frames++;
        s.last_change = f + 1;
    }
    uint32_t w = ea & ~3u, slot = (w >> 2) & (State::kRecent - 1);
    if (g->recent_ea[slot] == w && g->clock - g->recent_at[slot] < 256) s.rmw++;
    double a = std::fabs(d);
    s.sum += a;
    int b = a > 0 ? (int)std::floor(std::log2(a) * 4) + kBuckets / 2 : 0;
    s.hist[b < 0 ? 0 : b >= kBuckets ? kBuckets - 1 : b]++;
    if (s.mode_votes == 0) { s.mode = d; s.mode_votes = 1; s.mode_n = 1; }
    else if (d == s.mode) { s.mode_votes++; s.mode_n++; }
    else s.mode_votes--;
}
#endif
