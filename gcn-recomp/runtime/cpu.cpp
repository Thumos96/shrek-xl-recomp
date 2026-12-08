// Memory, CPU helper routines, timing and event scheduling.
#include "runtime.h"
#include "platform.h"
#include "mmu.h"
#include "modules.h"
#include "input_log.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <thread>
#include <mutex>
#include <queue>
#include <vector>
#include <cstdlib>
#include <cmath>

uint8_t* g_mem;
uint8_t* g_aram;
// Off by default: DVD, whose reads happen every frame and drown the rest of the console.
// `--log=dvd` or `--log-all` turns them on.
bool g_log_enabled[LOG_COUNT] = {true, true, false, false, false, false, false, false, false, false, false};

static std::mutex g_log_mutex;
static const char* kLogNames[LOG_COUNT] = {"CPU", "OS", "HW", "DVD", "GX", "VI", "SI", "EXI", "DSP", "AI", "THR"};

// "exi,dsp" enables those categories (names as printed, case-insensitive); "all" enables
// every one. Returns false if a name is unknown.
bool log_enable_list(const char* list) {
    std::string name;
    for (const char* p = list;; p++) {
        if (*p && *p != ',') { name.push_back((char)toupper((unsigned char)*p)); continue; }
        bool found = false;
        if (name == "ALL") { for (auto& e : g_log_enabled) e = true; found = true; }
        for (int i = 0; i < LOG_COUNT && !found; i++)
            if (name == kLogNames[i]) { g_log_enabled[i] = true; found = true; }
        if (!found) return false;
        name.clear();
        if (!*p) return true;
    }
}

void log_msg(LogCat cat, const char* fmt, ...) {
    std::lock_guard<std::mutex> lk(g_log_mutex);
    fprintf(stderr, "[%s] ", kLogNames[cat]);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

void fatal(const char* fmt, ...) {
    // Formatted once rather than printed piecewise, because the text has to reach two
    // places: stderr, and the platform's own crash record. On Android stderr is a pipe
    // into a logcat ring that the app's tracing can lap in under a minute, so a message
    // that went only there can be gone before anyone comes to read it.
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    plat_record_fatal(msg);
    fprintf(stderr, "FATAL: %s\n", msg);
    CPU* c = cpu_current();
    if (c) {
        fprintf(stderr, "  lr=%08X ctr=%08X msr=%08X\n", c->lr, c->ctr, c->msr);
        for (int i = 0; i < 32; i += 4)
            fprintf(stderr, "  r%-2d %08X %08X %08X %08X\n", i, c->r[i], c->r[i + 1], c->r[i + 2], c->r[i + 3]);
#ifdef GCN_CALL_TRACE
        // The guest functions this fatal error was reached through, which the host
        // backtrace below cannot name. GCN_TRACE_DEPTH sets how many, as in
        // debug_dump_threads().
        uint32_t want = getenv("GCN_TRACE_DEPTH") ? (uint32_t)atoi(getenv("GCN_TRACE_DEPTH")) : 40;
        uint32_t have = c->depth < 256 ? c->depth : 256;
        if (want > have) want = have;
        fprintf(stderr, "  guest call stack (innermost first):\n");
        for (uint32_t i = 1; i <= want; i++)
            fprintf(stderr, "    %08X %s\n", c->stack[have - i], func_name(c->stack[have - i]));
#endif
    }
    plat_backtrace_print();
    fflush(stderr);
    abort();
}

// ---------------------------------------------------------------------------
// Memory: reserve 1GB, commit RAM at 0 and locked cache at 0x20000000.
// ---------------------------------------------------------------------------
void mem_init() {
    const size_t reserve = 0x40000000;
#ifdef GCN_MEM_BASE
    // See GCN_MEM in recomp.h: the generated code was compiled for this address.
    void* p = plat_reserve(reserve, (void*)(uintptr_t)GCN_MEM_BASE);
    if (!p) fatal("could not reserve guest memory at %llX", (unsigned long long)GCN_MEM_BASE);
#else
    void* p = plat_reserve(reserve);
    if (!p) fatal("mem reserve failed");
#endif
    g_mem = (uint8_t*)p;
    // Plus a guard of zeros past the end: a read that runs a little beyond RAM (a
    // paired-single load at the top of the arena) gets nothing on the hardware and zeros
    // in Dolphin, not a fault. A megabyte, short of where a page table's window begins.
    if (!plat_commit(g_mem, RAM_SIZE + 0x100000)) fatal("mem commit failed");
    if (!plat_commit(g_mem + LC_BASE, LC_SIZE)) fatal("lc commit failed");
    g_aram = (uint8_t*)calloc(1, ARAM_SIZE);
}

// ---------------------------------------------------------------------------
// Indirect calls
// ---------------------------------------------------------------------------
// One slot per instruction word, in 1 MB buckets allocated where there is code: the
// recompiled code may sit in several far-apart ranges (a second image a game maps
// elsewhere, modules at canonical addresses), and one flat table across them would be
// most of a gigabyte.
RecompFn* g_fn_buckets[4096];   // read inline by the generated code: call_fn in recomp.h

static RecompFn fn_lookup(uint32_t addr) {
    RecompFn* b = g_fn_buckets[addr >> 20];
    return b ? b[(addr & 0xFFFFF) >> 2] : nullptr;
}

const char* func_name(uint32_t addr) {
    for (uint32_t i = 0; i < g_recomp_func_count; i++)
        if (g_recomp_funcs[i].addr == addr) return g_recomp_funcs[i].name;
    return "?";
}

// The function `addr` falls inside, rather than the one it starts. A backtrace is made of
// return addresses, which point into the middle of their function and so match nothing in
// func_name(); the nearest start at or below is what names them. `start` takes that start,
// so a caller can print the offset. Linear because this runs on failure paths only.
const char* func_containing(uint32_t addr, uint32_t* start) {
    uint32_t best = 0;
    const char* name = nullptr;
    for (uint32_t i = 0; i < g_recomp_func_count; i++) {
        uint32_t a = g_recomp_funcs[i].addr;
        if (a <= addr && a >= best) { best = a; name = g_recomp_funcs[i].name; }
    }
    if (start) *start = best;
    return name ? name : "?";
}

static void build_fn_table() {
    for (uint32_t i = 0; i < g_recomp_func_count; i++) {
        uint32_t a = g_recomp_funcs[i].addr;
        RecompFn*& b = g_fn_buckets[a >> 20];
        if (!b) b = (RecompFn*)calloc(0x40000, sizeof(RecompFn));
        b[(a & 0xFFFFF) >> 2] = g_recomp_funcs[i].fn;
    }
    modules_init();
}

bool recomp_is_function(uint32_t addr) {
    return !(addr & 3) && fn_lookup(addr) != nullptr;
}

extern "C" void call_indirect(CPU* c, uint32_t addr) {
    if (!(addr & 3)) {
        RecompFn fn = fn_lookup(addr);
        if (fn) { fn(c); return; }
        // In a module the game loaded: at its canonical address, once bound.
        uint32_t canon = modules_canon(addr);
        if (canon == addr && modules_bind(addr)) canon = modules_canon(addr);
        if (canon != addr && (fn = fn_lookup(canon))) { fn(c); return; }
        // In a relocatable module, where the game linked it.
        canon = rels_canon(addr);
        if (canon != addr && (fn = fn_lookup(canon))) { fn(c); return; }
    }
    // GCN_RAM_DUMP=<path>: the guest RAM at this failure, for finding out what the code at
    // `addr` is and where it came from.
    if (const char* path = getenv("GCN_RAM_DUMP")) {
        if (FILE* f = fopen(path, "wb")) { fwrite(g_mem, 1, RAM_SIZE, f); fclose(f); }
    }
    fatal("call_indirect: no function at %08X (lr=%08X)", addr, c->lr);
}

extern "C" void unimpl(CPU* c, uint32_t pc, uint32_t inst) {
    fatal("unimplemented instruction %08X at %08X", inst, pc);
}
extern "C" void hle_sc(CPU* c, uint32_t pc) {}  // PPCSync etc.
extern "C" void hle_trap(CPU* c, uint32_t pc, uint32_t inst) {
    // tw/twi: evaluate TO field
    uint32_t to = (inst >> 21) & 31, a = c->r[(inst >> 16) & 31];
    uint32_t b = (inst >> 26) == 3 ? (uint32_t)(int32_t)(int16_t)inst : c->r[(inst >> 11) & 31];
    int32_t sa = (int32_t)a, sb = (int32_t)b;
    bool t = ((to & 16) && sa < sb) || ((to & 8) && sa > sb) || ((to & 4) && a == b) ||
             ((to & 2) && a < b) || ((to & 1) && a > b);
    if (t) fatal("trap at %08X", pc);
}
// rfi: continue at SRR0 with MSR = SRR1. The SDK uses it for two things, neither an
// exception return (exceptions are delivered and returned by the runtime, see threads.cpp):
//   * "return with a new MSR": mtsrr0 lr; mtsrr1 ...; rfi. SRR0 is the link register, so
//     this is a blr. The generated code RETs right after this call.
//   * "jump with a new MSR": __OSInitMemoryProtection's RealMode puts a *physical* code
//     address in SRR0 and rfi's to it, to run the BAT setup with translation off. Run as a
//     call: the target itself ends in the first idiom, which brings control back here, and
//     the RET after this call then returns to RealMode's caller -- which is where the
//     target's own rfi was aiming.
extern "C" void hle_rfi(CPU* c, uint32_t pc) {
    const uint32_t target = c->spr[26], msr = c->spr[27];
    c->msr = msr;
    if (target == c->lr) return;
    call_indirect(c, target | 0x80000000u);
}

extern "C" void hle_mtmsr(CPU* c, uint32_t v) { c->msr = v; }
extern "C" void hle_set_fpscr(CPU* c, uint32_t v) {
    c->fpscr = v;
    c->fprf_pending = 0;  // an explicit write supersedes the last result's class
    // The rounding mode (RN, bits 30-31) is honoured by fctiw (FCTIW in recomp.h); arithmetic
    // still rounds to nearest.
}

enum { SPR_DEC = 22, SPR_SDR1 = 25, SPR_SRR0 = 26, SPR_SRR1 = 27, SPR_TBL_R = 268, SPR_TBU_R = 269,
       SPR_TBL_W = 284, SPR_TBU_W = 285, SPR_HID2 = 920, SPR_WPAR = 921, SPR_DMAU = 922, SPR_DMAL = 923 };

static int64_t g_tb_offset;

// Registers that configure the processor itself rather than describe what a thread is doing:
// the HIDs, the gather pipe's and the locked cache's, the BATs and SDR1, the L2 and the
// performance monitor. There is one of each on the console, shared by every thread, and the
// OS does not save them with a context. Each guest thread has a CPU of its own here, so
// these are kept apart from it: a decoder that enabled the locked cache on one thread and
// checked HID2 for it on another found it disabled.
static uint32_t g_hw_spr[1024];
static bool is_hw_spr(uint32_t spr) {
    return spr == 25 || (spr >= 528 && spr <= 543) || (spr >= 920 && spr <= 923) || (spr >= 936 && spr <= 958) ||
           spr == 1008 || spr == 1009 || (spr >= 1013 && spr <= 1019);
}
static uint32_t& spr_ref(CPU* c, uint32_t spr) {
    spr &= 1023;
    return is_hw_spr(spr) ? g_hw_spr[spr] : c->spr[spr];
}

void dec_write(CPU* c, uint32_t v);
uint32_t dec_read(CPU* c);

void gp_reset();  // gx/fifo.cpp

extern "C" uint32_t hle_mfspr(CPU* c, uint32_t spr) {
    switch (spr) {
    case SPR_WPAR:
        // Bit 0 reports a non-empty gather buffer; the SDK spins on it before it moves
        // the FIFO. It always reads as empty here: full lines go out as they fill, and
        // what is left is padding the SDK's next WPAR write discards (gp_reset).
        return spr_ref(c, spr) & ~1u;
    case SPR_TBL_R: return (uint32_t)(now_ticks() + g_tb_offset);
    case SPR_TBU_R: return (uint32_t)((now_ticks() + g_tb_offset) >> 32);
    case SPR_DEC: return dec_read(c);
    // HID2 reads back as written, except DMAQL (bits 24..27): the locked-cache DMA queue
    // is always empty here, since hle_mtspr runs each transfer at once. The top four bits
    // are LSQE, WPE, PSE and LCE, and the game reads them: the THP video decoder checks
    // LCE (0x10000000) before it will decode a frame, and returns an error if it is clear,
    // which is what blanked the title and menu videos.
    case SPR_HID2: return spr_ref(c, spr) & ~0x0F000000u;
    default: return spr_ref(c, spr);
    }
}

extern "C" void hle_mtspr(CPU* c, uint32_t spr, uint32_t v) {
    switch (spr) {
    case SPR_TBL_W: {
        uint64_t cur = now_ticks() + g_tb_offset;
        uint64_t nv = (cur & 0xFFFFFFFF00000000ull) | v;
        g_tb_offset += (int64_t)(nv - cur);
        return;
    }
    case SPR_TBU_W: {
        uint64_t cur = now_ticks() + g_tb_offset;
        uint64_t nv = (cur & 0xFFFFFFFFull) | ((uint64_t)v << 32);
        g_tb_offset += (int64_t)(nv - cur);
        return;
    }
    case SPR_DEC: dec_write(c, v); return;
    case SPR_SDR1: spr_ref(c, spr) = v; mmu_set_sdr1(v); return;
    case SPR_WPAR:
        // Writing WPAR sets the gather address and empties the gather buffer. The SDK
        // writes it only after padding the pipe with zero bytes and waiting for the
        // buffer-not-empty bit to clear, on both sides of a redirect; what is left in the
        // buffer then is padding that must not reach memory. See gp_reset.
        gp_reset();
        spr_ref(c, spr) = v;
        return;
    case SPR_DMAL: {
        spr_ref(c, spr) = v;
        if (v & 2) {  // trigger locked-cache DMA
            uint32_t dmau = spr_ref(c, SPR_DMAU);
            uint32_t len = ((dmau & 0x1F) << 2) | ((v >> 2) & 3);
            if (len == 0) len = 128;
            uint32_t mem = dmau & ~0x1Fu, lc = v & ~0x1Fu;
            if (v & 0x10) memcpy(HOST_W(lc), HOST(mem), len * 32);   // load: mem -> LC
            else { memcpy(HOST_W(mem), HOST(lc), len * 32); debug_guard_dma("locked-cache DMA", mem, len * 32); debug_guest_check("after locked-cache DMA"); }  // store: LC -> mem
            spr_ref(c, spr) &= ~2u;
        }
        return;
    }
    default: spr_ref(c, spr) = v; return;
    }
}

extern "C" void hle_dcbz(CPU* c, uint32_t ea) { memset(HOST_W(ea & ~31u), 0, 32); debug_guard_dma("dcbz", ea & ~31u, 32); }
extern "C" void hle_dcbz_l(CPU* c, uint32_t ea) { memset(HOST_W(ea & ~31u), 0, 32); debug_guard_dma("dcbz_l", ea & ~31u, 32); }
extern "C" void hle_dcbi(CPU* c, uint32_t ea) {}

extern "C" void hle_lswi(CPU* c, uint32_t ea, int rd, int n) {
    int r = (rd - 1) & 31;
    for (int i = 0; i < n; i++) {
        if ((i & 3) == 0) { r = (r + 1) & 31; c->r[r] = 0; }
        c->r[r] |= LD8(ea + i) << (24 - 8 * (i & 3));
    }
}
extern "C" void hle_stswi(CPU* c, uint32_t ea, int rs, int n) {
    int r = rs, shift = 24;
    for (int i = 0; i < n; i++) {
        ST8(ea + i, (c->r[r] >> shift) & 0xFF);
        if (shift == 0) { r = (r + 1) & 31; shift = 24; } else shift -= 8;
    }
}

// ---------------------------------------------------------------------------
// Paired-single quantized load/store
// ---------------------------------------------------------------------------
// 2^n for the six-bit signed scale a GQR holds, by table: ldexpf is a libm call, and it
// was being made for every element of every quantised load and store.
static const float* pow2_table() {
    static float t[128];
    static bool init = [] {
        for (int n = -64; n < 64; n++) t[n + 64] = ldexpf(1.0f, n);
        return true;
    }();
    (void)init;
    return t;
}
static inline float pow2(int n) { return pow2_table()[n + 64]; }

static inline double dequant(uint32_t type, int scale, uint32_t ea, int idx) {
    float s = pow2(-scale);
    switch (type) {
    case 4: return (double)((float)(uint8_t)LD8(ea + idx) * s);
    case 5: return (double)((float)(uint16_t)LD16(ea + idx * 2) * s);
    case 6: return (double)((float)(int8_t)LD8(ea + idx) * s);
    case 7: return (double)((float)(int16_t)LD16(ea + idx * 2) * s);
    default: return LDF32(ea + idx * 4);
    }
}

extern "C" void psq_load_quantised(CPU* c, uint32_t ea, int frd, int w, int gqr) {
    uint32_t g = c->gqr[gqr];
    uint32_t type = (g >> 16) & 7;
    int scale = (int)((g >> 24) & 0x3F);
    if (scale & 0x20) scale -= 64;
    double p0 = dequant(type, scale, ea, 0);
    double p1 = w ? 1.0 : dequant(type, scale, ea, 1);
    c->f[frd].d = p0;
    c->ps1[frd] = p1;
}

static inline void quant_store(uint32_t type, int scale, uint32_t ea, int idx, double v) {
    float f = (float)v * pow2(scale);
    auto clampi = [](float x, float lo, float hi) { return x < lo ? lo : (x > hi ? hi : x); };
    switch (type) {
    case 4: ST8(ea + idx, (uint8_t)(int)clampi(f, 0, 255)); break;
    case 5: ST16(ea + idx * 2, (uint16_t)(int)clampi(f, 0, 65535)); break;
    case 6: ST8(ea + idx, (uint8_t)(int8_t)(int)clampi(f, -128, 127)); break;
    case 7: ST16(ea + idx * 2, (uint16_t)(int16_t)(int)clampi(f, -32768, 32767)); break;
    default: STF32(ea + idx * 4, v); break;
    }
}

extern "C" void psq_store_quantised(CPU* c, uint32_t ea, int frs, int w, int gqr) {
    uint32_t g = c->gqr[gqr];
    uint32_t type = g & 7;
    int scale = (int)((g >> 8) & 0x3F);
    if (scale & 0x20) scale -= 64;
    quant_store(type, scale, ea, 0, c->f[frs].d);
    if (!w) quant_store(type, scale, ea, 1, c->ps1[frs]);
}

// ---------------------------------------------------------------------------
// Timing and events
// ---------------------------------------------------------------------------
static std::chrono::steady_clock::time_point g_t0;

// Diagnostic only: GCN_TIMESCALE=N makes the emulated timebase advance N times faster,
// so the game tries to run at N x real time. Useful for finding out how much CPU
// headroom a machine actually has -- a host that is merely keeping up at 1.0 and one
// with room to spare both report the game's capped 30 fps otherwise. It skews every
// other emulated timing (DVD, audio, retrace), so it is not a correctness path.
static double g_time_scale = 1.0;

// Virtual clock: guest time is the back-edge count times this. The value sets how much
// work the guest can do per 60 Hz frame before it sees the retrace arrive late: with
// kTicksPerEdge ticks per loop iteration, a frame holds FIELD_TICKS / kTicksPerEdge
// iterations. It is a constant, not a measurement, because determinism is the point: the
// same route must count the same ticks on every machine. Measured with GCN_CLOCKLOG
// (2026-10-08): a game's ordinary play ran 45-60k back-edges of work per frame and its
// heaviest cinematic peaked near 85k, so at 4 ticks per edge that cinematic took half a
// field and at 2 a quarter. 2 leaves room for scenes heavier than those; the real Gekko,
// at a few cycles per short loop iteration, is in the same range.
//
// GCN_CPU_SCALE=N (or clock_set_cpu_scale) runs the guest on a CPU N times as fast as
// that: the ticks per edge are divided by N, so a frame of the same work takes 1/N of the
// virtual time, which is how a game that paces itself on the retrace can be made to run
// at a frame rate its own hardware could not reach, or kept at its full one through scenes
// its own hardware dropped frames in. The ticks per edge are fixed point (kTpeShift
// fraction bits), so a scale past 2 -- under one tick per edge -- is as exact as any other:
// the time base then advances one tick every few edges.
static constexpr uint64_t kTicksPerEdge = 2;
static constexpr int kTpeShift = 16;
static uint64_t g_tpe = kTicksPerEdge << kTpeShift;   // ticks per edge, fixed point
// Edges that take at least `ticks` of virtual time at the current rate.
static inline uint64_t edges_for_ticks(uint64_t ticks) {
    if (ticks >= (1ull << 46)) return (ticks / g_tpe) << kTpeShift;   // days away: no need to be exact
    return ((ticks << kTpeShift) + g_tpe - 1) / g_tpe;
}
static bool g_virtual_clock = true;
volatile uint64_t g_vcount;
volatile uint64_t g_vlimit = UINT64_MAX;
static int64_t g_pace_offset_ns;  // virtual time the host gave up on catching up with
// Where pacing counts virtual time from: zero, or the clock a replay of a log started at a
// restart begins at (clock_set_point). Counted from zero there, the pacer slept until the
// host had run as long as the recording had before its restart -- minutes, before a paced
// replay of such a log showed its first frame.
static uint64_t g_pace_base_ticks;
// The clock's base: virtual time is g_vbase_ticks plus the edges since g_vbase_count at
// the current rate. A change of rate (clock_set_cpu_scale) moves the base to the present
// so that the time already elapsed keeps its value. Scaling the whole count instead, as
// this did at first, rescaled the elapsed time too: switching a game from 30 to 60 fps a
// few minutes in halved the virtual clock, every pending timer became minutes away, and
// the paced game froze for as long; switching back doubled it and the pacer slept the
// same again (the Quest, 2026-10-10). An unpaced harness run never showed it, since its
// idle jumps cross any gap for free.
static uint64_t g_vbase_ticks, g_vbase_count;

bool clock_is_virtual() { return g_virtual_clock; }
void clock_set_scale(double s) { g_time_scale = s; }
double clock_scale() { return g_time_scale; }
static inline uint64_t virtual_ticks() { return g_vbase_ticks + (((g_vcount - g_vbase_count) * g_tpe) >> kTpeShift); }
double input_setting(const char* key, double value);   // input_log.h
static uint64_t tpe_for_scale(double s) {
    return std::max<uint64_t>(1, (uint64_t)((double)(kTicksPerEdge << kTpeShift) / std::min(s, 64.0) + 0.5));
}
// The rate the clock charges edges at: the CPU speed set (g_tpe_set), or while the guest
// loads the loading one (clock_loading below).
static uint64_t g_tpe_set = kTicksPerEdge << kTpeShift;
static void set_tpe(uint64_t tpe) {
    if (tpe == g_tpe) return;
    g_vbase_ticks = virtual_ticks();
    g_vbase_count = g_vcount;
    g_tpe = tpe;
    clock_update_limit();  // the pending limit was counted at the old rate
}
static bool g_loading;
static uint64_t loading_tpe();
void clock_set_cpu_scale(double s) {
    if (s <= 0) return;
    s = input_setting("cpu_scale", s);
    g_tpe_set = tpe_for_scale(s);
    set_tpe(g_loading ? loading_tpe() : g_tpe_set);
}
// The CPU speed set, not a load's (clock_loading).
double clock_cpu_scale() { return (double)(kTicksPerEdge << kTpeShift) / (double)g_tpe_set; }

// Loading. A game that shows a screen of its own while it loads hands over no frames until
// it is done, and what it does meanwhile goes by the CPU and the retrace: its loading is
// work charged at the CPU speed set, and a screen it animates by counting retraces (a
// storybook turning its pages, say) counts them at the refresh rate set -- six times the
// console's pace at 360 Hz. So once the guest has handed over no frame for the stretch of
// guest time a game sets (clock_set_loading_after; off by default, since a frame that long
// in play would count too), it is loading: until its next frame, the retrace comes at the
// console's rate (vi.cpp) and the CPU runs at the console's speed, or with fast loading at
// the speed set, so a load takes as long as the console's or as little as the CPU speed set
// makes it. Decided from the guest's own frames and virtual time, so a replay decides the
// same; fast loading is the game's switch to log. A clock with a CPU speed below the
// console's keeps it while loading.
static uint64_t g_loading_after;   // ticks; 0: off
static bool g_fast_loading;
static uint32_t g_load_frames;     // the frame count last seen, and when it was seen
static uint64_t g_load_seen_at;
void clock_set_loading_after(double seconds) { g_loading_after = seconds > 0 ? (uint64_t)(seconds * TB_FREQ) : 0; }
void clock_set_fast_loading(bool on) {
    g_fast_loading = on;
    if (g_loading) set_tpe(loading_tpe());
}
bool clock_loading() { return g_loading; }
// Fast loading keeps the CPU speed set rather than going past it: a load's screen can wait on
// the clock in a busy loop (a movie player), which at 64x costs 64 times the host's work for
// each second of guest time, and a desktop kept up with a 1/14 of real time -- the logos in
// slow motion. The speed set is one the player's host runs in play.
static uint64_t loading_tpe() { return g_fast_loading ? g_tpe_set : std::max(g_tpe_set, tpe_for_scale(1.0)); }
uint32_t gx_frames_submitted();
// From every poll (clock_pace), before the pacer reads the clock.
static void loading_check() {
    const uint32_t frames = gx_frames_submitted();
    const uint64_t now = virtual_ticks();
    if (frames != g_load_frames || !g_loading_after) {
        g_load_frames = frames;
        g_load_seen_at = now;
        if (g_loading) {
            g_loading = false;
            set_tpe(g_tpe_set);
            static const bool log = getenv("GCN_CLOCKLOG") != nullptr;
            if (log) fprintf(stderr, "[clock] loading ends at %.3f s, frame %u\n", (double)now / TB_FREQ, frames);
        }
    } else if (!g_loading && now - g_load_seen_at > g_loading_after) {
        g_loading = true;
        set_tpe(loading_tpe());
        static const bool log = getenv("GCN_CLOCKLOG") != nullptr;
        if (log) fprintf(stderr, "[clock] loading from %.3f s, frame %u (CPU x%g)\n", (double)now / TB_FREQ, frames,
                         (double)(kTicksPerEdge << kTpeShift) / (double)g_tpe);
    }
}
// The clock as a back-edge count and the time base at it, for a log that starts at a
// restart in this process (input_log_restart): the time base runs on through the restart,
// while a process replaying from there starts at zero. Set, it rebases there, so a rate
// set afterwards (the menu's CPU speed) counts from the same point.
void clock_get_point(uint64_t& count, uint64_t& ticks) {
    count = g_vcount;
    ticks = virtual_ticks();
}
void clock_set_point(uint64_t count, uint64_t ticks) {
    g_vcount = count;
    g_vbase_count = count;
    g_vbase_ticks = ticks;
    g_pace_base_ticks = ticks;
    clock_update_limit();
}

void timing_init() {
    g_t0 = std::chrono::steady_clock::now();
    if (const char* e = getenv("GCN_CLOCK")) g_virtual_clock = strcmp(e, "host") != 0;
    if (const char* e = getenv("GCN_TIMESCALE")) {
        double s = atof(e);
        if (s >= 0) g_time_scale = s;
    }
    if (const char* e = getenv("GCN_CPU_SCALE")) clock_set_cpu_scale(atof(e));
    build_fn_table();
}

uint64_t host_ns() {
    auto d = std::chrono::steady_clock::now() - g_t0;
    return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(d).count();
}

uint64_t now_ticks() {
    if (g_virtual_clock) return virtual_ticks();
    return (uint64_t)((double)host_ns() * (TB_FREQ / 1e9) * (g_time_scale > 0 ? g_time_scale : 1.0));
}

void irq_request() { g_vlimit = 0; }

// The guest has nothing to run until the next event. On the virtual clock that event is
// a known count away, so jump straight to it; the spin's iterations would have been
// nothing but clock. On the host clock, give the CPU up for a moment instead of spinning.
static uint64_t g_vskipped;
static uint64_t g_jumps, g_jump_edges;   // the clock's catch-up jumps; see clock_pace
// Whether the guest is in its idle wait: an event that fires from there found the guest
// with nothing to do (vi.cpp, rush).
static bool g_in_idle;
bool cpu_in_idle() { return g_in_idle; }
bool vi_rush_retrace();
extern "C" void idle_hint(CPU* c) {
    // A retrace the frame missed is given now rather than a field later (vi_set_rush): it
    // is due at once, and the jump below goes to it.
    vi_rush_retrace();
    if (g_virtual_clock) {
        uint64_t limit = g_vlimit, cur = g_vcount;
        if (limit != UINT64_MAX && cur < limit) { g_vskipped += limit - cur; g_vcount = limit; }
        else g_vcount = cur + 1;
    } else {
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    g_in_idle = true;
    irq_poll(c);
    g_in_idle = false;
}

extern std::atomic<uint64_t> g_dec_deadline;
extern std::atomic<uint64_t> g_next_event_at;

// A catch-up jump that stopped short of the host (clock_pace): the poll at the next back-edge
// goes on with it. Asked for with irq_request alone, it was lost straight away -- irq_poll
// runs the due events and sets the limit afresh after clock_pace -- and the next try came
// at the next event the guest reached by running. Catching up then went an event at a time,
// so it kept up only where events came often: at a CPU speed of 8 a busy wait on the clock
// (a movie timed by it) kept real time with the retrace at 360 Hz and ran at three fifths
// of it with the retrace at 60. Chased, it keeps real time at either.
static bool g_chase;

void clock_update_limit() {
    if (!g_virtual_clock) { g_vlimit = UINT64_MAX; return; }  // the ticker asks for polls
    if (g_chase) { g_vlimit = 0; return; }
    uint64_t at = std::min(g_next_event_at.load(), g_dec_deadline.load());
    uint64_t limit = at == UINT64_MAX ? UINT64_MAX
                   : at <= g_vbase_ticks ? g_vbase_count
                   : g_vbase_count + edges_for_ticks(at - g_vbase_ticks);
    // A replay's next recorded jump is made from a poll at its count (clock_pace).
    g_vlimit = std::min(limit, input_replay_next_jump_at());
}

uint32_t gx_frames_submitted();
extern uint64_t g_aid_frames_delivered;   // hw/dsp.cpp

// GCN_CLOCKLOG=1: once per virtual second, how the guest's time relates to the host's and
// how much the guest executed per presented frame. The edges/frame figure is what
// kTicksPerEdge is tuned against.
static void clock_log() {
    static bool on = getenv("GCN_CLOCKLOG") != nullptr;
    if (!on) return;
    static uint64_t next_at, last_edges, last_frames, last_audio;
    uint64_t vt = now_ticks();
    if (vt < next_at) return;
    next_at = vt + TB_FREQ;
    const uint64_t audio = g_aid_frames_delivered;
    uint64_t edges = g_vcount - g_vskipped, frames = gx_frames_submitted(), host = host_ns();
    const double tpe = (double)g_tpe / (double)(1u << kTpeShift);
    fprintf(stderr, "[clock] virtual %6.1fs host %6.1fs  frames %u (+%u)  work edges/frame %.0fk (%.0f%% of a field)  jumps %u (%.0f ms)\n",
            (double)vt / TB_FREQ, (double)host / 1e9, (unsigned)frames, (unsigned)(frames - last_frames),
            frames > last_frames ? (double)(edges - last_edges) / (frames - last_frames) / 1000.0 : 0.0,
            frames > last_frames ? (double)(edges - last_edges) / (frames - last_frames) * tpe * 100.0 / (TB_FREQ / 59.94) : 0.0,
            (unsigned)g_jumps, (double)g_jump_edges * tpe * 1000.0 / TB_FREQ);
    // The sound the AI DMA delivered in that second, which should be its sample rate.
    fprintf(stderr, "[clock] audio %llu frames\n", (unsigned long long)(audio - last_audio));
    last_edges = edges; last_frames = frames; last_audio = audio;
}

// GCN_PACELOG=1: one line per submitted frame, from the guest thread as it hands the frame
// over: the virtual and the host time since the last, and the catch-up jumps so far. A game
// that steps by the time a frame took moves its world by the virtual figure, and the screen
// shows the frame for about the host one, so where the two part from frame to frame what
// moves on screen moves unevenly.
void clock_frame_mark() {
    static const bool on = getenv("GCN_PACELOG") != nullptr;
    if (!on) return;
    static uint64_t last_vt, last_host;
    const uint64_t vt = now_ticks(), host = host_ns();
    if (last_host)
        fprintf(stderr, "[pace] f%u virtual %.3f ms host %.3f ms jumps %llu\n", gx_frames_submitted(),
                (double)(vt - last_vt) * 1000.0 / TB_FREQ, (double)(host - last_host) / 1e6,
                (unsigned long long)g_jumps);
    last_vt = vt;
    last_host = host;
}

// Catching up. A host that cannot keep real time -- a heavy room on a headset -- left
// virtual time behind the wall clock. The game saw nothing wrong: every frame was a
// frame, so it ran at full speed in slow motion, and the sound, delivered a virtual DMA
// block at a time, came up short of the device's real seconds -- the dropouts. The
// hardware would have dropped frames instead, its DSP keeping real time and the game's
// own step growing with the frame. So in play, when virtual time has fallen more than a
// few milliseconds behind the host's, it jumps to it: the game's next reading of the
// time base sees the frame it really took, the AI DMA's blocks come due together and are
// delivered at speed (aid_start_block), the retrace is simply late once, and the sound
// carries on. Each jump is written to the input log with the back-edge count it was
// made at, and a replay makes exactly those jumps at exactly those counts and none of
// its own, so a replay is still exact. GCN_CATCHUP=0 keeps the slow-motion behaviour. A
// host more than kForgiveNs behind is re-anchored as it always was: a stall that size
// is a load or a shader build, not a frame to make up.
//
// Where the jump falls matters as much. The game steps its world by the time each frame
// took, and the screen shows each frame for about the host's time, so a frame's step has to
// follow its host time. Caught up only once 4 ms behind, a host a little slower than the
// refresh rate (360 Hz on a PC that managed 276) gave most frames a field's step (2.8 ms)
// and every third or fourth one 7 ms: everything that moved moved in uneven jerks, which
// the eye following it sees as a double image. So a shortfall is also caught up as soon as
// it passes kIdleCatchupNs while the guest waits idle -- between frames, before the retrace
// it waits for -- and each frame then takes the step its host time gave it. Out of the idle
// wait the threshold stays kCatchupNs: a jump in the middle of a frame's work lands in
// whatever the game was timing.
static const bool g_catchup = !(getenv("GCN_CATCHUP") && atoi(getenv("GCN_CATCHUP")) == 0);
static constexpr int64_t kCatchupNs = 4000000;
static constexpr int64_t kIdleCatchupNs = 300000;
static constexpr int64_t kForgiveNs = 100000000;
static constexpr int64_t kSleepSlackNs = 1500000;

static void clock_jump(uint64_t edges) {
    g_vcount += edges;
    g_vskipped += edges;
    g_jumps++;
    g_jump_edges += edges;
}

bool irq_waiting();   // threads.cpp
// How far a catch-up jump may go from here (clock_pace): to the next timed event or the
// decrementer, and no further; none while one is due already (this poll fires it next) or
// while an interrupt waits for the guest. Past them, the events in between all come due at
// once, before the guest has answered any, and the interrupt of the highest priority wins
// every time: a guest the host kept jumping in its idle wait (the host behind while the
// game wrote its memory card) took the card's interrupt after every jump and never the
// audio DMA's, for 44 ms, and the DMA played one block nine times over.
//
// That holds with MSR[EE] clear as well. A host stall that falls where the guest has
// interrupts off (inside a callback, or waiting on the renderer from one) leaves virtual
// time behind with an interrupt waiting that the guest cannot take yet; jumped across, the
// whole stall passed one event at a time with nobody answering, and the audio DMA, its
// next buffer never queued, played the same 5 ms block eight times running -- a 200 Hz
// buzz for each 40 ms the host stalled. Held back, the shortfall waits until the guest
// turns interrupts on, and is then made up an event at a time with the guest answering
// each. A jump held back asks for the next back-edge's poll (g_chase), which goes on catching up, so
// a long shortfall is still made up in a few polls.
static uint64_t jump_room() {
    if (irq_waiting()) { irq_request(); return 0; }
    const uint64_t at = std::min(g_next_event_at.load(), g_dec_deadline.load());
    if (at == UINT64_MAX) return UINT64_MAX;
    const uint64_t now = virtual_ticks();
    if (at <= now) { irq_request(); return 0; }
    return edges_for_ticks(at - now);
}

// Hold virtual time to real time. Called from irq_poll, i.e. whenever an event is due,
// which is at least every SI poll (1/120 s). When the host falls behind, the shortfall is
// caught up (above) or, under GCN_CATCHUP=0 or in a replay with no jump recorded here,
// forgiven: the game then slows down instead of fast-forwarding later.
void clock_pace() {
    clock_log();
    if (!g_virtual_clock) return;
    g_chase = false;
    loading_check();
    // A replayed jump goes into the replay's own log as well, so that a log recorded while
    // replaying (a route extended by playing on from a replay) replays exactly in its turn.
    if (const uint64_t edges = input_replay_take_jump(g_vcount)) {
        input_log_jump(g_vcount, edges);
        clock_jump(edges);
    }
    if (g_time_scale <= 0) return;
    int64_t virt_ns = (int64_t)((double)(now_ticks() - g_pace_base_ticks) * (1e9 / TB_FREQ) / g_time_scale);
    int64_t ahead = virt_ns - (int64_t)host_ns() - g_pace_offset_ns;
    if (ahead > 300000) {
        if (ahead > 50000000) ahead = 50000000;
        // Sleep to within kSleepSlackNs of the moment, then yield the rest away: a host
        // sleep wakes up to a millisecond or more late (Windows' timer runs at 1 ms at
        // best), which a 60 Hz field absorbs but a raised refresh rate does not -- at 144 Hz
        // a field is 6.9 ms, and late wake-ups made frames miss their retrace and the game
        // fall to half rate.
        const int64_t until = (int64_t)host_ns() + ahead;
        if (ahead > kSleepSlackNs) std::this_thread::sleep_for(std::chrono::nanoseconds(ahead - kSleepSlackNs));
        while ((int64_t)host_ns() < until) std::this_thread::yield();
    } else if (ahead < -kForgiveNs) {
        g_pace_offset_ns += ahead;  // too far behind: re-anchor
    } else if (ahead < -(g_in_idle ? kIdleCatchupNs : kCatchupNs) && g_catchup && !input_replay_active()) {
        const double ticks = (double)-ahead * (TB_FREQ / 1e9) * g_time_scale;
        const uint64_t want = edges_for_ticks((uint64_t)ticks + 1), edges = std::min(want, jump_room());
        if (edges < want) { g_chase = true; irq_request(); }
        if (edges) {
            input_log_jump(g_vcount, edges);
            clock_jump(edges);
        }
    }
}

struct Event {
    uint64_t at;
    uint64_t seq;
    EventFn fn;
    bool operator>(const Event& o) const { return at != o.at ? at > o.at : seq > o.seq; }
};
static std::mutex g_ev_mutex;
static std::priority_queue<Event, std::vector<Event>, std::greater<Event>> g_events;
static uint64_t g_ev_seq;
std::atomic<uint64_t> g_next_event_at{UINT64_MAX};  // declared above

void event_schedule(uint64_t at, EventFn fn) {
    {
        std::lock_guard<std::mutex> lk(g_ev_mutex);
        g_events.push(Event{at, g_ev_seq++, std::move(fn)});
        g_next_event_at = g_events.top().at;
    }
    clock_update_limit();
}
void event_schedule_in(uint64_t delta, EventFn fn) { event_schedule(now_ticks() + delta, std::move(fn)); }

void events_run_due() {
    uint64_t now = now_ticks();
    for (;;) {
        EventFn fn;
        {
            std::lock_guard<std::mutex> lk(g_ev_mutex);
            if (g_events.empty() || g_events.top().at > now) {
                g_next_event_at = g_events.empty() ? UINT64_MAX : g_events.top().at;
                return;
            }
            fn = std::move(const_cast<Event&>(g_events.top()).fn);
            g_events.pop();
        }
        fn();
    }
}

// For a restart in this process (restart_in_process in hle_os.cpp): every pending event is
// the old run's, and the processor-wide registers go back to power-on. The time base runs
// on, as it does through a restart on the console.
void cpu_restart() {
    {
        std::lock_guard<std::mutex> lk(g_ev_mutex);
        g_events = decltype(g_events)();
        g_next_event_at = UINT64_MAX;
    }
    memset(g_hw_spr, 0, sizeof(g_hw_spr));
    clock_update_limit();
}

// ---------------------------------------------------------------------------
// Guest accesses outside cached main RAM (recomp.h: LD32 and the rest test only for that
// inline). What they did inline before: the hardware registers, then the address as the
// BATs or the page table map it.
// ---------------------------------------------------------------------------
extern "C" {
uint32_t mem_slow_ld32(uint32_t a) {
    if (IS_MMIO(a)) return mmio_read32(a);
    uint32_t v; memcpy(&v, HOST(a), 4); return GCN_BSWAP32(v);
}
uint32_t mem_slow_ld16(uint32_t a) {
    if (IS_MMIO(a)) return mmio_read16(a);
    uint16_t v; memcpy(&v, HOST(a), 2); return GCN_BSWAP16(v);
}
uint32_t mem_slow_ld8(uint32_t a) {
    if (IS_MMIO(a)) return mmio_read8(a);
    return *HOST(a);
}
uint64_t mem_slow_ld64(uint32_t a) {
    if (IS_MMIO(a)) return ((uint64_t)mmio_read32(a) << 32) | mmio_read32(a + 4);
    uint64_t v; memcpy(&v, HOST(a), 8); return GCN_BSWAP64(v);
}
void mem_slow_st32(uint32_t a, uint32_t v) {
    if (IS_MMIO(a)) { mmio_write32(a, v); return; }
    v = GCN_BSWAP32(v); memcpy(HOST_W(a), &v, 4);
}
void mem_slow_st16(uint32_t a, uint32_t v) {
    if (IS_MMIO(a)) { mmio_write16(a, (uint16_t)v); return; }
    uint16_t h = GCN_BSWAP16((uint16_t)v); memcpy(HOST_W(a), &h, 2);
}
void mem_slow_st8(uint32_t a, uint32_t v) {
    if (IS_MMIO(a)) { mmio_write8(a, (uint8_t)v); return; }
    *HOST_W(a) = (uint8_t)v;
}
void mem_slow_st64(uint32_t a, uint64_t v) {
    if (IS_MMIO(a)) { mmio_write32(a, (uint32_t)(v >> 32)); mmio_write32(a + 4, (uint32_t)v); return; }
    v = GCN_BSWAP64(v); memcpy(HOST_W(a), &v, 8);
}
// options.txt stack_in_ram, checked in a call-tracing build: an access through r1 that is not
// in cached main RAM, which the release build would have read or written there regardless.
void gcn_stack_outside_ram(uint32_t a) {
    fatal("stack access at %08X, outside cached main RAM: this game cannot use stack_in_ram", a);
}
}

// FMA3 for gcn_fma (recomp.h): the CPU has it, and the OS saves the AVX state it uses.
#if defined(_MSC_VER) && !defined(__clang__) && defined(_M_X64)
#include <intrin.h>
extern "C" int g_has_fma3 = [] {
    int r[4];
    __cpuid(r, 1);
    const bool fma = (r[2] >> 12) & 1, osxsave = (r[2] >> 27) & 1, avx = (r[2] >> 28) & 1;
    if (!(fma && osxsave && avx)) return 0;
    return (_xgetbv(0) & 6) == 6 ? 1 : 0;
}();
#endif
