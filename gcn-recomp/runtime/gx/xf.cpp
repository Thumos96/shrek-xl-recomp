// GX front end (runs on the guest thread): vertex decoding, XF (transform, lighting,
// texgen) on the CPU, primitive assembly, pixel-state snapshots and EFB copies.
#include "../runtime.h"
#include "../platform.h"
#include "gx.h"
#include "render.h"
#include "texture.h"
#include "../latency.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <condition_variable>
#include <deque>
#include <thread>
#include <unordered_set>
#if defined(_M_X64) || defined(__SSE2__)
#include <emmintrin.h>
#endif
#if defined(_M_X64) || defined(__x86_64__)
#include <smmintrin.h>   // dec_scan_simd, chosen at run time
#if defined(_MSC_VER)
#include <intrin.h>
#endif
#endif

namespace gx {

std::atomic<uint32_t> g_frames_submitted{0};
static std::unique_ptr<Batch> g_batch;
static uint32_t g_tev_reg[4][2], g_tev_konst[4][2];

// GCN_FRAMETIME=1 prints one line per presented frame with where the guest thread's time
// went: the interval since the last present, how much of it was the GX front end (vertex
// decode, transform and lighting, texture hashing and decoding), the batch's shape, and
// how full the submission queue was -- a full queue means the guest was waiting on the
// renderer, not the other way round. The renderer prints its own line per batch.
static bool frametime_on() {  // on first use: the app sets its environment after static init
    static const bool on = getenv("GCN_FRAMETIME") != nullptr;
    return on;
}
static double g_fe_ms, g_tex_ms;
static uint32_t g_fe_draws;
static std::chrono::steady_clock::time_point g_last_present;
static inline double ms_since(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
}
size_t queue_depth();

// ---------------------------------------------------------------------------
// Submission queue
// ---------------------------------------------------------------------------
static std::mutex g_q_mutex;
static std::condition_variable g_q_cv;
static std::deque<std::unique_ptr<Batch>> g_queue;

// A batch holds every vertex of a frame -- around 10 MB during a race -- so the queue
// has to be a hard bound, not a hint. If the renderer is slower than the guest (a
// mobile GPU, say) an advisory wait that queues anyway grows this by tens of megabytes
// a second; on a Quest 3 that reached 3.8 GB and the app was killed by lowmemorykiller.
// It is also latency: when the renderer is the slow stage the queue stays full, and every
// frame shown is as many frames old as it holds, so it holds one (see kFeMaxFrames in
// fifo.cpp).
static constexpr size_t kMaxQueuedBatches = 1;

void submit_batch(std::unique_ptr<Batch> b) {
    lat::frame(b->lat_frame, lat::Queued);
    std::unique_lock<std::mutex> lk(g_q_mutex);
    StallTimer stall(Stall::RenderFull);
    // Wait for room, which throttles the guest to the renderer's rate. The timeout is
    // only a safety valve: if nothing is consuming at all (no window, a stalled render
    // thread) the guest must not block forever, so drop the oldest frame instead.
    if (!g_q_cv.wait_for(lk, std::chrono::seconds(2),
                         [] { return g_queue.size() < kMaxQueuedBatches; })) {
        if (!g_queue.empty()) g_queue.pop_front();
    }
    g_queue.push_back(std::move(b));
    g_q_cv.notify_all();
}

size_t queue_depth() {
    std::lock_guard<std::mutex> lk(g_q_mutex);
    return g_queue.size();
}

// Frames the renderer has taken off the queue, for GCN_STALLS's latency figure.
static std::atomic<uint32_t> g_frames_taken{0};
uint32_t frames_taken() { return g_frames_taken.load(std::memory_order_relaxed); }

std::unique_ptr<Batch> take_batch(int timeout_ms) {
    std::unique_lock<std::mutex> lk(g_q_mutex);
    if (!g_q_cv.wait_for(lk, std::chrono::milliseconds(timeout_ms), [] { return !g_queue.empty(); })) return nullptr;
    auto b = std::move(g_queue.front());
    g_queue.pop_front();
    g_frames_taken.fetch_add(1, std::memory_order_relaxed);
    g_q_cv.notify_all();
    return b;
}

// The storage pool; see Batch in render.h. Bounded so that a frontend that lets batches
// pile up somewhere does not keep that many frames' worth of capacity alive.
// Never destroyed: batches are recycled from static destructors at exit, and the pool
// must still be there when they are.
static std::mutex& pool_mutex() { static auto* m = new std::mutex; return *m; }
static std::vector<Batch>& pool() { static auto* p = new std::vector<Batch>; return *p; }
static constexpr size_t kMaxPooled = 12;

Batch::~Batch() {
    if (pooled) return;
    Batch b;
    b.pooled = true;
    b.cmds.swap(cmds);
    b.verts.swap(verts);
    b.packed.swap(packed);
    b.indices.swap(indices);
    b.raw.swap(raw);
    b.decs.swap(decs);
    b.decparts.swap(decparts);
    b.states.swap(states);
    b.mtxs.swap(mtxs);
    b.texgens.swap(texgens);
    b.new_textures.swap(new_textures);
    b.dead_textures.swap(dead_textures);
    // Emptied now, on the thread that is done with it: the decoded textures go with it.
    b.cmds.clear();
    b.verts.clear();
    b.packed.clear();
    b.indices.clear();
    b.raw.clear();
    b.decs.clear();
    b.decparts.clear();
    b.states.clear();
    b.mtxs.clear();
    b.texgens.clear();
    b.new_textures.clear();
    b.dead_textures.clear();
    std::lock_guard<std::mutex> lk(pool_mutex());
    if (pool().size() < kMaxPooled) pool().push_back(std::move(b));
}

// set_view_turn's latest, set and read on the guest thread.
static float g_view_turn[4] = {0.0f, 0.0f, 0.0f, 1.0f};

static Batch& batch() {
    if (!g_batch) {
        g_batch = std::make_unique<Batch>();
        std::lock_guard<std::mutex> lk(pool_mutex());
        if (!pool().empty()) {
            *g_batch = std::move(pool().back());
            pool().pop_back();
            g_batch->pooled = false;
        }
        memcpy(g_batch->view_turn, g_view_turn, sizeof(g_view_turn));
    }
    return *g_batch;
}

// set_view_turn, where the command stream has got to it (fifo.cpp): into the batch being
// built as well as every one after it.
void view_turn_reached(const float q[4]) {
    memcpy(g_view_turn, q, sizeof(g_view_turn));
    if (g_batch) memcpy(g_batch->view_turn, q, sizeof(g_view_turn));
}

// set_draw_tag, where the command stream has got to it: the states taken from here on
// carry it (PixelState::tag).
static uint8_t g_draw_tag;
void draw_tag_reached(uint8_t tag) {
    if (tag == g_draw_tag) return;
    g_draw_tag = tag;
    g_state.pixel_dirty = true;
}

// GCN_MTXLOG=<n> dumps the nth presented frame's draws; see draw_impl.
static const uint32_t g_mtxlog = getenv("GCN_MTXLOG") ? (uint32_t)atoi(getenv("GCN_MTXLOG")) : 0;
static uint32_t g_mtx_draw;
// Whether this is the frame GCN_MTXLOG dumps.
static bool mtxlog_frame() { return g_mtxlog && g_frame_counter == g_mtxlog; }

static void submit_for_transform(std::unique_ptr<Batch> b, std::unique_ptr<struct Pending> pd);
static void recycle_pending(std::unique_ptr<struct Pending> p);
static void pack_all(Batch& b);
static bool xf_sync();
static std::unique_ptr<struct Pending> g_pending;

static void dec_finish(Batch& b);
static void flush_batch() {
    decode_flush();   // the frame's deferred draws, into g_pending before it goes
    if (g_batch) dec_finish(*g_batch);
    if (g_batch && !g_batch->cmds.empty()) {
        texture_take_dead(g_batch->dead_textures);
        // Transformed already (see xf_sync), or by the worker before the renderer sees it.
        // A batch with nothing to transform -- a copy alone, which a game that clears
        // strips of the EFB with copies makes between its passes -- still goes through the
        // worker's queue when it is in use: handed to the renderer directly, it overtook
        // the pass before it, still being transformed, and cleared its strip a pass early.
        if (xf_sync()) {
            pack_all(*g_batch);
            submit_batch(std::move(g_batch));
        } else if (!g_pending) {
            pack_all(*g_batch);
            submit_for_transform(std::move(g_batch), nullptr);
        }
        else submit_for_transform(std::move(g_batch), std::move(g_pending));
    }
    g_batch.reset();
    if (g_pending) recycle_pending(std::move(g_pending));
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------
static inline float xf_f(uint32_t i) {
    uint32_t v = g_state.xf_mem[i & 0x7FF];
    float f;
    memcpy(&f, &v, 4);
    return f;
}
static inline float xfr_f(uint32_t reg) {
    uint32_t v = g_state.xf_regs[reg & 0xFF];
    float f;
    memcpy(&f, &v, 4);
    return f;
}
// The transform reads XF state from snapshots taken when each draw arrived, not from
// g_state, because it runs after the frame is submitted and on other threads: see XfDraw.
// Each region's snapshot is indexed from the region's first word.
// A region's snapshot is a page table: one offset into the frame's snapshot words per
// sixteen-word block, each block copied only when it changed (see State::xf_block_gen).
struct XfView {
    const uint32_t* base;
    const uint32_t* pt[XF_REGIONS];
};
static thread_local XfView t_xf;
static inline uint32_t tw(XfRegion region, uint32_t i) {
    return t_xf.base[t_xf.pt[region][i >> 4] + (i & 15)];
}
static inline float tf(XfRegion region, uint32_t i) {
    const uint32_t w = tw(region, i);
    float f;
    memcpy(&f, &w, 4);
    return f;
}

static inline uint16_t rd16(const uint8_t* p) { return (uint16_t)((p[0] << 8) | p[1]); }
static inline uint32_t rd32(const uint8_t* p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }

static inline float read_comp(const uint8_t*& p, uint32_t fmt, float scale) {
    switch (fmt) {
    case 0: return (float)(*p++) * scale;
    case 1: return (float)(int8_t)(*p++) * scale;
    case 2: { float v = (float)rd16(p) * scale; p += 2; return v; }
    case 3: { float v = (float)(int16_t)rd16(p) * scale; p += 2; return v; }
    case 4: { uint32_t u = rd32(p); p += 4; float f; memcpy(&f, &u, 4); return f; }
    default: return 0;
    }
}
static inline uint32_t comp_size(uint32_t fmt) { static const uint32_t s[8] = {1, 1, 2, 2, 4, 0, 0, 0}; return s[fmt & 7]; }

// color as 0xRRGGBBAA
static uint32_t read_color(const uint8_t* p, uint32_t fmt) {
    switch (fmt) {
    case 0: { uint16_t v = rd16(p); uint32_t r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
              return (((r << 3) | (r >> 2)) << 24) | (((g << 2) | (g >> 4)) << 16) | (((b << 3) | (b >> 2)) << 8) | 0xFF; }
    case 1: case 2: return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | 0xFF;
    case 3: { uint16_t v = rd16(p);
              return ((((v >> 12) & 15) * 17) << 24) | ((((v >> 8) & 15) * 17) << 16) | ((((v >> 4) & 15) * 17) << 8) | ((v & 15) * 17); }
    case 4: { uint32_t v = ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
              auto e = [](uint32_t x) { return (x << 2) | (x >> 4); };
              return (e((v >> 18) & 63) << 24) | (e((v >> 12) & 63) << 16) | (e((v >> 6) & 63) << 8) | e(v & 63); }
    case 5: return rd32(p);
    }
    return 0xFFFFFFFF;
}
static uint32_t color_size(uint32_t fmt) { static const uint32_t s[8] = {2, 3, 4, 2, 3, 4, 4, 4}; return s[fmt & 7]; }

struct InVertex {
    // Left uninitialised on purpose, as GpuVertex is: the frame's input vertices are grown
    // with resize() and every field is written by decode_vertex straight after.
    InVertex() {}
    uint32_t pos_idx;             // the position's array index, for GCN_VTXLOG
    float pos[3];
    float nrm[3], bin[3], tan[3];
    uint32_t col[2];
    float tex[8][2];
    uint8_t pnmtx;
    uint8_t texmtx[8];
};

// Reads `N` components of one format into floats, exactly as read_comp would, one
// specialisation per format and count. Which one an attribute uses is fixed by the vertex
// layout, so it is chosen once per layout (make_layout) rather than switched on for every
// component of every vertex -- the decode is the largest thing left on the guest thread.
using CompReader = void (*)(const uint8_t* q, float* dst, float scale);
template <uint32_t FMT>
static inline float read_one(const uint8_t* q, float scale) {
    if constexpr (FMT == 0) return (float)q[0] * scale;
    else if constexpr (FMT == 1) return (float)(int8_t)q[0] * scale;
    else if constexpr (FMT == 2) { uint16_t v; memcpy(&v, q, 2); return (float)GCN_BSWAP16(v) * scale; }
    else if constexpr (FMT == 3) { uint16_t v; memcpy(&v, q, 2); return (float)(int16_t)GCN_BSWAP16(v) * scale; }
    else if constexpr (FMT == 4) { uint32_t v; memcpy(&v, q, 4); v = GCN_BSWAP32(v); float f; memcpy(&f, &v, 4); return f; }
    else return 0.0f;
}
template <uint32_t FMT, int N>
static void read_n(const uint8_t* q, float* dst, float scale) {
    constexpr uint32_t sz = FMT == 4 ? 4 : FMT >= 2 && FMT <= 3 ? 2 : FMT <= 1 ? 1 : 0;
    for (int i = 0; i < N; i++) dst[i] = read_one<FMT>(q + i * sz, scale);
}
template <int N>
static CompReader reader_for(uint32_t fmt) {
    switch (fmt) {
    case 0: return read_n<0, N>;
    case 1: return read_n<1, N>;
    case 2: return read_n<2, N>;
    case 3: return read_n<3, N>;
    case 4: return read_n<4, N>;
    default: return read_n<5, N>;
    }
}
static CompReader reader_for_count(uint32_t fmt, uint32_t n) {
    return n == 1 ? reader_for<1>(fmt) : n == 2 ? reader_for<2>(fmt) : reader_for<3>(fmt);
}

struct Layout {
    uint32_t pnmtx, texmtx;       // presence bits
    uint32_t pos_desc, pos_fmt, pos_cnt; float pos_scale;
    uint32_t nrm_desc, nrm_fmt; bool nbt, idx3; float nrm_scale;
    uint32_t col_desc[2], col_fmt[2];
    uint32_t tex_desc[8], tex_fmt[8], tex_cnt[8]; float tex_scale[8];
    // Resolved from the above by make_layout: see CompReader.
    CompReader pos_rd, nrm_rd, tex_rd[8];
    uint32_t pos_size, nrm_csz, col_size[2], tex_size[8];
    uint32_t tex_used;            // bit t: texcoord t present
    // Where each attribute is in a vertex's record, and the record's size: every vertex of
    // a draw has the same layout, so decode_draw reads each attribute for all of a draw's
    // vertices in one loop at a fixed stride.
    uint32_t off_pnmtx, off_texmtx[8], off_pos, off_nrm, off_col[2], off_tex[8], vsize;
};

static Layout make_layout(int vat) {
    const uint32_t* cp = g_state.cp;
    uint32_t lo = cp[0x50], hi = cp[0x60], a = cp[0x70 + vat], b = cp[0x80 + vat], c = cp[0x90 + vat];
    Layout L{};
    L.pnmtx = lo & 1;
    L.texmtx = (lo >> 1) & 0xFF;
    L.pos_desc = (lo >> 9) & 3; L.pos_cnt = (a & 1) ? 3 : 2; L.pos_fmt = (a >> 1) & 7;
    L.pos_scale = 1.0f / (float)(1u << ((a >> 4) & 31));
    L.nrm_desc = (lo >> 11) & 3; L.nbt = (a >> 9) & 1; L.nrm_fmt = (a >> 10) & 7; L.idx3 = (a >> 31) & 1;
    L.nrm_scale = (L.nrm_fmt == 1 || L.nrm_fmt == 0) ? 1.0f / 64 : (L.nrm_fmt == 4 ? 1.0f : 1.0f / 16384);
    L.col_desc[0] = (lo >> 13) & 3; L.col_fmt[0] = (a >> 14) & 7;
    L.col_desc[1] = (lo >> 15) & 3; L.col_fmt[1] = (a >> 18) & 7;
    // GCN_VATLOG=1: each vertex layout as it is built (VCD and VAT), for reading a draw's
    // vertex data against the format it was decoded with.
    static const bool vatlog = getenv("GCN_VATLOG") != nullptr;
    if (vatlog)
        fprintf(stderr, "[vat] vat%d vcd=%08X/%08X A=%08X B=%08X C=%08X pos desc=%u cnt=%u fmt=%u nrm desc=%u fmt=%u col0 desc=%u fmt=%u col1 desc=%u fmt=%u\n", vat, lo, hi, a, b, c,
                L.pos_desc, L.pos_cnt, L.pos_fmt, L.nrm_desc, L.nrm_fmt, L.col_desc[0], L.col_fmt[0], L.col_desc[1], L.col_fmt[1]);
    uint32_t tc[8] = {(a >> 21) & 1, b & 1, (b >> 9) & 1, (b >> 18) & 1, (b >> 27) & 1, (c >> 5) & 1, (c >> 14) & 1, (c >> 23) & 1};
    uint32_t tf[8] = {(a >> 22) & 7, (b >> 1) & 7, (b >> 10) & 7, (b >> 19) & 7, (b >> 28) & 7, (c >> 6) & 7, (c >> 15) & 7, (c >> 24) & 7};
    uint32_t ts[8] = {(a >> 25) & 31, (b >> 4) & 31, (b >> 13) & 31, (b >> 22) & 31, c & 31, (c >> 9) & 31, (c >> 18) & 31, (c >> 27) & 31};
    for (int i = 0; i < 8; i++) {
        L.tex_desc[i] = (hi >> (2 * i)) & 3;
        L.tex_cnt[i] = tc[i] ? 2 : 1;
        L.tex_fmt[i] = tf[i];
        L.tex_scale[i] = 1.0f / (float)(1u << ts[i]);
    }
    L.pos_rd = reader_for_count(L.pos_fmt, L.pos_cnt);
    L.pos_size = L.pos_cnt * comp_size(L.pos_fmt);
    L.nrm_rd = reader_for_count(L.nrm_fmt, 3);
    L.nrm_csz = comp_size(L.nrm_fmt);
    for (int ci = 0; ci < 2; ci++) L.col_size[ci] = color_size(L.col_fmt[ci]);
    L.tex_used = 0;
    for (int i = 0; i < 8; i++) {
        L.tex_rd[i] = reader_for_count(L.tex_fmt[i], L.tex_cnt[i]);
        L.tex_size[i] = L.tex_cnt[i] * comp_size(L.tex_fmt[i]);
        if (L.tex_desc[i]) L.tex_used |= 1u << i;
    }
    // The record, in the order decode_vertex reads it.
    auto attr_bytes = [](uint32_t desc, uint32_t direct) { return desc == 1 ? direct : desc == 2 ? 1u : desc == 3 ? 2u : 0u; };
    uint32_t o = 0;
    L.off_pnmtx = o; o += L.pnmtx;
    for (int i = 0; i < 8; i++) { L.off_texmtx[i] = o; if (L.texmtx & (1u << i)) o++; }
    L.off_pos = o; o += attr_bytes(L.pos_desc, L.pos_size);
    L.off_nrm = o;
    if (L.nrm_desc) {
        if (L.nbt && L.idx3 && L.nrm_desc != 1) o += 3 * attr_bytes(L.nrm_desc, 0);
        else o += attr_bytes(L.nrm_desc, (L.nbt ? 9 : 3) * L.nrm_csz);
    }
    for (int ci = 0; ci < 2; ci++) { L.off_col[ci] = o; o += attr_bytes(L.col_desc[ci], L.col_size[ci]); }
    for (int i = 0; i < 8; i++) { L.off_tex[i] = o; o += attr_bytes(L.tex_desc[i], L.tex_size[i]); }
    L.vsize = o;
    return L;
}

// Layouts come from the CP registers only, which the game sets per model rather than
// per draw, so they are cached against State::cp_gen.
static Layout g_layouts[8];
static uint32_t g_layouts_valid, g_layouts_gen;

static const Layout& layout_for(int vat) {
    if (g_layouts_gen != g_state.cp_gen) {
        g_layouts_valid = 0;
        g_layouts_gen = g_state.cp_gen;
    }
    if (!(g_layouts_valid & (1u << vat))) {
        g_layouts[vat] = make_layout(vat);
        g_layouts_valid |= 1u << vat;
    }
    return g_layouts[vat];
}

// Resolve an attribute pointer: direct data or indexed array element.
static const uint8_t* attr_ptr(const uint8_t*& p, uint32_t desc, int array, uint32_t direct_size, uint32_t* idx_out = nullptr) {
    if (desc == 1) { const uint8_t* r = p; p += direct_size; if (idx_out) *idx_out = ~0u; return r; }
    uint32_t idx;
    if (desc == 2) idx = *p++;
    else { idx = rd16(p); p += 2; }
    if (idx_out) *idx_out = idx;
    uint32_t base = g_state.cp[0xA0 + array], stride = g_state.cp[0xB0 + array];
    return phys_ptr(base + idx * stride);
}

// The matrix indices a vertex that does not carry its own falls back to. XF registers,
// so they belong to the per-draw plan rather than to the CP-derived Layout.
static uint8_t g_defpnmtx, g_deftex[8];

// The normal, binormal and tangent the transform unit keeps from the last vertex that
// carried them, as Dolphin has it, for a vertex without them. They were left
// uninitialised, and an emboss texgen offset its coordinate by whatever the memory held --
// bright streaks of a bump-mapped hull's own texture crawling over it.
// Saved at the end of each draw (draw_impl) rather than after every vertex: a draw's layout
// either carries them, and none of its vertices reads these, or does not, and none writes
// them. Copied per vertex, the copy read back floats the reader had just stored one at a
// time, which a core cannot forward to a wider load; waiting for them to land was a tenth
// of the front end's time in a scene of skinned models.
static float g_last_nrm[3] = {0, 0, 1}, g_last_bin[3] = {0, 0, 0}, g_last_tan[3] = {0, 0, 0};

static void decode_vertex(const Layout& L, const uint8_t*& p, InVertex& v) {
    v.pnmtx = L.pnmtx ? *p++ : g_defpnmtx;
    memcpy(v.texmtx, g_deftex, sizeof(v.texmtx));
    if (L.texmtx)
        for (int i = 0; i < 8; i++)
            if (L.texmtx & (1u << i)) v.texmtx[i] = *p++;
    v.pos_idx = ~0u;
    if (L.pos_desc) {
        const uint8_t* q = attr_ptr(p, L.pos_desc, 0, L.pos_size, &v.pos_idx);
        v.pos[2] = 0.0f;
        L.pos_rd(q, v.pos, L.pos_scale);
    }
    // A vertex without a normal, or with a normal but no binormal and tangent, has the
    // last ones loaded: see g_last_nrm.
    if (!L.nrm_desc) memcpy(v.nrm, g_last_nrm, sizeof(v.nrm));
    if (!L.nrm_desc || !L.nbt) { memcpy(v.bin, g_last_bin, sizeof(v.bin)); memcpy(v.tan, g_last_tan, sizeof(v.tan)); }
    if (L.nrm_desc) {
        const uint32_t csz = L.nrm_csz;
        if (L.nbt && L.idx3 && L.nrm_desc != 1) {
            float* dst[3] = {v.nrm, v.bin, v.tan};
            for (int k = 0; k < 3; k++) {
                const uint8_t* q = attr_ptr(p, L.nrm_desc, 1, 0);
                L.nrm_rd(q + k * 3 * csz, dst[k], L.nrm_scale);
            }
        } else {
            const uint8_t* q = attr_ptr(p, L.nrm_desc, 1, (L.nbt ? 9 : 3) * csz);
            L.nrm_rd(q, v.nrm, L.nrm_scale);
            if (L.nbt) {
                L.nrm_rd(q + 3 * csz, v.bin, L.nrm_scale);
                L.nrm_rd(q + 6 * csz, v.tan, L.nrm_scale);
            }
        }
    }
    for (int ci = 0; ci < 2; ci++) {
        if (!L.col_desc[ci]) { v.col[ci] = 0xFFFFFFFF; continue; }
        const uint8_t* q = attr_ptr(p, L.col_desc[ci], 2 + ci, L.col_size[ci]);
        v.col[ci] = read_color(q, L.col_fmt[ci]);
    }
    // Texcoords absent from the layout are zero; each present one is read in one call.
    memset(v.tex, 0, sizeof(v.tex));
    for (uint32_t used = L.tex_used; used; used &= used - 1) {
        const int t = (int)GCN_CTZ32(used);
        const uint8_t* q = attr_ptr(p, L.tex_desc[t], 4 + t, L.tex_size[t]);
        L.tex_rd[t](q, v.tex[t], L.tex_scale[t]);
    }
}

// A draw's vertices an attribute at a time. Every vertex of a draw has the same record
// layout (Layout::off_*, vsize), so each attribute is one loop over the draw at a fixed
// stride, specialised on how it is given (direct, 8- or 16-bit index), its component
// format and count: no per-vertex call through a pointer or branch on the layout, which
// was most of the front end's time (decode_vertex and its readers, ~60% of the thread in a
// scene of 370k vertices a frame). The arithmetic is read_one's, so the result is
// decode_vertex's to the bit. GCN_DECODE_OLD=1 decodes a vertex at a time as before.
struct AttrPass {
    const uint8_t* rec;      // the draw's first record, at this attribute's offset
    uint32_t vsize, count;
    uint8_t* out;            // the first vertex decoded into: an InVertex, or a packed vertex
    uint32_t ostride;        // and the size of one (sizeof(InVertex), or packed_stride)
    uint32_t base, stride;   // the attribute's array (CP 0xA0 + n, 0xB0 + n)
    float scale;
    size_t field;            // byte offset of the destination in the vertex
    uint32_t src_add;        // bytes past the element's start (a normal's binormal, tangent)
    uint32_t fmt;            // a colour's format
};

template <uint32_t DESC>
static inline const uint8_t* attr_src(const uint8_t* r, const AttrPass& a, uint32_t& idx) {
    if constexpr (DESC == 1) { idx = ~0u; return r; }
    else {
        idx = DESC == 2 ? (uint32_t)r[0] : (uint32_t)rd16(r);
        return phys_ptr(a.base + idx * a.stride);
    }
}

template <uint32_t DESC, uint32_t FMT, int N>
static void pass_floats(const AttrPass& a) {
    const uint8_t* r = a.rec;
    uint8_t* o = a.out + a.field;
    for (uint32_t i = 0; i < a.count; i++, r += a.vsize, o += a.ostride) {
        uint32_t idx;
        const uint8_t* q = attr_src<DESC>(r, a, idx) + a.src_add;
        read_n<FMT, N>(q, (float*)o, a.scale);
    }
}
template <uint32_t DESC, uint32_t FMT, int N>
static void pass_pos(const AttrPass& a) {
    const uint8_t* r = a.rec;
    for (uint32_t i = 0; i < a.count; i++, r += a.vsize) {
        InVertex& v = reinterpret_cast<InVertex*>(a.out)[i];
        const uint8_t* q = attr_src<DESC>(r, a, v.pos_idx);
        v.pos[2] = 0.0f;
        read_n<FMT, N>(q, v.pos, a.scale);
    }
}
// BYTES: stored as the GPU takes it, R G B A in memory (GpuVertex::col), rather than as
// read_color's 0xRRGGBBAA (InVertex::col).
template <uint32_t DESC, bool BYTES>
static void pass_color(const AttrPass& a) {
    // read_color switches on the format; a draw's is one, so the branch predicts.
    const uint8_t* r = a.rec;
    uint8_t* o = a.out + a.field;
    for (uint32_t i = 0; i < a.count; i++, r += a.vsize, o += a.ostride) {
        uint32_t idx;
        uint32_t c = read_color(attr_src<DESC>(r, a, idx), a.fmt);
        if constexpr (BYTES) c = GCN_BSWAP32(c);
        memcpy(o, &c, 4);
    }
}
template <bool BYTES>
static void color_pass(uint32_t desc, const AttrPass& a) {
    if (desc == 1) pass_color<1, BYTES>(a);
    else if (desc == 2) pass_color<2, BYTES>(a);
    else pass_color<3, BYTES>(a);
}

using Pass = void (*)(const AttrPass&);
template <uint32_t DESC, int N>
static Pass floats_for(uint32_t fmt) {
    switch (fmt) {
    case 0: return pass_floats<DESC, 0, N>;
    case 1: return pass_floats<DESC, 1, N>;
    case 2: return pass_floats<DESC, 2, N>;
    case 3: return pass_floats<DESC, 3, N>;
    case 4: return pass_floats<DESC, 4, N>;
    default: return pass_floats<DESC, 5, N>;
    }
}
template <int N>
static Pass floats_for(uint32_t desc, uint32_t fmt) {
    return desc == 1 ? floats_for<1, N>(fmt) : desc == 2 ? floats_for<2, N>(fmt) : floats_for<3, N>(fmt);
}
template <uint32_t DESC, int N>
static Pass pos_for(uint32_t fmt) {
    switch (fmt) {
    case 0: return pass_pos<DESC, 0, N>;
    case 1: return pass_pos<DESC, 1, N>;
    case 2: return pass_pos<DESC, 2, N>;
    case 3: return pass_pos<DESC, 3, N>;
    case 4: return pass_pos<DESC, 4, N>;
    default: return pass_pos<DESC, 5, N>;
    }
}
static Pass pos_for(uint32_t desc, uint32_t fmt, uint32_t n) {
    if (n == 2) return desc == 1 ? pos_for<1, 2>(fmt) : desc == 2 ? pos_for<2, 2>(fmt) : pos_for<3, 2>(fmt);
    return desc == 1 ? pos_for<1, 3>(fmt) : desc == 2 ? pos_for<2, 3>(fmt) : pos_for<3, 3>(fmt);
}

// What the draw's texgens will read of a vertex that its layout does not carry. A vertex
// record is ~150 bytes, and a frame of 370k vertices wrote and read it all: zeroing all
// eight texture coordinates and copying the last binormal and tangent into every vertex was
// more than half of each record's bytes, for coordinates no texgen read. tex_zero has bit k
// for a coordinate a regular texgen takes as its input row (5 + k) that the layout lacks;
// bt is whether any texgen reads the binormal or tangent (rows 3 and 4, or an emboss).
struct DecodeNeeds { uint32_t tex_zero; bool bt; };
static DecodeNeeds decode_needs(const Layout& L) {
    DecodeNeeds n{0, false};
    const uint32_t ntex = g_state.xf_regs[0x3F] & 15;
    for (uint32_t t = 0; t < ntex && t < 8; t++) {
        const uint32_t info = g_state.xf_regs[0x40 + t];
        const uint32_t type = (info >> 4) & 7, row = (info >> 7) & 31;
        if (type == 1) n.bt = true;
        if (type == 0 && (row == 3 || row == 4)) n.bt = true;
        if (type == 0 && row >= 5 && row <= 12 && !(L.tex_used & (1u << (row - 5)))) n.tex_zero |= 1u << (row - 5);
    }
    return n;
}

// What decode_draw reads besides the vertex records, captured when the draw is made so it
// can decode later on another thread (see the deferred decode below).
struct DecodeCtx {
    uint32_t arr[32];                 // CP 0xA0..0xAF array bases, 0xB0..0xBF strides
    uint8_t defpnmtx, deftex[8];
    float last_nrm[3], last_bin[3], last_tan[3];
    DecodeNeeds need;
};
static DecodeCtx decode_ctx(const Layout& L) {
    DecodeCtx c;
    memcpy(c.arr, &g_state.cp[0xA0], sizeof(c.arr));
    c.defpnmtx = g_defpnmtx;
    memcpy(c.deftex, g_deftex, sizeof(c.deftex));
    memcpy(c.last_nrm, g_last_nrm, sizeof(c.last_nrm));
    memcpy(c.last_bin, g_last_bin, sizeof(c.last_bin));
    memcpy(c.last_tan, g_last_tan, sizeof(c.last_tan));
    c.need = decode_needs(L);
    return c;
}

static void decode_draw(const Layout& L, const uint8_t* data, uint32_t count, InVertex* out, const DecodeCtx& ctx) {
    const DecodeNeeds need = ctx.need;
    auto cpa = [&](uint32_t reg) { return ctx.arr[reg - 0xA0]; };
    auto pass = [&](uint32_t off, int array, float scale, size_t field, uint32_t src_add) {
        return AttrPass{data + off, L.vsize, count, reinterpret_cast<uint8_t*>(out), (uint32_t)sizeof(InVertex),
                        cpa(0xA0 + array), cpa(0xB0 + array), scale, field, src_add, 0};
    };
    // Matrix indices.
    for (uint32_t i = 0; i < count; i++) {
        InVertex& v = out[i];
        const uint8_t* r = data + (size_t)i * L.vsize;
        v.pnmtx = L.pnmtx ? r[L.off_pnmtx] : ctx.defpnmtx;
        memcpy(v.texmtx, ctx.deftex, sizeof(v.texmtx));
        if (L.texmtx)
            for (int t = 0; t < 8; t++)
                if (L.texmtx & (1u << t)) v.texmtx[t] = r[L.off_texmtx[t]];
        if (!L.pos_desc) v.pos_idx = ~0u;
        // A vertex without a normal, or with a normal but no binormal and tangent, has the
        // last ones loaded: see g_last_nrm.
        if (!L.nrm_desc) memcpy(v.nrm, ctx.last_nrm, sizeof(v.nrm));
        if (need.bt && (!L.nrm_desc || !L.nbt)) { memcpy(v.bin, ctx.last_bin, sizeof(v.bin)); memcpy(v.tan, ctx.last_tan, sizeof(v.tan)); }
        for (int ci = 0; ci < 2; ci++)
            if (!L.col_desc[ci]) v.col[ci] = 0xFFFFFFFF;
        for (uint32_t z = need.tex_zero; z; z &= z - 1) {
            const int t = (int)GCN_CTZ32(z);
            v.tex[t][0] = v.tex[t][1] = 0.0f;
        }
    }
    if (L.pos_desc) pos_for(L.pos_desc, L.pos_fmt, L.pos_cnt)(pass(L.off_pos, 0, L.pos_scale, 0, 0));
    if (L.nrm_desc) {
        const uint32_t csz = L.nrm_csz;
        const size_t f[3] = {offsetof(InVertex, nrm), offsetof(InVertex, bin), offsetof(InVertex, tan)};
        const Pass nrm = floats_for<3>(L.nrm_desc, L.nrm_fmt);
        if (L.nbt && L.idx3 && L.nrm_desc != 1) {
            const uint32_t ib = L.nrm_desc == 2 ? 1 : 2;
            for (int k = 0; k < 3; k++) nrm(pass(L.off_nrm + k * ib, 1, L.nrm_scale, f[k], k * 3 * csz));
        } else {
            nrm(pass(L.off_nrm, 1, L.nrm_scale, f[0], 0));
            if (L.nbt) {
                nrm(pass(L.off_nrm, 1, L.nrm_scale, f[1], 3 * csz));
                nrm(pass(L.off_nrm, 1, L.nrm_scale, f[2], 6 * csz));
            }
        }
    }
    for (int ci = 0; ci < 2; ci++) {
        if (!L.col_desc[ci]) continue;
        AttrPass a = pass(L.off_col[ci], 2 + ci, 1.0f, offsetof(InVertex, col) + ci * sizeof(uint32_t), 0);
        a.fmt = L.col_fmt[ci];
        color_pass<false>(L.col_desc[ci], a);
    }
    for (uint32_t used = L.tex_used; used; used &= used - 1) {
        const int t = (int)GCN_CTZ32(used);
        const Pass tp = L.tex_cnt[t] == 1 ? floats_for<1>(L.tex_desc[t], L.tex_fmt[t]) : floats_for<2>(L.tex_desc[t], L.tex_fmt[t]);
        tp(pass(L.off_tex[t], 4 + t, L.tex_scale[t], offsetof(InVertex, tex) + t * 2 * sizeof(float), 0));
        if (L.tex_cnt[t] == 1)
            for (uint32_t i = 0; i < count; i++) out[i].tex[t][1] = 0.0f;
    }
}

// ---------------------------------------------------------------------------
// Decoding straight into the packed vertex
//
// A draw transformed on the GPU (gpu_xf_rule) whose texgens are generated there too, or
// that has none, needs nothing of the CPU per vertex but its lit normal: its packed vertex
// (Batch::packed) is the position as decoded, the vertex's own colours (or white, with no
// channel), the normal, and each texgen's input row. Decoded into a 136-byte InVertex and
// then copied out by the transform threads, each vertex was written and read three times
// over: filling the InVertex's defaults alone was a fifth of the front end's busy time in a
// scene of display lists. So such a draw is decoded into its packed vertices directly --
// at draw time, or with the deferred decode -- and the transform threads only turn a lit
// draw's normals into view space where they lie (transform_draw). Every field is what
// transform_vertex writes, from the same reads in the same arithmetic, so the vertices are
// the same bytes. GCN_PACKED_DECODE=0 decodes every draw into InVertex as before.
// ---------------------------------------------------------------------------
// What decode_packed writes besides the attributes, captured with the draw (draw_impl):
// whether the GPU lights it (gpu_lit_rule), and the texgens' input rows and forms.
struct PackedPlan {
    bool lit;
    uint8_t ntex;
    uint8_t row[8], form[8];
};
static PackedPlan packed_plan(bool lit) {
    PackedPlan pp{};
    pp.lit = lit;
    pp.ntex = (uint8_t)(g_state.xf_regs[0x3F] & 15);
    for (uint32_t t = 0; t < 8; t++) {
        const uint32_t info = g_state.xf_regs[0x40 + t];
        pp.row[t] = (uint8_t)((info >> 7) & 31);
        pp.form[t] = (uint8_t)((info >> 2) & 1);
    }
    return pp;
}

// The constant part of every vertex, copied whole at the stride's fixed size before the
// attribute passes write over theirs.
template <uint32_t S>
static void fill_packed(uint8_t* out, uint32_t count, const uint8_t* tpl) {
    for (uint32_t i = 0; i < count; i++, out += S) memcpy(out, tpl, S);
}
using PackedFill = void (*)(uint8_t*, uint32_t, const uint8_t*);
static const PackedFill kPackedFill[9] = {
    fill_packed<packed_stride(0)>, fill_packed<packed_stride(1)>, fill_packed<packed_stride(2)>,
    fill_packed<packed_stride(3)>, fill_packed<packed_stride(4)>, fill_packed<packed_stride(5)>,
    fill_packed<packed_stride(6)>, fill_packed<packed_stride(7)>, fill_packed<packed_stride(8)>,
};

// `out` is the draw's first packed vertex, `stride` its packed_stride. What it writes, as
// transform_vertex would for a draw with gpu_xf and its texgens on the GPU: the model-space
// position; the colours as read, or white for an absent one, if lit, else white; the
// normal as read if lit (transform_draw takes it to view space), (0, 0, 1) if lit without
// one, else zero; then each texgen's input row, or (0, 0, 1) past the XF's count.
static void decode_packed(const Layout& L, const uint8_t* data, uint32_t count, uint8_t* out, uint32_t stride,
                          const DecodeCtx& ctx, const PackedPlan& pp) {
    const uint32_t nout = (stride - kPackedHead) / 12;
    auto pass = [&](uint32_t off, int array, float scale, size_t field, uint32_t src_add) {
        return AttrPass{data + off, L.vsize, count, out, stride, ctx.arr[array], ctx.arr[16 + array], scale, field, src_add, 0};
    };
    alignas(16) float tpl[packed_stride(8) / 4];
    memset(tpl, 0, sizeof(tpl));
    uint8_t* const tb = reinterpret_cast<uint8_t*>(tpl);
    const uint32_t kCol = offsetof(GpuVertex, col), kNrm = offsetof(GpuVertex, nrm);
    if (!pp.lit) {
        memset(tb + kCol, 0xFF, 8);
    } else {
        for (int ci = 0; ci < 2; ci++)
            if (!L.col_desc[ci]) memset(tb + kCol + 4 * ci, 0xFF, 4);
        if (!L.nrm_desc) tpl[kNrm / 4 + 2] = 1.0f;
    }
    const uint32_t ngen = std::min<uint32_t>(nout, pp.ntex);
    for (uint32_t t = 0; t < nout; t++) {
        float* o3 = tpl + kPackedHead / 4 + 3 * t;
        o3[2] = 1.0f;
        if (t >= ngen) continue;
        const uint32_t row = pp.row[t];
        const float* c = nullptr;
        if (row == 0 && L.pos_cnt == 2) o3[2] = 0.0f;   // decoded as (x, y, 0)
        if (row == 1 && !L.nrm_desc) c = ctx.last_nrm;
        if ((row == 3 || row == 4) && (!L.nrm_desc || !L.nbt)) c = row == 3 ? ctx.last_bin : ctx.last_tan;
        if (c) { o3[0] = c[0]; o3[1] = c[1]; o3[2] = c[2]; }
        if (pp.form[t] == 0) o3[2] = 1.0f;   // AB11
    }
    kPackedFill[nout](out, count, tb);

    if (L.pos_desc)
        (L.pos_cnt == 2 ? floats_for<2>(L.pos_desc, L.pos_fmt) : floats_for<3>(L.pos_desc, L.pos_fmt))(pass(L.off_pos, 0, L.pos_scale, 0, 0));
    if (pp.lit) {
        for (int ci = 0; ci < 2; ci++) {
            if (!L.col_desc[ci]) continue;
            AttrPass a = pass(L.off_col[ci], 2 + ci, 1.0f, kCol + 4 * ci, 0);
            a.fmt = L.col_fmt[ci];
            color_pass<true>(L.col_desc[ci], a);
        }
        if (L.nrm_desc) floats_for<3>(L.nrm_desc, L.nrm_fmt)(pass(L.off_nrm, 1, L.nrm_scale, kNrm, 0));
    }
    for (uint32_t t = 0; t < ngen; t++) {
        const uint32_t row = pp.row[t], field = kPackedHead + 12 * t;
        const bool three = pp.form[t] != 0;   // AB11 reads two components and puts 1 in the third
        if (row == 0 && L.pos_desc) {
            const bool n3 = three && L.pos_cnt == 3;
            (n3 ? floats_for<3>(L.pos_desc, L.pos_fmt) : floats_for<2>(L.pos_desc, L.pos_fmt))(pass(L.off_pos, 0, L.pos_scale, field, 0));
        } else if (row == 1 && L.nrm_desc) {
            (three ? floats_for<3>(L.nrm_desc, L.nrm_fmt) : floats_for<2>(L.nrm_desc, L.nrm_fmt))(pass(L.off_nrm, 1, L.nrm_scale, field, 0));
        } else if ((row == 3 || row == 4) && L.nrm_desc && L.nbt) {
            const uint32_t k = row - 2, csz = L.nrm_csz;   // 1 binormal, 2 tangent
            const Pass rd = three ? floats_for<3>(L.nrm_desc, L.nrm_fmt) : floats_for<2>(L.nrm_desc, L.nrm_fmt);
            if (L.idx3 && L.nrm_desc != 1) rd(pass(L.off_nrm + k * (L.nrm_desc == 2 ? 1 : 2), 1, L.nrm_scale, field, k * 3 * csz));
            else rd(pass(L.off_nrm, 1, L.nrm_scale, field, k * 3 * csz));
        } else if (row >= 5 && row <= 12 && (L.tex_used & (1u << (row - 5)))) {
            const uint32_t k = row - 5;
            const Pass tp = L.tex_cnt[k] == 1 ? floats_for<1>(L.tex_desc[k], L.tex_fmt[k]) : floats_for<2>(L.tex_desc[k], L.tex_fmt[k]);
            tp(pass(L.off_tex[k], 4 + (int)k, L.tex_scale[k], field, 0));
        }
    }
}

static bool packed_decode_on() {
    // GCN_LIGHTLOG reads every vertex's decoded colours (transform_draw).
    static const bool on = !(getenv("GCN_PACKED_DECODE") && atoi(getenv("GCN_PACKED_DECODE")) == 0) &&
                           !getenv("GCN_LIGHTLOG");
    return on;
}

// ---------------------------------------------------------------------------
// Vertex decode on the GPU
//
// Decoded straight into the packed vertex, a frame of display lists was still 368,000
// vertices of 48 bytes or so that the decode pool wrote (0.6 of a core) and the renderer
// copied into the GL's buffer (17.6 MB a frame), from a few bytes of records each and the
// arrays they index. So a draw the packed decode would take is now given to the vertex
// shader as those bytes: its records go into Batch::raw as the command stream carried
// them, and at each flush of the deferred decode, when the CPU's decode would have read
// them, the parts of the vertex arrays the flush's draws index are copied in after them --
// per array, the span from the lowest index any of its draws reads to the highest, the
// spans that touch or overlap merged into one copy. The shader fetches each attribute byte
// by byte from a buffer texture over Batch::raw, by the descriptor its command names
// (DecodeDesc), and works it out as decode_packed does: byte order, format and count, the
// fraction shift, the default rows and what a vertex inherits. An 8- or 16-bit integer
// converted to a float is exact and so is the power of two that scales it; a float is its
// own bits; a colour's eight-bit channels become floats through a table the GPU reads as it
// reads an 8-bit normalised attribute. So every value is what the packed vertex held.
//
// A lit draw's normal was turned into view space on the CPU and normalised there, and an
// ordinary GLSL sqrt and division round differently. The shader makes the same three dot
// products in the same order, then a square root and a reciprocal each corrected to the
// nearest float by testing the midpoints beside it in 64-bit integers, where the products
// that decide it are exact (gx_nrm_exact). That needs GL_ARB_gpu_shader5; without it
// (set_gpu_decode level 1) such a draw stays on the CPU.
//
// What the CPU still decodes of such a draw: its first and last vertices at draw time, as
// for every draw (their matrix index, the normal the next draw inherits), and the
// model-space position of its first vertex and last four, which the transform threads take
// to view space for the flat pass's z freeze plane -- read from Batch::raw after the flush,
// by the same arithmetic (dec_position). GCN_GPU_DECODE=0 decodes every draw on the CPU.
// ---------------------------------------------------------------------------
static std::atomic<int> g_gpu_dec{0};
void set_gpu_decode(int level) { g_gpu_dec.store(level, std::memory_order_relaxed); }
static int gpu_decode_level() {
    static const bool off = getenv("GCN_GPU_DECODE") && atoi(getenv("GCN_GPU_DECODE")) == 0;
    return off ? 0 : g_gpu_dec.load(std::memory_order_relaxed);
}
// Past this much of Batch::raw a frame's further draws are decoded on the CPU: the renderer
// takes the decode only with a buffer texture of at least four times as many bytes, which
// leaves room behind it for the arrays a flush copies.
static constexpr size_t kRawMax = 32u << 20;

// The fraction shift a component scale (1 / 2^shift) stands for.
static inline uint32_t scale_shift(float scale) {
    uint32_t u;
    memcpy(&u, &scale, 4);
    return 127u - ((u >> 23) & 0xFF);
}
static inline int32_t dec_spec(uint32_t desc, uint32_t off, uint32_t fmt, uint32_t cnt, uint32_t shift, uint32_t stride, bool idx3) {
    return (int32_t)(desc | (off & 255) << 2 | (fmt & 7) << 10 | (cnt & 3) << 13 | (shift & 31) << 15 | (stride & 255) << 20 |
                     (uint32_t)idx3 << 28);
}

// What the front end keeps of a draw decoded on the GPU until its flush: where its records
// are, and each index in them that reads an array (the element's bytes from lo to hi past
// its start), with the lowest and highest index found (dec_scan).
struct DecRead {
    uint32_t off, bytes;     // the index in the record: offset, 1 or 2 bytes
    uint32_t base, stride;   // the array, as the CP registers had it
    uint32_t lo, hi;
    uint32_t mn, mx;
};
struct DecDraw {
    uint32_t desc;           // Batch::decs, the command's descriptor
    uint32_t part;           // Batch::decparts, the draw's part of it
    uint32_t rec, count, vsize;
    uint32_t nread;
    DecRead read[14];
};
static std::vector<DecDraw> g_dec_draws;

// A draw's descriptor (see DecodeDesc), its array bases still the guest's -- decode_flush
// puts in where it copies them -- and the reads decode_flush scans. `nout` is the number of
// texture coordinates its vertex has (its state's), as for decode_packed. As there, only what
// the vertex is given is described: the colours of a lit draw, the normal of one or of a
// texgen that reads it, and the coordinates a texgen reads.
static void dec_describe(const Layout& L, const DecodeCtx& ctx, const PackedPlan& pp, uint32_t nout, uint8_t pnmtx,
                         DecodeDesc& D, DecDraw& dd) {
    memset(&D, 0, sizeof(D));
    dd.nread = 0;
    const uint32_t ngen = std::min<uint32_t>(nout, pp.ntex);
    uint32_t need = 0;   // a bit per attribute, kDecPos...
    bool last = false;
    for (uint32_t t = 0; t < ngen; t++) {
        const uint32_t row = pp.row[t];
        const bool three = pp.form[t] != 0;   // AB11 reads two components and puts 1 in the third
        uint32_t n = 0, sel = 0;
        bool read = false;
        if (row == 0 && L.pos_desc) {
            read = true;
            n = three && L.pos_cnt == 3 ? 3 : 2;
        } else if (row == 1 && L.nrm_desc) {
            read = true;
            n = three ? 3 : 2;
            need |= 1u << kDecNrm;
        } else if ((row == 3 || row == 4) && L.nrm_desc && L.nbt) {
            read = true;
            n = three ? 3 : 2;
            need |= 1u << kDecNrm;
        } else if (row >= 5 && row <= 12 && (L.tex_used & (1u << (row - 5)))) {
            read = true;
            n = L.tex_cnt[row - 5];
            need |= 1u << (kDecTex0 + row - 5);
        }
        if (row == 1 && !L.nrm_desc) sel = 1;
        if ((row == 3 || row == 4) && (!L.nrm_desc || !L.nbt)) sel = row - 1;
        last |= sel != 0;
        const uint32_t code = (read ? row + 1 : 0) | n << 4 | (uint32_t)(row == 0 && L.pos_cnt == 2) << 6 | sel << 7 |
                              (uint32_t)(pp.form[t] == 0) << 9;
        D.w[28 + t / 3] |= (int32_t)(code << (10 * (t % 3)));
    }
    if (pp.lit) {
        for (int ci = 0; ci < 2; ci++)
            if (L.col_desc[ci]) need |= 1u << (kDecCol0 + ci);
        if (L.nrm_desc) need |= 1u << kDecNrm;
    }
    if (L.pos_desc) need |= 1u << kDecPos;
    D.w[3] = (int32_t)((pp.lit ? kDecLit : 0) | ngen << 4);
    auto attr = [&](uint32_t a, uint32_t desc, uint32_t off, uint32_t fmt, uint32_t cnt, float scale, int array, bool idx3,
                    uint32_t esz) {
        if (!(need & (1u << a))) return;
        const uint32_t base = ctx.arr[array], stride = ctx.arr[16 + array] & 255;
        D.w[4 + 2 * a] = dec_spec(desc, off, fmt, cnt, scale_shift(scale), stride, idx3);
        if (desc < 2) return;
        D.w[5 + 2 * a] = (int32_t)base;
        const uint32_t ib = desc == 2 ? 1 : 2;
        for (uint32_t k = 0; k < (idx3 ? 3u : 1u); k++) dd.read[dd.nread++] = DecRead{off + k * ib, ib, base, stride, 0, esz, 0, 0};
    };
    attr(kDecPos, L.pos_desc, L.off_pos, L.pos_fmt, L.pos_cnt, L.pos_scale, 0, false, L.pos_size);
    const bool idx3 = L.nbt && L.idx3 && L.nrm_desc != 1;
    attr(kDecNrm, L.nrm_desc, L.off_nrm, L.nrm_fmt, 3, L.nrm_scale, 1, idx3, (L.nbt ? 9 : 3) * L.nrm_csz);
    for (uint32_t ci = 0; ci < 2; ci++)
        attr(kDecCol0 + ci, L.col_desc[ci], L.off_col[ci], L.col_fmt[ci], 0, 1.0f, 2 + (int)ci, false, L.col_size[ci]);
    for (uint32_t k = 0; k < 8; k++)
        attr(kDecTex0 + k, L.tex_desc[k], L.off_tex[k], L.tex_fmt[k], L.tex_cnt[k], L.tex_scale[k], 4 + (int)k, false, L.tex_size[k]);
    if (last) {
        memcpy(D.last, ctx.last_nrm, 12);
        memcpy(D.last + 3, ctx.last_bin, 12);
        memcpy(D.last + 6, ctx.last_tan, 12);
    }
    // The normal matrix the transform would have turned a lit normal into view space with:
    // the vertices' (one for every vertex of a GPU-transformed draw), from XF memory now.
    if (pp.lit && L.nrm_desc)
        for (uint32_t i = 0; i < 9; i++) D.nrm[i] = xf_f(kXfBase[XF_NRM] + (pnmtx & 31) * 3 + i);
}

// Whether two descriptors decode alike but for where their records start (w[0], w[2]) and
// where their arrays are (the bases, which are the guest's until dec_finish).
static bool dec_alike(const DecodeDesc& a, const DecodeDesc& b) {
    if (a.w[1] != b.w[1] || a.w[3] != b.w[3] || memcmp(a.w + 28, b.w + 28, 4 * sizeof(int32_t)) != 0) return false;
    for (uint32_t k = 0; k < kDecAttrs; k++)
        if (a.w[4 + 2 * k] != b.w[4 + 2 * k]) return false;
    return memcmp(a.last, b.last, sizeof(a.last)) == 0 && memcmp(a.nrm, b.nrm, sizeof(a.nrm)) == 0;
}

// The lowest and highest index each of a draw's reads finds in its records, from vertex
// `from` on (the vertices before it done by dec_scan_simd).
static void dec_scan_from(DecDraw& d, const uint8_t* raw, uint32_t from) {
    const uint8_t* const rec = raw + d.rec;
    const uint32_t vs = d.vsize, n = d.count;
    for (uint32_t k = 0; k < d.nread; k++) {
        DecRead& r = d.read[k];
        const uint8_t* q = rec + (size_t)from * vs + r.off;
        uint32_t mn = r.mn, mx = r.mx;
        if (r.bytes == 1) {
            for (uint32_t i = from; i < n; i++, q += vs) {
                const uint32_t v = q[0];
                mn = std::min(mn, v);
                mx = std::max(mx, v);
            }
        } else {
            for (uint32_t i = from; i < n; i++, q += vs) {
                const uint32_t v = rd16(q);
                mn = std::min(mn, v);
                mx = std::max(mx, v);
            }
        }
        r.mn = mn;
        r.mx = mx;
    }
}

// The same for a record of up to 16 bytes with up to eight reads, a vertex at a time: one
// load, a byte shuffle that puts each index in a 16-bit lane in the right byte order, and a
// minimum and maximum across all of them. Scalar, the scan was most of what the flush did --
// a load, a byte swap and two compares per index, four indices a vertex. Returns how many
// vertices it did: those whose 16 bytes lie inside Batch::raw (`size`).
#if defined(_M_X64) || defined(__x86_64__)
static bool has_sse41() {
#if defined(_MSC_VER)
    static const bool on = [] { int r[4]; __cpuid(r, 1); return ((r[2] >> 19) & 1) && ((r[2] >> 9) & 1); }();
#else
    static const bool on = __builtin_cpu_supports("sse4.1") && __builtin_cpu_supports("ssse3");
#endif
    return on;
}
#if !defined(_MSC_VER)
__attribute__((target("sse4.1")))
#endif
static uint32_t dec_scan_simd(DecDraw& d, const uint8_t* raw, size_t size) {
    if (d.vsize > 16 || d.nread > 8 || !has_sse41()) return 0;
    const size_t avail = size - d.rec;
    if (avail < 16) return 0;
    const uint32_t n = (uint32_t)std::min<size_t>(d.count, (avail - 16) / d.vsize + 1);
    alignas(16) uint8_t sel[16];
    memset(sel, 0x80, sizeof(sel));   // a zero byte
    for (uint32_t k = 0; k < d.nread; k++) {
        const DecRead& r = d.read[k];
        if (r.bytes == 2) {
            sel[2 * k] = (uint8_t)(r.off + 1);
            sel[2 * k + 1] = (uint8_t)r.off;
        } else {
            sel[2 * k] = (uint8_t)r.off;
        }
    }
    const __m128i mask = _mm_load_si128(reinterpret_cast<const __m128i*>(sel));
    __m128i mn0 = _mm_set1_epi16(-1), mx0 = _mm_setzero_si128(), mn1 = mn0, mx1 = mx0;
    const uint8_t* q = raw + d.rec;
    const size_t vs = d.vsize;
    uint32_t i = 0;
    for (; i + 1 < n; i += 2, q += 2 * vs) {
        const __m128i a = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(q)), mask);
        const __m128i b = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(q + vs)), mask);
        mn0 = _mm_min_epu16(mn0, a); mx0 = _mm_max_epu16(mx0, a);
        mn1 = _mm_min_epu16(mn1, b); mx1 = _mm_max_epu16(mx1, b);
    }
    if (i < n) {
        const __m128i a = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(q)), mask);
        mn0 = _mm_min_epu16(mn0, a); mx0 = _mm_max_epu16(mx0, a);
        i++;
    }
    alignas(16) uint16_t lo[8], hi[8];
    _mm_store_si128(reinterpret_cast<__m128i*>(lo), _mm_min_epu16(mn0, mn1));
    _mm_store_si128(reinterpret_cast<__m128i*>(hi), _mm_max_epu16(mx0, mx1));
    for (uint32_t k = 0; k < d.nread; k++) {
        d.read[k].mn = lo[k];
        d.read[k].mx = hi[k];
    }
    return i;
}
#else
static uint32_t dec_scan_simd(DecDraw&, const uint8_t*, size_t) { return 0; }
#endif

static void dec_scan(DecDraw& d, const uint8_t* raw, size_t size) {
    for (uint32_t k = 0; k < d.nread; k++) {
        d.read[k].mn = ~0u;
        d.read[k].mx = 0;
    }
    dec_scan_from(d, raw, dec_scan_simd(d, raw, size));
}

// A part of guest memory a flush copies into Batch::raw: from `src` (a guest physical
// address, before phys_ptr's mask) to Batch::raw[dst], `len` bytes.
struct DecCopy { uint64_t src; size_t dst, len; };
static std::vector<DecCopy> g_dec_copies;

// One copy, as phys_ptr reads: in pieces that wrap where its mask does.
static void dec_copy(const DecCopy& c, uint8_t* raw) {
    uint64_t a = c.src;
    size_t o = c.dst, left = c.len;
    while (left) {
        const uint32_t m = (uint32_t)a & 0x01FFFFFF;
        const size_t piece = std::min<size_t>(left, 0x02000000u - m);
        memcpy(raw + o, phys_ptr(m), piece);
        a += piece;
        o += piece;
        left -= piece;
    }
}

// The flush's arrays: each array's span over its draws' reads, the spans merged where they
// overlap or nearly touch, a copy into Batch::raw for each (in pieces of at most 64 KB, for
// the pool: g_dec_copies), and the descriptors' array bases put in as where the copies put
// each array's element 0.
static void dec_place(Batch& b) {
    struct Span { uint32_t base; uint64_t lo, hi; size_t region; };
    static std::vector<Span> spans;
    spans.clear();
    for (const DecDraw& d : g_dec_draws)
        for (uint32_t k = 0; k < d.nread; k++) {
            const DecRead& r = d.read[k];
            spans.push_back(Span{r.base, (uint64_t)r.base + (uint64_t)r.mn * r.stride + r.lo,
                                 (uint64_t)r.base + (uint64_t)r.mx * r.stride + r.hi, 0});
        }
    if (spans.empty()) return;
    // One span per array, by its base address.
    std::sort(spans.begin(), spans.end(), [](const Span& x, const Span& y) { return x.base < y.base; });
    size_t n = 0;
    for (size_t i = 0; i < spans.size(); i++) {
        if (n && spans[n - 1].base == spans[i].base) {
            spans[n - 1].lo = std::min(spans[n - 1].lo, spans[i].lo);
            spans[n - 1].hi = std::max(spans[n - 1].hi, spans[i].hi);
        } else {
            spans[n++] = spans[i];
        }
    }
    spans.resize(n);
    // The regions copied: the spans in address order, merged.
    static std::vector<uint32_t> order;
    order.resize(n);
    for (size_t i = 0; i < n; i++) order[i] = (uint32_t)i;
    std::sort(order.begin(), order.end(), [](uint32_t x, uint32_t y) { return spans[x].lo < spans[y].lo; });
    struct Region { uint64_t lo, hi; size_t dst; };
    static std::vector<Region> regions;
    regions.clear();
    for (uint32_t i : order) {
        Span& s = spans[i];
        if (!regions.empty() && s.lo <= regions.back().hi + 64) regions.back().hi = std::max(regions.back().hi, s.hi);
        else regions.push_back(Region{s.lo, s.hi, 0});
        s.region = regions.size() - 1;
    }
    size_t at = (b.raw.size() + 15) & ~(size_t)15;
    for (Region& r : regions) {
        r.dst = at;
        at += (size_t)(r.hi - r.lo);
    }
    b.raw.resize(at);
    for (const Region& r : regions)
        for (uint64_t lo = r.lo; lo < r.hi; lo += 65536)
            g_dec_copies.push_back(DecCopy{lo, r.dst + (size_t)(lo - r.lo), (size_t)std::min<uint64_t>(65536, r.hi - lo)});
    // Each part's arrays, now at their copies. The draws of one part come one after another,
    // so each is done once.
    const DecPart* done = nullptr;
    for (const DecDraw& d : g_dec_draws) {
        DecPart& P = b.decparts[d.part];
        if (&P == done) continue;
        done = &P;
        const DecodeDesc& D = b.decs[d.desc];
        for (uint32_t a = 0; a < kDecAttrs; a++) {
            if ((D.w[4 + 2 * a] & 3) < 2) continue;
            const uint32_t base = P.guest[a];
            const auto it = std::lower_bound(spans.begin(), spans.end(), base, [](const Span& x, uint32_t v) { return x.base < v; });
            const Region& r = regions[it->region];
            P.base[a] = (int32_t)((int64_t)r.dst + ((int64_t)base - (int64_t)r.lo));
        }
    }
}

// At the end of the batch, once every flush has placed its arrays: a command of one part has
// the part's bases put in its descriptor; one of several has its parts written into
// Batch::raw for the shader to choose between (see DecodeDesc).
static void dec_finish(Batch& b) {
    for (DecodeDesc& D : b.decs) {
        if (D.nparts == 1) {
            const DecPart& P = b.decparts[D.part0];
            for (uint32_t a = 0; a < kDecAttrs; a++)
                if ((D.w[4 + 2 * a] & 3) >= 2) D.w[5 + 2 * a] = P.base[a];
            continue;
        }
        uint32_t k = 0;
        uint32_t idx[kDecAttrs];
        for (uint32_t a = 0; a < kDecAttrs; a++)
            if ((D.w[4 + 2 * a] & 3) >= 2) {
                D.w[5 + 2 * a] = (int32_t)k;
                idx[k++] = a;
            }
        const size_t at = (b.raw.size() + 3) & ~(size_t)3;
        std::vector<int32_t> t;
        t.reserve(1 + (size_t)D.nparts * (2 + k));
        t.push_back((int32_t)D.nparts);
        for (uint32_t i = 0; i < D.nparts; i++) {
            const DecPart& P = b.decparts[D.part0 + i];
            t.push_back(P.vstart);
            t.push_back(P.rec);
            for (uint32_t j = 0; j < k; j++) t.push_back(P.base[idx[j]]);
        }
        b.raw.resize(at + t.size() * sizeof(int32_t));
        memcpy(b.raw.data() + at, t.data(), t.size() * sizeof(int32_t));
        D.w[3] |= (int32_t)(kDecParts | k << 8);
        D.w[31] = (int32_t)(at / 4);
    }
}

// The model-space position of vertex `i` of a draw decoded on the GPU whose records start
// at Batch::raw[rec], read from Batch::raw as the shader reads it, by decode_packed's
// arithmetic.
static void dec_position(const Batch& b, const DecodeDesc& D, const DecPart& P, uint32_t rec, uint32_t i, float out[3]) {
    out[0] = out[1] = out[2] = 0.0f;
    const uint32_t spec = (uint32_t)D.w[4 + 2 * kDecPos];
    const uint32_t desc = spec & 3;
    if (!desc) return;
    const uint8_t* r = b.raw.data() + rec + (size_t)i * (uint32_t)D.w[1] + ((spec >> 2) & 255);
    const uint8_t* q = r;
    if (desc != 1) {
        const uint32_t idx = desc == 2 ? r[0] : rd16(r);
        q = b.raw.data() + ((int64_t)P.base[kDecPos] + (int64_t)idx * ((spec >> 20) & 255));
    }
    const uint32_t fmt = (spec >> 10) & 7, cnt = (spec >> 13) & 3;
    reader_for_count(fmt, cnt)(q, out, 1.0f / (float)(1u << ((spec >> 15) & 31)));
}

// How many indices draw_impl writes for a primitive of `count` vertices.
static uint32_t index_count(uint32_t prim, uint32_t count) {
    switch (prim) {
    case PRIM_QUADS: case PRIM_QUADS2: return count / 4 * 6;
    case PRIM_TRIANGLES: return count / 3 * 3;
    case PRIM_TRISTRIP: case PRIM_TRIFAN: return count >= 3 ? (count - 2) * 3 : 0;
    case PRIM_LINES: return count / 2 * 2;
    case PRIM_LINESTRIP: return count >= 2 ? (count - 1) * 2 : 0;
    case PRIM_POINTS: return count;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Lighting
// ---------------------------------------------------------------------------
struct Vec3 { float x, y, z; };
static inline Vec3 v3(float x, float y, float z) { return {x, y, z}; }
static inline float dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static inline Vec3 sub(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
// One division and three multiplies rather than three divisions. This is the hottest
// floating-point operation in the front end -- once for the normal and once per light
// per vertex -- and a division is not pipelined on the cores this runs on.
//
// The reciprocal costs up to an ulp against dividing three times. The result is a
// direction fed to the lighting, whose output is quantised to eight bits per channel
// before it leaves this file, so the difference cannot reach a pixel; if an accuracy
// question ever lands here, this is the line to put back.
static inline Vec3 normalize(Vec3 a) {
    float l = sqrtf(dot(a, a));
    if (!(l > 0)) return a;
    const float inv = 1.0f / l;
    return Vec3{a.x * inv, a.y * inv, a.z * inv};
}

// lrintf, to the nearest with ties to even, as the default rounding mode has it. MSVC
// makes lrintf a call into the C runtime, which looks the rounding mode up every time;
// eight a vertex (two colours, four channels) were a sixth of the transform threads'
// time. cvtss2si rounds by the same mode in one instruction.
static inline int round_even(float x) {
#if defined(_M_X64) || defined(__SSE2__)
    return _mm_cvtss_si32(_mm_set_ss(x));
#else
    return (int)lrintf(x);
#endif
}

// Eight-bit channel to float, by table. Four divisions per unpack and up to eight
// unpacks per vertex made this one of the most expensive things in the transform, and a
// table of the 256 possible results is exactly equal to the division it replaces.
static const float kU8toF[256] = {
#define GCN_U8_ROW(n) (n) / 255.0f, (n + 1) / 255.0f, (n + 2) / 255.0f, (n + 3) / 255.0f,                      (n + 4) / 255.0f, (n + 5) / 255.0f, (n + 6) / 255.0f, (n + 7) / 255.0f
#define GCN_U8_ROW32(n) GCN_U8_ROW(n), GCN_U8_ROW(n + 8), GCN_U8_ROW(n + 16), GCN_U8_ROW(n + 24)
    GCN_U8_ROW32(0),   GCN_U8_ROW32(32),  GCN_U8_ROW32(64),  GCN_U8_ROW32(96),
    GCN_U8_ROW32(128), GCN_U8_ROW32(160), GCN_U8_ROW32(192), GCN_U8_ROW32(224),
#undef GCN_U8_ROW32
#undef GCN_U8_ROW
};

static inline void unpack_rgba(uint32_t c, float out[4]) {
    out[0] = kU8toF[(c >> 24) & 0xFF]; out[1] = kU8toF[(c >> 16) & 0xFF];
    out[2] = kU8toF[(c >> 8) & 0xFF];  out[3] = kU8toF[c & 0xFF];
}

// A light's parameters, read out of XF memory once per draw rather than once per vertex
// per light. Twelve unpacked floats, a colour unpack and a normalise is a great deal of
// work to repeat for every vertex when none of it changes within a draw, and this game
// lights most of what it draws.
struct LightParams {
    float col[4];
    Vec3 pos, dir, cosatt, distatt, distatt_n;
};
static thread_local LightParams g_lights[8];
static thread_local uint32_t g_lights_loaded;   // which of g_lights are valid for the current draw

static void load_light(int i) {
    const uint32_t base = i * 0x10;
    LightParams& L = g_lights[i];
    unpack_rgba(tw(XF_LIGHT, base + 3), L.col);
    L.pos = v3(tf(XF_LIGHT, base + 10), tf(XF_LIGHT, base + 11), tf(XF_LIGHT, base + 12));
    L.dir = v3(tf(XF_LIGHT, base + 13), tf(XF_LIGHT, base + 14), tf(XF_LIGHT, base + 15));
    L.cosatt = v3(tf(XF_LIGHT, base + 4), tf(XF_LIGHT, base + 5), tf(XF_LIGHT, base + 6));
    L.distatt = v3(tf(XF_LIGHT, base + 7), tf(XF_LIGHT, base + 8), tf(XF_LIGHT, base + 9));
    L.distatt_n = normalize(L.distatt);
}

// Compute light accumulation for one channel component set (rgb or alpha).
static void light_channel(uint32_t ctrl, Vec3 pos, Vec3 nrm, float lacc[4], bool alpha) {
    uint32_t mask = ((ctrl >> 2) & 0xF) | (((ctrl >> 11) & 0xF) << 4);
    uint32_t diff = (ctrl >> 7) & 3;
    uint32_t attn = (ctrl >> 9) & 3;
    for (int i = 0; i < 8; i++) {
        if (!(mask & (1u << i))) continue;
        if (!(g_lights_loaded & (1u << i))) {
            load_light(i);
            g_lights_loaded |= 1u << i;
        }
        const LightParams& L = g_lights[i];
        const float* col = L.col;
        const Vec3 lpos = L.pos, ldir_param = L.dir, cosatt = L.cosatt, distatt = L.distatt;
        Vec3 ldir;
        float a = 1.0f;
        if (attn == 1) {  // specular
            ldir = normalize(sub(lpos, pos));  // GXInitSpecularDir puts the light "far away" along -dir
            float nd = dot(nrm, ldir);
            float h = nd >= 0 ? std::max(0.0f, dot(nrm, ldir_param)) : 0.0f;
            Vec3 da = diff == 0 ? distatt : L.distatt_n;
            float num = std::max(0.0f, cosatt.x + cosatt.y * h + cosatt.z * h * h);
            float den = da.x + da.y * h + da.z * h * h;
            a = den != 0 ? num / den : 0.0f;
        } else if (attn == 3) {  // spot
            Vec3 d = sub(lpos, pos);
            float dist2 = dot(d, d), dist = sqrtf(dist2);
            ldir = dist > 0 ? Vec3{d.x / dist, d.y / dist, d.z / dist} : d;
            float c = std::max(0.0f, dot(ldir, ldir_param));
            float num = std::max(0.0f, cosatt.x + cosatt.y * c + cosatt.z * c * c);
            float den = distatt.x + distatt.y * dist + distatt.z * dist2;
            a = den != 0 ? num / den : 0.0f;
        } else {
            ldir = normalize(sub(lpos, pos));
        }
        float d = 1.0f;
        if (diff == 1) d = dot(ldir, nrm);
        else if (diff == 2) d = std::max(0.0f, dot(ldir, nrm));
        // Shading off (set_shading): every light at one strength from every side.
        float f = shading() ? a * d : flat_light_level();
        if (alpha) lacc[3] += f * col[3];
        else { lacc[0] += f * col[0]; lacc[1] += f * col[1]; lacc[2] += f * col[2]; }
    }
}

// One colour channel's registers, unpacked once per draw. The material and ambient
// registers were unpacked four times per vertex between them, and all four readings are
// of the same two registers.
struct ChanParams {
    uint32_t cctrl, actrl;
    float mat[4], amb[4];
};
static thread_local ChanParams g_chan[2];

static void load_chan(int chan) {
    ChanParams& C = g_chan[chan];
    C.cctrl = tw(XF_REGS, 0x0E + chan);
    C.actrl = tw(XF_REGS, 0x10 + chan);
    unpack_rgba(tw(XF_REGS, 0x0C + chan), C.mat);
    unpack_rgba(tw(XF_REGS, 0x0A + chan), C.amb);
}

static std::atomic<bool> g_shading{true};
void set_shading(bool on) { g_shading.store(on, std::memory_order_relaxed); }
static std::atomic<bool> g_baked{true};
void set_baked_shading(bool on) { g_baked.store(on, std::memory_order_relaxed); }
bool baked_shading() { return g_baked.load(std::memory_order_relaxed); }
static thread_local bool t_persp;   // this draw is perspective (load_xf_plan)
bool shading() { return g_shading.load(std::memory_order_relaxed); }
static std::atomic<float> g_flat_level{1.0f};
void set_flat_light_level(float level) { g_flat_level.store(level, std::memory_order_relaxed); }
float flat_light_level() { return g_flat_level.load(std::memory_order_relaxed); }

static uint32_t compute_color(int chan, const InVertex& v, Vec3 pos, Vec3 nrm) {
    const ChanParams& C = g_chan[chan];
    const uint32_t cctrl = C.cctrl, actrl = C.actrl;
    // The vertex's own colour, needed only where one of the four selectors asks for it.
    float vcol[4];
    if ((cctrl | actrl) & 0x41) unpack_rgba(v.col[chan], vcol);
    if (t_persp && !baked_shading()) vcol[0] = vcol[1] = vcol[2] = 1.0f;
    const float* mat = (cctrl & 1) ? vcol : C.mat;
    const float* amb = (cctrl & 0x40) ? vcol : C.amb;
    const float* amat = (actrl & 1) ? vcol : C.mat;
    const float* aamb = (actrl & 0x40) ? vcol : C.amb;
    float out[4];
    // color
    float rgb[3] = {mat[0], mat[1], mat[2]};
    if (cctrl & 2) {
        float lacc[4] = {amb[0], amb[1], amb[2], 0};
        light_channel(cctrl, pos, nrm, lacc, false);
        for (int k = 0; k < 3; k++) rgb[k] = mat[k] * std::clamp(lacc[k], 0.0f, 1.0f);
    }
    // alpha
    float al = amat[3];
    if (actrl & 2) {
        float lacc[4] = {0, 0, 0, aamb[3]};
        light_channel(actrl, pos, nrm, lacc, true);
        al = amat[3] * std::clamp(lacc[3], 0.0f, 1.0f);
    }
    out[0] = rgb[0]; out[1] = rgb[1]; out[2] = rgb[2]; out[3] = al;
    uint32_t r = 0;
    for (int k = 0; k < 4; k++) r = (r << 8) | (uint32_t)round_even(std::clamp(out[k], 0.0f, 1.0f) * 255.0f);
    return r;
}

// ---------------------------------------------------------------------------
// Transform one vertex
// ---------------------------------------------------------------------------

// What the transform reads that cannot change within a draw: the channel and texgen
// counts, and each texgen's bit-packed description. A draw here averages under eight
// vertices, so unpacking these per vertex was a large share of the transform.
struct GenParams {
    uint32_t proj, form, type, row, srcrow, light, post, postnorm;
};
// Whether any texgen embosses, which is the only thing that uses the transformed
// binormal and tangent. Without one, normalising them per vertex -- two square roots
// and six divisions -- produced values nothing read.
static thread_local bool g_need_tangents;
static thread_local bool t_gpu_lit;   // this draw's colours are lit on the GPU (GPU lighting)
static thread_local GenParams g_gen[8];
static thread_local uint32_t g_numcol, g_ntex;
static thread_local bool g_dualtex;

// The position and normal matrices for the pnmtx last seen, so a draw whose vertices all
// index one matrix -- every draw in this game -- reads it out of XF memory once. Reset
// per draw, since a matrix may be loaded between draws.
static thread_local uint32_t g_mtx_cached;
static thread_local float g_posmtx[12], g_nrmmtx[9];

// The texture matrices the same way: a regular texgen read its twelve words through the
// snapshot's page table for every vertex, two dependent loads each, and with two texgens
// on nearly every vertex that was a quarter of the transform's memory traffic for a
// matrix the whole draw shares. Kept per texgen against the index the vertex names, and
// dropped with the position matrix when the matrix memory's snapshot changes. The post
// matrices are named by the plan rather than the vertex, so they are kept with it, and
// dropped when the post-matrix memory's snapshot changes.
static thread_local uint8_t g_texmtx_idx[8];    // 0xFF: nothing cached for that texgen
static thread_local float g_texmtx[8][12];
static thread_local uint32_t g_post_loaded;     // bit t: g_postmtx[t] holds texgen t's
static thread_local float g_postmtx[8][12];

static void forget_matrices() {
    g_mtx_cached = 0xFFFFFFFFu;
    memset(g_texmtx_idx, 0xFF, sizeof(g_texmtx_idx));
}

static void load_matrices(uint8_t pnmtx) {
    const uint32_t m = (pnmtx & 63) * 4;
    for (int i = 0; i < 12; i++) g_posmtx[i] = tf(XF_MTX, m + i);
    const uint32_t n = (pnmtx & 31) * 3;
    for (int i = 0; i < 9; i++) g_nrmmtx[i] = tf(XF_NRM, n + i);
    g_mtx_cached = pnmtx;
}

static inline const float* texgen_matrix(uint32_t t, uint8_t texmtx) {
    const uint8_t idx = texmtx & 63;
    if (g_texmtx_idx[t] != idx) {
        const uint32_t tm = (uint32_t)idx * 4;
        for (int i = 0; i < 12; i++) g_texmtx[t][i] = tf(XF_MTX, tm + i);
        g_texmtx_idx[t] = idx;
    }
    return g_texmtx[t];
}

static inline const float* post_matrix(uint32_t t, uint32_t post) {
    if (!(g_post_loaded & (1u << t))) {
        const uint32_t ptm = post * 4;
        for (int i = 0; i < 12; i++) g_postmtx[t][i] = tf(XF_POST, ptm + i);
        g_post_loaded |= 1u << t;
    }
    return g_postmtx[t];
}

// The matrix indices a vertex falls back to are needed when it is decoded, on the guest
// thread, from the live registers. Called once per draw, before decoding.
static void load_decode_defaults() {
    const uint32_t mi0 = g_state.xf_regs[0x18], mi1 = g_state.xf_regs[0x19];
    g_defpnmtx = (uint8_t)(mi0 & 63);
    g_deftex[0] = (uint8_t)((mi0 >> 6) & 63);  g_deftex[1] = (uint8_t)((mi0 >> 12) & 63);
    g_deftex[2] = (uint8_t)((mi0 >> 18) & 63); g_deftex[3] = (uint8_t)((mi0 >> 24) & 63);
    g_deftex[4] = (uint8_t)(mi1 & 63);         g_deftex[5] = (uint8_t)((mi1 >> 6) & 63);
    g_deftex[6] = (uint8_t)((mi1 >> 12) & 63); g_deftex[7] = (uint8_t)((mi1 >> 18) & 63);
}

// Widescreen (set_widescreen in render.h). The renderer narrows every perspective draw
// that fills the frame's width by k = (4/3) / aspect, so the camera sees k^-1 times as far
// to each side and the picture is stretched back out when it is shown. A texgen that maps a
// vertex to where the camera puts it on screen -- the lookup a draw makes into a copy of
// the frame it is part of, such as a shadow mask counted into the EFB -- has to move with
// it, or what it reads is from another part of the picture than the vertex it is on.
//
// Such a texgen is recognised by what it computes from the vertex's view-space position v
// (the position matrix's output): q = g*v.z and s = a*v.x + b*v.z, with no v.y and no
// constant in either, and a/g scaled to the projection (s/q runs over about the same
// range as the frame's x does). Then s/q = A*u + B in terms of the frame's x, u = clip x/w,
// and narrowing u by k gives s' = k*s + (1 - k)*B*q. Found once per draw for each texgen's
// matrices, by composing the texture (and post) matrix with the position matrix's
// inverse; the vertices then pay a compare.
static std::atomic<float> g_ws_k{1.0f};
void set_widescreen(float aspect) {
    g_ws_k.store(aspect > 4.0f / 3.0f + 1e-3f ? (4.0f / 3.0f) / aspect : 1.0f, std::memory_order_relaxed);
}
float widescreen_k() { return g_ws_k.load(std::memory_order_relaxed); }
static bool g_ws_proj_by_game, g_ws_texgens_by_game;
void set_widescreen_by_game(bool projection, bool texgens) {
    g_ws_proj_by_game = projection;
    g_ws_texgens_by_game = texgens;
}
bool widescreen_projection_by_game() { return g_ws_proj_by_game; }

static thread_local float t_ws_k = 1.0f;     // this draw's k, 1 when it is not widened
static thread_local float t_ws_p00, t_ws_p02; // its projection's x row
static thread_local uint32_t t_ws_key[8];     // the matrices t_ws_b[t] was found for
static thread_local float t_ws_b[8];          // B, or NaN when the texgen is not one of these

// Whether the composite 3x4 map T (model position -> s, t, q) is a lookup into the frame
// through the view-space map V (model -> view); B as above if so.
static bool ws_screen_texgen(const float* T, const float* V, float p00, float p02, float& B) {
    // V's linear part L, inverted.
    const float a = V[0], b = V[1], c = V[2], d = V[4], e = V[5], f = V[6], g = V[8], h = V[9], i = V[10];
    const float A0 = e * i - f * h, A1 = -(d * i - f * g), A2 = d * h - e * g;
    const float det = a * A0 + b * A1 + c * A2;
    if (fabsf(det) < 1e-12f) return false;
    const float inv[9] = {A0 / det, -(b * i - c * h) / det, (b * f - c * e) / det,
                          A1 / det, (a * i - c * g) / det, -(a * f - c * d) / det,
                          A2 / det, -(a * h - b * g) / det, (a * e - b * d) / det};
    // C = T_L * L^-1 (view -> stq, linear) and its constant T_t - C * V_t, for rows s and q.
    float C[2][4];
    const int rows[2] = {0, 2};
    for (int r = 0; r < 2; r++) {
        const float* tr = T + rows[r] * 4;
        for (int j = 0; j < 3; j++) C[r][j] = tr[0] * inv[j] + tr[1] * inv[3 + j] + tr[2] * inv[6 + j];
        C[r][3] = tr[3] - (C[r][0] * V[3] + C[r][1] * V[7] + C[r][2] * V[11]);
    }
    const float gq = C[1][2];
    if (gq == 0.0f) return false;
    // In view space a unit is whatever the game models in, and the matrices' constants run
    // to the camera's distance from the origin; tolerances are relative to both.
    const float sc_q = fabsf(gq), sc_s = std::max(fabsf(C[0][0]), fabsf(C[0][2]));
    const float vt = std::max({fabsf(V[3]), fabsf(V[7]), fabsf(V[11]), 1.0f});
    if (fabsf(C[1][0]) > 1e-3f * sc_q || fabsf(C[1][1]) > 1e-3f * sc_q || fabsf(C[1][3]) > 1e-3f * sc_q * vt) return false;
    if (sc_s == 0.0f || fabsf(C[0][1]) > 1e-3f * sc_s || fabsf(C[0][3]) > 1e-3f * sc_s * vt) return false;
    // u = -(p00*x + p02*z)/z, so x/z = -(u + p02)/p00 and s/q = A*u + B.
    if (p00 == 0.0f) return false;
    const float al = C[0][0] / gq, be = C[0][2] / gq;
    const float Au = -al / p00;
    if (fabsf(Au) < 0.2f || fabsf(Au) > 2.0f) return false;
    B = be - al * p02 / p00;
    return true;
}

// The composite map from a texgen's input (the model position, for the texgens
// ws_screen_texgen asks about) to s, t, q: texture matrix M (its q row taken as 0 0 0 1 when
// the texgen does not project), then post matrix P if there is one, which without
// normalisation is affine.
static void ws_texgen_map(const float* M, bool proj, const float* P, float T[12]) {
    float Mq[12];
    memcpy(Mq, M, sizeof(Mq));
    if (!proj) { Mq[8] = Mq[9] = Mq[10] = 0.0f; Mq[11] = 1.0f; }
    if (!P) {
        memcpy(T, Mq, sizeof(Mq));
        return;
    }
    for (int r = 0; r < 3; r++)
        for (int j = 0; j < 4; j++)
            T[r * 4 + j] = P[r * 4 + 0] * Mq[j] + P[r * 4 + 1] * Mq[4 + j] + P[r * 4 + 2] * Mq[8 + j] + (j == 3 ? P[r * 4 + 3] : 0.0f);
}

// ---------------------------------------------------------------------------
// GPU lighting
//
// The colour channels' lighting -- compute_color and light_channel, per vertex and per
// light -- was a third of the transform threads' time, and the transform's threads were
// most of the machine. A draw that qualifies sends its vertices' own colours and their
// view-space normals instead, with the channels' registers and its lights in the pixel
// state (PixelState::gpu_lit and after), and the vertex shader lights them the same way,
// rounding to eight bits as the CPU does (shadergen.cpp, gx_channel). What does not
// qualify: a draw with no colour channel, and one a texgen of which takes a lit colour as
// its coordinates (types 2 and 3), which is computed here. GCN_GPU_LIGHT=0 lights every
// draw on the CPU.
//
// The rule reads only XF registers, so the front end (snapshot_state, from g_state) and the
// transform (load_xf_plan, from the draw's snapshot of the same registers) agree on it.
// ---------------------------------------------------------------------------
template <class Reg>
static bool gpu_lit_rule(Reg reg) {
    static const bool on = !(getenv("GCN_GPU_LIGHT") && atoi(getenv("GCN_GPU_LIGHT")) == 0);
    if (!on || (reg(0x09) & 3) == 0) return false;
    const uint32_t ntex = reg(0x3F) & 15;
    for (uint32_t t = 0; t < ntex && t < 8; t++) {
        const uint32_t type = (reg(0x40 + t) >> 4) & 7;
        if (type == 2 || type == 3) return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Texgens on the GPU
//
// With the lighting gone to the GPU, the texgens were a quarter of the transform threads'
// busy time: per vertex and texgen, a texture matrix, often a post matrix, and the q tests.
// A draw that qualifies sends each texgen's input row instead (the position, normal,
// binormal, tangent or a texture coordinate as the vertex has it, with the form's 1), and
// the vertex shader applies the matrices, the post normalisation and the zero-q rule as
// transform_vertex does (shadergen.cpp, gx_texgen). The matrices are the draw's, in a set
// in Batch::texgens that the draw's command names (Cmd::texgen) and the renderer uploads
// when it changes; draws under the same matrices share one.
//
// What qualifies, decided per draw on the guest thread: a perspective draw of triangles
// whose texgens are all regular (type 0) and take their texture matrix from the matrix
// index registers rather than from the vertex. The rest stay on the CPU: an emboss reads
// a light and another texgen's result, a colour texgen a lit colour; a per-vertex matrix
// index cannot be one set for the draw; lines and points get texture offsets on the CPU
// (line_point_tex_offset), and 2D has its coordinates read back by the renderer
// (fit_uv_gradients). A lookup into the frame that widescreen moves (ws_screen_texgen) is
// moved by the shader, s' = k*s + (1 - k)*B*q, with the draw's B -- which takes one position
// matrix for the draw, since B depends on it. So under
// widescreen a draw whose vertices select several position matrices (read from their
// records) is tested with each, and stays on the CPU if one makes a texgen a lookup, or if
// it selects more than four. GCN_GPU_TEXGEN=0 generates every texgen on the CPU.
// ---------------------------------------------------------------------------
static bool gpu_texgen_rule(const Layout& L, const DrawCall& dc) {
    const uint32_t prim = dc.prim;
    static const bool on = !(getenv("GCN_GPU_TEXGEN") && atoi(getenv("GCN_GPU_TEXGEN")) == 0);
    const uint32_t* xr = g_state.xf_regs;
    const uint32_t ntex = xr[0x3F] & 15;
    if (!on || ntex == 0 || ntex > 8 || xr[0x26] != 0) return false;
    if (prim == PRIM_LINES || prim == PRIM_LINESTRIP || prim == PRIM_POINTS) return false;
    const bool dualtex = xr[0x12] & 1;
    const bool ws = widescreen_k() != 1.0f && !g_ws_texgens_by_game && 2.0f * fabsf(xfr_f(0x1A)) >= 0.9f * 640.0f;
    // The position matrices the draw's vertices select, for the widescreen test below:
    // read from their records on first need, up to four of them.
    uint8_t pn[4];
    int npn = -1;
    for (uint32_t t = 0; t < ntex; t++) {
        const uint32_t info = xr[0x40 + t], post = xr[0x50 + t];
        const uint32_t proj = (info >> 1) & 1, form = (info >> 2) & 1, type = (info >> 4) & 7, row = (info >> 7) & 31;
        if (type != 0 || (L.texmtx & (1u << t))) return false;
        // A texgen widescreen might move: the transform's test, on the matrices the draw's
        // vertices all select. One that is a lookup into the frame stays on the CPU.
        if (ws && row == 0 && form == 1 && (proj || dualtex) && !(dualtex && ((post >> 8) & 1))) {
            if (npn < 0) {
                npn = 0;
                if (!L.pnmtx) {
                    pn[npn++] = g_defpnmtx;
                } else {
                    if (L.vsize != dc.stride) return false;
                    for (uint32_t i = 0; i < dc.count; i++) {
                        const uint8_t m = dc.data[(size_t)i * L.vsize + L.off_pnmtx];
                        int k = 0;
                        while (k < npn && pn[k] != m) k++;
                        if (k < npn) continue;
                        if (npn == 4) return false;
                        pn[npn++] = m;
                    }
                }
            }
            if (npn == 1) continue;   // a lookup is moved by the shader (fill_texgen_set)
            float M[12], P[12], T[12], B;
            for (uint32_t i = 0; i < 12; i++) {
                M[i] = xf_f((g_deftex[t] & 63) * 4 + i);
                P[i] = xf_f(0x500 + (post & 63) * 4 + i);
            }
            ws_texgen_map(M, proj, dualtex ? P : nullptr, T);
            for (int k = 0; k < npn; k++) {
                float V[12];
                for (uint32_t i = 0; i < 12; i++) V[i] = xf_f((pn[k] & 63) * 4 + i);
                if (ws_screen_texgen(T, V, xfr_f(0x20), xfr_f(0x21), B)) return false;
            }
        }
    }
    return true;
}

static thread_local bool t_gpu_texgen;   // this draw's texgens are generated on the GPU

// ---------------------------------------------------------------------------
// The transform on the GPU
//
// With the lighting and the texgens gone to the GPU, what the transform threads still did
// per vertex was mostly the position and the normal, across four threads nearly half the
// process's CPU time in a scene of display lists. A draw that qualifies now has its packed
// positions in model space, as decoded, and the vertex shader transforms them by the draw's
// matrix (Cmd::xf; shadergen.cpp, gx_transform) with every sum in transform_vertex's order and
// `precise`, so they are the CPU's to the bit. The normal stays on the CPU, and is worked out
// only for a draw the GPU lights. Moved as well, it made no difference to the frame rate (a
// scene unpaced 251-255 fps either way, against 194 with both on the CPU), and its square
// root and division, being the GL's, put a few pixels 1/255 off under per-pixel lighting.
//
// What the renderer reads back of a 3D draw's vertices on the flat path is the plane of its
// last triangle (zfreeze_plane), so those vertices -- the first and the last four, which
// cover a fan's, a list's and a quad's last triangle -- are still transformed on the CPU
// into Batch::verts. The eyes and the stereo pair read every vertex, and turn this off
// (set_gpu_transform).
//
// What qualifies, decided per draw on the guest thread: a perspective draw of triangles
// whose vertices all use one position matrix, with nothing else on the CPU that needs the
// view-space position or normal -- its colours lit on the GPU or none at all, and no
// emboss texgen. 2D stays on the CPU (the renderer reads its vertices back to place and
// fit it), as do lines and points, and everything under GCN_DRAWLOG or the synchronous
// transform (GCN_XF_SYNC and what forces it), whose readers want every vertex.
// GCN_GPU_XF=0 transforms every draw on the CPU.
// ---------------------------------------------------------------------------
static std::atomic<bool> g_gpu_xf_on{true};
void set_gpu_transform(bool on) { g_gpu_xf_on.store(on, std::memory_order_relaxed); }

static uint8_t gpu_xf_rule(const Layout& L, const DrawCall& dc, uint8_t pnmtx) {
    static const bool env_on = !(getenv("GCN_GPU_XF") && atoi(getenv("GCN_GPU_XF")) == 0);
    static const bool drawlog = getenv("GCN_DRAWLOG") != nullptr;
    if (!env_on || drawlog || !g_gpu_xf_on.load(std::memory_order_relaxed) || xf_sync()) return 0;
    const uint32_t* xr = g_state.xf_regs;
    if (xr[0x26] != 0) return 0;
    if (dc.prim == PRIM_LINES || dc.prim == PRIM_LINESTRIP || dc.prim == PRIM_POINTS) return 0;
    if ((xr[0x09] & 3) && !gpu_lit_rule([](uint32_t r) { return g_state.xf_regs[r]; })) return 0;
    const uint32_t ntex = xr[0x3F] & 15;
    for (uint32_t t = 0; t < ntex && t < 8; t++)
        if (((xr[0x40 + t] >> 4) & 7) == 1) return 0;   // emboss: the light against the view position
    if (L.pnmtx) {
        if (L.vsize != dc.stride) return 0;
        for (uint32_t i = 0; i < dc.count; i++)
            if (dc.data[(size_t)i * L.vsize + L.off_pnmtx] != pnmtx) return 0;
    }
    return 1;
}

// Fills a draw's texgen set from its plan and snapshots (see Batch::texgens), with the
// texture matrices its first vertex selects (`texmtx`) -- every vertex of such a draw
// selects the same.
// A lookup into the frame that widescreen moves (see g_ws_k) gets k and (1 - k)*B, and the
// shader moves it as transform_vertex does. Found with that vertex's position matrix, which under
// widescreen is every vertex's (gpu_texgen_rule). Folded into the matrix's s row instead,
// the move rounded differently enough to flip texels of a pattern as fine as the pixels.
static void fill_texgen_set(float* set, uint8_t pnmtx, const uint8_t* texmtx) {
    uint32_t flags = 0;
    for (uint32_t t = 0; t < g_ntex; t++) {
        const GenParams& G = g_gen[t];
        float* m = set + kTexgenSetHead + kTexgenFloats * t;
        const float* M = texgen_matrix(t, texmtx[t]);
        const float* P = g_dualtex ? post_matrix(t, G.post) : nullptr;
        memcpy(m, M, 12 * sizeof(float));
        if (P) memcpy(m + 12, P, 12 * sizeof(float));
        else memset(m + 12, 0, 12 * sizeof(float));
        m[24] = m[25] = m[26] = m[27] = 0.0f;
        uint32_t f = G.proj | (g_dualtex ? 2u : 0u) | (g_dualtex && G.postnorm ? 4u : 0u);
        if (t_ws_k != 1.0f && G.row == 0 && G.form == 1 && (G.proj || g_dualtex) && !(g_dualtex && G.postnorm)) {
            if (pnmtx != g_mtx_cached) load_matrices(pnmtx);
            float T[12], B;
            ws_texgen_map(M, G.proj, P, T);
            if (ws_screen_texgen(T, g_posmtx, t_ws_p00, t_ws_p02, B)) {
                f |= 8;
                m[24] = t_ws_k;
                m[25] = (1.0f - t_ws_k) * B;
            }
        }
        flags |= f << (4 * t);
    }
    memcpy(set, &g_ntex, sizeof(uint32_t));
    memcpy(set + 1, &flags, sizeof(uint32_t));
}

// Called once per draw, before the vertex loop, with t_xf pointing at the draw's
// snapshots.
static void load_xf_plan() {
    g_numcol = tw(XF_REGS, 0x09) & 3;
    g_ntex = tw(XF_REGS, 0x3F) & 15;
    g_dualtex = tw(XF_REGS, 0x12) & 1;
    g_need_tangents = false;
    for (uint32_t t = 0; t < g_ntex && t < 8; t++) {
        const uint32_t info = tw(XF_REGS, 0x40 + t);
        const uint32_t post = tw(XF_REGS, 0x50 + t);
        GenParams& G = g_gen[t];
        G.proj = (info >> 1) & 1;
        G.form = (info >> 2) & 1;
        G.type = (info >> 4) & 7;
        G.row = (info >> 7) & 31;
        G.srcrow = (info >> 12) & 7;
        G.light = (info >> 15) & 7;
        G.post = post & 63;
        G.postnorm = (post >> 8) & 1;
        if (G.type == 1) g_need_tangents = true;   // emboss
    }
    load_chan(0);
    load_chan(1);
    t_gpu_lit = gpu_lit_rule([](uint32_t r) { return tw(XF_REGS, r); });
    t_persp = tw(XF_REGS, 0x26) == 0;
    g_lights_loaded = 0;
    g_post_loaded = 0;
    forget_matrices();
    // Widened as the renderer widens it: a perspective draw across the frame's width.
    t_ws_k = 1.0f;
    const float k = widescreen_k();
    if (k != 1.0f && !g_ws_texgens_by_game && tw(XF_REGS, 0x26) == 0 && 2.0f * fabsf(tf(XF_REGS, 0x1A)) >= 0.9f * 640.0f) {
        t_ws_k = k;
        t_ws_p00 = tf(XF_REGS, 0x20);
        t_ws_p02 = tf(XF_REGS, 0x21);
        memset(t_ws_key, 0xFF, sizeof(t_ws_key));
    }
}

static uint32_t g_draw_seq;  // front-end draws so far, stamped into each vertex
static thread_local uint32_t t_draw_seq;  // the draw being transformed

// `o` has room for `nout` texture coordinates: 8 in a whole GpuVertex, the draw's count
// where it is the draw's packed vertex in Batch::packed (see transform_draw). src_idx and
// src_draw are the caller's to set.
static inline Vec3 view_position(const InVertex& v) {
    const float* pm = g_posmtx;
    const float px = v.pos[0], py = v.pos[1], pz = v.pos[2];
    return v3(pm[0] * px + pm[1] * py + pm[2] * pz + pm[3],
              pm[4] * px + pm[5] * py + pm[6] * pz + pm[7],
              pm[8] * px + pm[9] * py + pm[10] * pz + pm[11]);
}

// gpu_xf: the draw's positions are transformed on the GPU (The transform on the GPU), so the
// position goes out as decoded, in model space; gpu_xf_rule has made sure nothing below needs
// it in view space.
static void transform_vertex(const InVertex& v, GpuVertex& o, bool has_nrm, uint32_t nout, bool gpu_xf = false) {
    if (v.pnmtx != g_mtx_cached) load_matrices(v.pnmtx);
    const Vec3 pos = gpu_xf ? v3(v.pos[0], v.pos[1], v.pos[2]) : view_position(v);
    o.pos[0] = pos.x; o.pos[1] = pos.y; o.pos[2] = pos.z;
    const float* nm = g_nrmmtx;
    auto nmul = [&](const float* a) {
        return normalize(v3(nm[0] * a[0] + nm[1] * a[1] + nm[2] * a[2],
                            nm[3] * a[0] + nm[4] * a[1] + nm[5] * a[2],
                            nm[6] * a[0] + nm[7] * a[1] + nm[8] * a[2]));
    };
    // A draw transformed on the GPU reads its normal only if the GPU lights it (gpu_xf_rule).
    const Vec3 nrm = !has_nrm || (gpu_xf && !t_gpu_lit) ? v3(0, 0, 1) : nmul(v.nrm);
    // Only an emboss texgen reads these; see g_need_tangents. Not normalised: GX does not,
    // and a game scales them so that the light's direction along them is the bump's offset
    // in texture coordinates. Normalised, the offset was a sizeable fraction of the
    // texture, and the second, shifted sample of the hull showed its panel lines elsewhere.
    Vec3 bin = v3(0, 0, 0), tan = v3(0, 0, 0);
    if (g_need_tangents) {
        auto mul = [&](const float* a) {
            return v3(nm[0] * a[0] + nm[1] * a[1] + nm[2] * a[2], nm[3] * a[0] + nm[4] * a[1] + nm[5] * a[2],
                      nm[6] * a[0] + nm[7] * a[1] + nm[8] * a[2]);
        };
        bin = mul(v.bin);
        tan = mul(v.tan);
    }

    const uint32_t numcol = g_numcol;
    if (t_gpu_lit) {
        // The vertex shader lights them: the vertex's own colours and its normal.
        for (int ch = 0; ch < 2; ch++) {
            const uint32_t c = v.col[ch];
            o.col[ch][0] = c >> 24; o.col[ch][1] = c >> 16; o.col[ch][2] = c >> 8; o.col[ch][3] = (uint8_t)c;
        }
        o.nrm[0] = nrm.x; o.nrm[1] = nrm.y; o.nrm[2] = nrm.z;
    } else {
        for (int ch = 0; ch < 2; ch++) {
            uint32_t c = ch < (int)numcol ? compute_color(ch, v, pos, nrm) : 0xFFFFFFFF;
            o.col[ch][0] = c >> 24; o.col[ch][1] = c >> 16; o.col[ch][2] = c >> 8; o.col[ch][3] = (uint8_t)c;
        }
        // Unread by the shader; written so that the packed vertex, which is no longer
        // zeroed (Batch::packed), is the same bytes every run.
        o.nrm[0] = o.nrm[1] = o.nrm[2] = 0.0f;
    }

    const uint32_t ntex = g_ntex;
    if (t_gpu_texgen) {
        // The vertex shader generates them (Texgens on the GPU): each texgen's input row,
        // read as the loop below reads it.
        for (uint32_t t = 0; t < nout; t++) {
            float* o3 = o.tex[t];
            if (t >= ntex) { o3[0] = o3[1] = 0; o3[2] = 1; continue; }
            const GenParams& G = g_gen[t];
            const uint32_t row = G.row;
            o3[0] = 0; o3[1] = 0; o3[2] = 1;
            if (row == 0) { o3[0] = v.pos[0]; o3[1] = v.pos[1]; o3[2] = v.pos[2]; }
            else if (row == 1) { o3[0] = v.nrm[0]; o3[1] = v.nrm[1]; o3[2] = v.nrm[2]; }
            else if (row == 3) { o3[0] = v.bin[0]; o3[1] = v.bin[1]; o3[2] = v.bin[2]; }
            else if (row == 4) { o3[0] = v.tan[0]; o3[1] = v.tan[1]; o3[2] = v.tan[2]; }
            else if (row >= 5 && row <= 12) { o3[0] = v.tex[row - 5][0]; o3[1] = v.tex[row - 5][1]; }
            if (G.form == 0) o3[2] = 1.0f;  // AB11
        }
        return;
    }
    const bool dualtex = g_dualtex;
    for (uint32_t t = 0; t < nout; t++) {
        if (t >= ntex) { o.tex[t][0] = o.tex[t][1] = 0; o.tex[t][2] = 1; continue; }
        const GenParams& G = g_gen[t];
        const uint32_t proj = G.proj, form = G.form, type = G.type, row = G.row;
        float src[4] = {0, 0, 1, 1};
        switch (row) {
        case 0: src[0] = v.pos[0]; src[1] = v.pos[1]; src[2] = v.pos[2]; break;
        case 1: src[0] = v.nrm[0]; src[1] = v.nrm[1]; src[2] = v.nrm[2]; break;
        case 2: break;  // colors (used by color texgens)
        case 3: src[0] = v.bin[0]; src[1] = v.bin[1]; src[2] = v.bin[2]; break;  // binormal T
        case 4: src[0] = v.tan[0]; src[1] = v.tan[1]; src[2] = v.tan[2]; break;  // binormal B
        default: if (row >= 5 && row <= 12) { src[0] = v.tex[row - 5][0]; src[1] = v.tex[row - 5][1]; } break;
        }
        if (form == 0) src[2] = 1.0f;  // AB11
        float s = 0, tt = 0, q = 1;
        if (type == 0) {  // regular
            const float* M = texgen_matrix(t, v.texmtx[t]);
            s = M[0] * src[0] + M[1] * src[1] + M[2] * src[2] + M[3];
            tt = M[4] * src[0] + M[5] * src[1] + M[6] * src[2] + M[7];
            if (proj) q = M[8] * src[0] + M[9] * src[1] + M[10] * src[2] + M[11];
        } else if (type == 1) {  // emboss
            const uint32_t srcrow = G.srcrow, light = G.light;
            if (!(g_lights_loaded & (1u << light))) {
                load_light((int)light);
                g_lights_loaded |= 1u << light;
            }
            Vec3 ldir = normalize(sub(g_lights[light].pos, pos));
            s = o.tex[srcrow][0] + dot(ldir, tan);
            tt = o.tex[srcrow][1] + dot(ldir, bin);
            q = o.tex[srcrow][2];
        } else {  // color0/color1 -> s,t
            int ch = type == 2 ? 0 : 1;
            s = kU8toF[o.col[ch][0]];
            tt = kU8toF[o.col[ch][1]];
        }
        if (dualtex && type == 0) {
            const float* P = post_matrix(t, G.post);
            float in[3] = {s, tt, q};
            if (G.postnorm) {
                float l = sqrtf(in[0] * in[0] + in[1] * in[1] + in[2] * in[2]);
                if (l > 0) { in[0] /= l; in[1] /= l; in[2] /= l; }
            }
            s = P[0] * in[0] + P[1] * in[1] + P[2] * in[2] + P[3];
            tt = P[4] * in[0] + P[5] * in[1] + P[6] * in[2] + P[7];
            q = P[8] * in[0] + P[9] * in[1] + P[10] * in[2] + P[11];
        }
        // Widescreen: a lookup into the frame moves with the narrowed picture (see g_ws_k).
        if (t_ws_k != 1.0f && type == 0 && row == 0 && form == 1 && (proj || dualtex) && !(dualtex && G.postnorm)) {
            const uint32_t key = (uint32_t)(v.texmtx[t] & 63) | (uint32_t)v.pnmtx << 8 | (dualtex ? G.post | 64u : 0u) << 16;
            if (t_ws_key[t] != key) {
                t_ws_key[t] = key;
                float T[12];
                ws_texgen_map(texgen_matrix(t, v.texmtx[t]), proj, dualtex ? post_matrix(t, G.post) : nullptr, T);
                float B;
                t_ws_b[t] = ws_screen_texgen(T, g_posmtx, t_ws_p00, t_ws_p02, B) ? B : NAN;
            }
            if (t_ws_b[t] == t_ws_b[t]) s = t_ws_k * s + (1.0f - t_ws_k) * t_ws_b[t] * q;
        }
        // A regular texgen whose q comes out 0 is not divided by it: the hardware halves
        // s and t and clamps them to [-1, 1] (Dolphin's VertexShaderGen does the same,
        // from tests on the console). A game can load a 2x4 matrix (scale 1, offset 1, the
        // normal into [0, 2]) for a texgen set to project, leaving the third row zero; read
        // undivided, a character's ambient ramp put every sideways normal at the ramp's dark
        // edge, where the halved coordinate lands in its middle.
        if (type == 0 && q == 0.0f) {
            s = std::clamp(s * 0.5f, -1.0f, 1.0f);
            tt = std::clamp(tt * 0.5f, -1.0f, 1.0f);
        }
        o.tex[t][0] = s; o.tex[t][1] = tt; o.tex[t][2] = q;
    }
}

// ---------------------------------------------------------------------------
// Pixel state snapshot
// ---------------------------------------------------------------------------
static void resolve_texture(PixelState& st, int map) {
    const uint32_t* bp = g_state.bp;
    uint32_t base = map < 4 ? 0x80 + map : 0xA0 + (map - 4);
    uint32_t mode0 = bp[base], mode1 = bp[base + 4], img0 = bp[base + 8], img3 = bp[base + 0x14], tlut = bp[base + 0x18];
    TexParams p{};
    p.addr = (img3 & 0x1FFFFF) << 5;
    p.width = (img0 & 0x3FF) + 1;
    p.height = ((img0 >> 10) & 0x3FF) + 1;
    p.fmt = (img0 >> 20) & 0xF;
    bool mips = (mode0 >> 5) & 3;
    uint32_t levels = 1;
    if (mips) {
        uint32_t maxlod = ((mode1 >> 8) & 0xFF) / 16;
        uint32_t w = p.width, h = p.height;
        while (levels <= maxlod && (w > 1 || h > 1)) { w = w > 1 ? w / 2 : 1; h = h > 1 ? h / 2 : 1; levels++; }
    }
    p.levels = levels;
    p.mipmapped = mips;
    p.tlut_off = (tlut & 0x3FF) << 9;
    p.tlut_fmt = (tlut >> 10) & 3;
    const auto t0 = frametime_on() ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    TexLookup r = texture_lookup(p, batch().new_textures);
    if (frametime_on()) g_tex_ms += ms_since(t0);
    st.tex_id[map] = r.id;
    st.tex_is_efb[map] = r.efb;
    st.tex_efb_fmt[map] = (uint8_t)r.efb_fmt;
    st.tex_pal[map] = r.pal_id;
    st.tex_pal_bits[map] = (uint8_t)r.pal_bits;
}

static PixelState g_last_state;
static bool g_have_last_state;
static uint32_t g_last_state_idx;

// Whether position matrix `pnmtx` leaves the view-space Y axis alone -- it may turn the
// object about that axis, but not tilt it -- which is how a thing the game has placed in
// front of the camera is told from world geometry.
//
// Translation is not tested: the countdown rig is placed at (0, 30, -160), and something
// held a fixed distance in front of the camera is as much a part of the HUD as something
// at the origin.
//
// The rotation used to have to be the identity, which is true of the rig only once it has
// finished arriving. It spins in about the vertical axis over ten frames -- cos running
// 0.833 to 1 while it descends -- and for those ten frames it was read as world geometry,
// drawn with the world's pitch taken out of it, and then snapped onto the HUD frame the
// moment the spin stopped. Allowing the turn is what makes it arrive the way it does on a
// television.
//
// Nothing in the world passes this. A frame's worth of matrices at the start of a race --
// 6,464 of them over sixteen frames -- holds three that leave the Y axis alone: the two
// 2D layers at the origin, and the rig. World geometry cannot, because its matrix carries
// the camera, and this game's chase camera is pitched some 23 degrees down at all times.
//
// The matrix is taken from the draw's first vertex. A draw whose vertices indexed
// different position matrices would be judged by that one; none in this game does.
static bool pos_matrix_is_view_space(uint8_t pnmtx) {
    // GCN_VS_YAW=0 goes back to demanding the identity rotation, which is what this did
    // before it was taught to allow a turn. For telling apart "the rig is misplaced" from
    // "something else was reclassified by the wider test".
    static const bool allow_yaw = !(getenv("GCN_VS_YAW") && atoi(getenv("GCN_VS_YAW")) == 0);
    const uint32_t m = (pnmtx & 63) * 4;
    if (!allow_yaw) {
        for (int i = 0; i < 9; i++) {
            const float want = (i % 4 == 0) ? 1.0f : 0.0f;
            if (fabsf(xf_f(m + (i / 3) * 4 + (i % 3)) - want) > 1e-4f) return false;
        }
        return true;
    }
    const float m00 = xf_f(m + 0), m01 = xf_f(m + 1), m02 = xf_f(m + 2);
    const float m10 = xf_f(m + 4), m11 = xf_f(m + 5), m12 = xf_f(m + 6);
    const float m21 = xf_f(m + 9);
    // The Y axis is untouched: no tilt in, and none out.
    if (fabsf(m01) > 1e-4f || fabsf(m10) > 1e-4f || fabsf(m12) > 1e-4f ||
        fabsf(m21) > 1e-4f || fabsf(m11 - 1.0f) > 1e-4f)
        return false;
    // And what is left is a rotation rather than a scale or a skew that happens to keep
    // the Y axis, which no draw in this game produces but which would be read as a HUD
    // element if it ever did.
    return fabsf(m00 * m00 + m02 * m02 - 1.0f) < 1e-3f;
}

// `view_space` is pos_matrix_is_view_space() for the draw: the game put these vertices in
// view space itself instead of placing them in the world. See PixelState.
static uint32_t snapshot_state(bool view_space) {
    // Nothing the state is built from has changed since the last draw, so the answer is
    // the last answer. This is the common case by a wide margin -- see State::pixel_dirty.
    if (g_have_last_state && !g_state.pixel_dirty && g_last_state.view_space == view_space)
        return g_last_state_idx;
    g_state.pixel_dirty = false;
    PixelState st;
    memset(&st, 0, sizeof(st));
    st.view_space = view_space;
    memcpy(st.bp, g_state.bp, sizeof(st.bp));
    memcpy(st.tev_reg, g_tev_reg, sizeof(g_tev_reg));
    memcpy(st.tev_konst, g_tev_konst, sizeof(g_tev_konst));
    for (int i = 0; i < 6; i++) st.proj[i] = xfr_f(0x20 + i);
    st.proj[6] = (float)g_state.xf_regs[0x26];
    for (int i = 0; i < 6; i++) st.viewport[i] = xfr_f(0x1A + i);
    st.num_texgens = g_state.xf_regs[0x3F] & 15;
    st.num_colors = g_state.xf_regs[0x09] & 3;
    st.clip_disable = g_state.xf_regs[0x05] & 1;
    st.tag = g_draw_tag;
    if (gpu_lit_rule([](uint32_t r) { return g_state.xf_regs[r]; })) {
        st.gpu_lit = 1;
        const uint32_t numcol = g_state.xf_regs[0x09] & 3;
        uint32_t lights = 0;
        for (uint32_t ch = 0; ch < 2; ch++) {
            st.chan_ctrl[ch] = g_state.xf_regs[0x0E + ch];
            st.chan_ctrl[2 + ch] = g_state.xf_regs[0x10 + ch];
            st.chan_col[ch] = g_state.xf_regs[0x0C + ch];
            st.chan_col[2 + ch] = g_state.xf_regs[0x0A + ch];
            if (ch >= numcol) continue;
            // The lights a lit channel uses (light_channel's mask), the rest left zero so
            // that states differing only in an unused light are one.
            for (uint32_t ctrl : {st.chan_ctrl[ch], st.chan_ctrl[2 + ch]})
                if (ctrl & 2) lights |= ((ctrl >> 2) & 0xF) | (((ctrl >> 11) & 0xF) << 4);
        }
        for (int i = 0; i < 8; i++)
            if (lights & (1u << i)) memcpy(st.lights[i], &g_state.xf_mem[0x600 + 16 * i], sizeof(st.lights[i]));
    }
    // Textures referenced by TEV stages and indirect stages.
    uint32_t genmode = g_state.bp[0x00];
    uint32_t nstages = ((genmode >> 10) & 15) + 1;
    uint32_t used = 0;
    for (uint32_t s = 0; s < nstages; s++) {
        uint32_t order = g_state.bp[0x28 + s / 2] >> ((s & 1) * 12);
        if (order & 0x40) used |= 1u << (order & 7);
    }
    uint32_t nind = (genmode >> 16) & 7;
    for (uint32_t i = 0; i < nind; i++) used |= 1u << ((g_state.bp[0x27] >> (6 * i)) & 7);
    for (int m = 0; m < 8; m++)
        if (used & (1u << m)) resolve_texture(st, m);
    if (g_have_last_state && memcmp(&st, &g_last_state, sizeof(st)) == 0) return g_last_state_idx;
    g_last_state = st;
    g_have_last_state = true;
    g_last_state_idx = (uint32_t)batch().states.size();
    batch().states.push_back(st);
    return g_last_state_idx;
}

// ---------------------------------------------------------------------------
// Deferred transform
//
// Decoding a vertex reads guest memory -- the arrays its indices point into -- which the
// game may change as soon as the draw is issued, so it happens when the draw arrives, on
// the guest thread. Transforming and lighting it reads only the decoded vertex and XF
// state, and that XF state is small and changes rarely within a frame. So each draw
// records its decoded vertices and which snapshot of each XF region it saw (a region is
// copied only when it has changed since the last draw), and the transform runs after the
// frame is submitted, on worker threads, while the guest gets on with the next frame. The
// output is the same either way.
//
// GCN_XF_SYNC=1 transforms each draw as it arrives instead, which the diagnostics that
// read transformed vertices on the guest thread (GCN_TRACE_FRAME, GCN_GXSTATS,
// GCN_MTXLOG) also select. GCN_XF_THREADS sets how many threads share a frame (default: see transform_pending).
// ---------------------------------------------------------------------------
struct XfDraw {
    uint32_t first_in, first_out, count, seq;
    uint32_t snap[XF_REGIONS];   // offsets into Pending::snap
    bool has_nrm;
    uint32_t cmd;                // the Batch::cmds entry drawing it; ~0 if none
    // Its texgens are generated on the GPU (Texgens on the GPU): 1 + the offset of its set in
    // Batch::texgens, 0 if not. The first draw of those sharing a set fills it.
    uint32_t texgen;
    bool texgen_owner;
    uint8_t col_desc[2], col_fmt[2];   // how each colour was read, for GCN_LIGHTLOG
    // Its positions are transformed on the GPU (Cmd::xf).
    uint8_t gpu_xf;
    // Decoded straight into its packed vertices (decode_packed), with no InVertex: then
    // `first_in` means nothing, `lit` is what the decode took gpu_lit_rule to be, and the
    // first vertex's matrix indices are kept here for the texgen set and the view positions.
    bool packed, lit;
    uint8_t pnmtx0, texmtx0[8];
    // Decoded by the vertex shader instead (Cmd::dec): 1 + its command's descriptor in
    // Batch::decs, and where its own first record is in Batch::raw; 0 if not. Implies packed.
    uint32_t dec, dec_rec, dec_part;
};

struct Pending {
    std::vector<InVertex> in;
    std::vector<XfDraw> draws;
    std::vector<uint32_t> snap;
    // Each region's latest page table, and the generation it was built at; each block's
    // latest copy, and the generation that was. ~0 is a generation never seen.
    uint32_t snap_gen[XF_REGIONS];
    uint32_t snap_off[XF_REGIONS];
    uint32_t blk_gen[XF_REGIONS][17];
    uint32_t blk_off[XF_REGIONS][17];
    Pending() { clear(); }
    void clear() {
        in.clear();
        draws.clear();
        snap.clear();
        memset(snap_gen, 0xFF, sizeof(snap_gen));
        memset(blk_gen, 0xFF, sizeof(blk_gen));
    }
};

static bool xf_sync() {
    static const bool sync = getenv("GCN_XF_SYNC") || getenv("GCN_TRACE_FRAME") ||
                             getenv("GCN_GXSTATS") || getenv("GCN_MTXLOG");
    return sync;
}

// Pendings are recycled with their capacity, as batches are.
static std::mutex g_pend_pool_mutex;
static std::vector<std::unique_ptr<Pending>> g_pend_pool;

static Pending& pending() {
    if (!g_pending) {
        std::lock_guard<std::mutex> lk(g_pend_pool_mutex);
        if (!g_pend_pool.empty()) {
            g_pending = std::move(g_pend_pool.back());
            g_pend_pool.pop_back();
        } else {
            g_pending = std::make_unique<Pending>();
        }
    }
    return *g_pending;
}

static void recycle_pending(std::unique_ptr<Pending> p) {
    p->clear();
    std::lock_guard<std::mutex> lk(g_pend_pool_mutex);
    if (g_pend_pool.size() < 4) g_pend_pool.push_back(std::move(p));
}

// Where vertex `v` of a command goes in Batch::packed, and at what stride; null for a
// command with no draw to pack.
static uint8_t* packed_dest(Batch& b, uint32_t cmd, uint32_t v, uint32_t& stride) {
    if (cmd == ~0u || b.packed.empty()) return nullptr;
    const Cmd& c = b.cmds[cmd];
    stride = packed_stride(draw_ntex(b.states[c.state]));
    return b.packed.data() + (size_t)((int64_t)c.base_vertex + v) * stride;
}

// GX's texture offsets for lines and points (GXEnableTexOffsets with GXSetLineWidth's or
// GXSetPointSize's offset): the rasteriser widens a line into a quad and runs a texture
// coordinate's s from its value to value + 1/n across the width (SU_LPSIZE bits 16-18 for
// lines and 19-21 for points give n as 16, 8, 4, 2 or 1; s and t both, for a point),
// per coordinate enabled in its SU_SSIZE register (bit 18 lines, 19 points). A game draws
// antialiased lines this way, from a texture whose alpha is a profile across u that is
// clear at both edges. GL draws a line one pixel wide with no coordinate across it, so
// each line samples the middle of its range instead -- with s at the edge, as it was, every
// such line drew fully transparent.
static void line_point_tex_offset(const Batch& b, uint32_t cmd, uint8_t* dst, uint32_t stride, uint32_t n) {
    const Cmd& c = b.cmds[cmd];
    if (c.prim != 1 && c.prim != 2) return;
    const PixelState& st = b.states[c.state];
    static const float kOffset[8] = {0.0f, 1.0f / 16, 1.0f / 8, 1.0f / 4, 1.0f / 2, 1.0f, 1.0f, 1.0f};
    const uint32_t lp = st.bp[0x22];
    const float off = kOffset[c.prim == 1 ? (lp >> 16) & 7 : (lp >> 19) & 7] * 0.5f;
    if (off == 0.0f) return;
    const uint32_t ntex = draw_ntex(st), bit = c.prim == 1 ? 18 : 19;
    for (uint32_t t = 0; t < ntex; t++) {
        if (!((st.bp[0x30 + 2 * t] >> bit) & 1)) continue;
        uint8_t* p = dst + kPackedHead + 12 * t;
        for (uint32_t i = 0; i < n; i++, p += stride) {
            float tc[3];
            memcpy(tc, p, sizeof(tc));
            tc[0] += off * tc[2];
            if (c.prim == 2) tc[1] += off * tc[2];
            memcpy(p, tc, sizeof(tc));
        }
    }
}

// For a batch whose vertices were transformed as they arrived (xf_sync): packs them all,
// where draw_impl placed each command.
static void pack_all(Batch& b) {
    for (size_t i = 0; i < b.cmds.size(); i++) {
        if (b.cmds[i].type != CmdType::Draw) continue;
        const Cmd& c = b.cmds[i];
        uint32_t stride;
        uint8_t* dst = packed_dest(b, (uint32_t)i, c.vfirst, stride);
        uint8_t* const first = dst;
        for (uint32_t v = c.vfirst; v < c.vfirst + c.vcount; v++, dst += stride) memcpy(dst, &b.verts[v], stride);
        line_point_tex_offset(b, (uint32_t)i, first, stride, c.vcount);
    }
}

// The snapshot offsets the current plan was loaded from (see transform_draw). A frame's
// draws are mostly runs of small primitives under one set of registers -- a room's
// display lists are thousands of four-vertex fans -- so the plan, the cached matrices and
// the lights are each kept until the snapshot they came from changes. Forgotten at the
// start of each frame's share (transform_range), since snapshots are reused.
static thread_local bool t_plan_valid;
static thread_local uint32_t t_plan_snap[XF_REGIONS];

// GCN_XFSTATS=1: what the transform is asked for, summed over 64 frames and printed per
// frame -- vertices, how many carry a normal, how many have a lit colour or alpha channel,
// light evaluations (a vertex times each light its channels sum), texgens, texgens with a
// post matrix, emboss texgens, texgens generated on the GPU (Texgens on the GPU). Which of this a scene needs decides what the transform's
// time goes on, and every figure is a function of the draw's plan and its vertex count,
// so nothing is added per vertex.
struct XfStats { uint64_t verts, nrm, lit, alit, lights, texgens, post, emboss, gpu; };
static bool xfstats_on() {  // on first use: the app sets its environment after static init
    static const bool on = getenv("GCN_XFSTATS") != nullptr;
    return on;
}
static thread_local XfStats t_stats;
static std::mutex g_stats_mutex;
static XfStats g_stats;

static void count_draw_stats(const XfDraw& d) {
    XfStats& S = t_stats;
    const uint64_t n = d.count;
    S.verts += n;
    if (d.has_nrm) S.nrm += n;
    auto nlights = [](uint32_t ctrl) {
        return (uint64_t)GCN_POPCOUNT32(((ctrl >> 2) & 0xF) | (((ctrl >> 11) & 0xF) << 4));
    };
    for (uint32_t ch = 0; ch < g_numcol; ch++) {
        if (g_chan[ch].cctrl & 2) { S.lit += n; S.lights += n * nlights(g_chan[ch].cctrl); }
        if (g_chan[ch].actrl & 2) { S.alit += n; S.lights += n * nlights(g_chan[ch].actrl); }
    }
    S.texgens += n * g_ntex;
    if (d.texgen) S.gpu += n * g_ntex;
    for (uint32_t t = 0; t < g_ntex && t < 8; t++) {
        if (g_gen[t].type == 1) S.emboss += n;
        else if (g_gen[t].type == 0 && g_dualtex) S.post += n;
    }
}

static void flush_draw_stats() {
    std::lock_guard<std::mutex> lk(g_stats_mutex);
    g_stats.verts += t_stats.verts; g_stats.nrm += t_stats.nrm; g_stats.lit += t_stats.lit;
    g_stats.alit += t_stats.alit; g_stats.lights += t_stats.lights; g_stats.texgens += t_stats.texgens;
    g_stats.post += t_stats.post; g_stats.emboss += t_stats.emboss; g_stats.gpu += t_stats.gpu;
    t_stats = XfStats{};
}

static void transform_draw(const Pending& pd, const XfDraw& d, Batch& b) {
    t_xf.base = pd.snap.data();
    for (int r = 0; r < XF_REGIONS; r++) t_xf.pt[r] = pd.snap.data() + d.snap[r];
    t_draw_seq = d.seq;
    if (!t_plan_valid || d.snap[XF_REGS] != t_plan_snap[XF_REGS]) {
        load_xf_plan();
    } else {
        if (d.snap[XF_MTX] != t_plan_snap[XF_MTX] || d.snap[XF_NRM] != t_plan_snap[XF_NRM]) forget_matrices();
        if (d.snap[XF_POST] != t_plan_snap[XF_POST]) g_post_loaded = 0;
        if (d.snap[XF_LIGHT] != t_plan_snap[XF_LIGHT]) g_lights_loaded = 0;
        // Widescreen's B per texgen is keyed by matrix indices, so it goes with the matrices
        // those indices name. Kept, a draw under the same indices after the game had loaded
        // new matrices into them moved its lookup by the last draw's B.
        if (d.snap[XF_MTX] != t_plan_snap[XF_MTX] || d.snap[XF_POST] != t_plan_snap[XF_POST])
            memset(t_ws_key, 0xFF, sizeof(t_ws_key));
    }
    {
    // GCN_LIGHTLOG=<min verts>: the channel and light registers of each lit draw of at
    // least that many vertices, once per distinct setup, for seeing why a channel lights
    // the way it does. A draw is named by its vertex count, which is what the draw log
    // shows for it.
    static const int lightlog = getenv("GCN_LIGHTLOG") ? atoi(getenv("GCN_LIGHTLOG")) : 0;
    if (lightlog && (int)d.count >= lightlog) {
        // A setup is the channel controls, materials, ambients and light colours and
        // attenuations; a light's position and direction move with the camera every
        // frame and are not part of what makes two setups differ.
        uint64_t h = g_numcol;
        auto mix = [&](uint32_t w) { h = (h ^ w) * 0x100000001B3ull; };
        for (int c = 0; c < 2; c++) {
            mix(g_chan[c].cctrl); mix(g_chan[c].actrl); mix(tw(XF_REGS, 0x0C + c)); mix(tw(XF_REGS, 0x0A + c));
            uint32_t ctrl = g_chan[c].cctrl | g_chan[c].actrl;
            uint32_t mask = ((ctrl >> 2) & 0xF) | (((ctrl >> 11) & 0xF) << 4);
            for (int i = 0; i < 8; i++)
                if (mask & (1u << i))
                    for (int w = 3; w < 10; w++) mix(tw(XF_LIGHT, i * 0x10 + w));
        }
        static std::mutex seen_mutex;
        static std::unordered_set<uint64_t> seen;
        bool fresh;
        {
            std::lock_guard<std::mutex> lk(seen_mutex);
            fresh = seen.insert(h).second;
        }
        if (fresh) {
            const InVertex& v0 = pd.in[d.first_in];
            // The raw colours of the first few vertices, and how many distinct alphas the
            // draw's vertices carry between them: a fade that should be smooth and comes
            // out stepped is told from its source here.
            std::unordered_set<uint32_t> alphas;
            for (uint32_t i = 0; i < d.count; i++) alphas.insert(pd.in[d.first_in + i].col[0] & 0xFF);
            fprintf(stderr, "[light]   raw col0:");
            for (uint32_t i = 0; i < d.count && i < 8; i++) fprintf(stderr, " %08X", pd.in[d.first_in + i].col[0]);
            // The colour arrays are read live, so they are the draw's own only under
            // GCN_XF_SYNC=1.
            fprintf(stderr, "  distinct alphas=%zu  col0 desc=%u fmt=%u col1 desc=%u fmt=%u arrays %08X/%u %08X/%u\n", alphas.size(),
                    d.col_desc[0], d.col_fmt[0], d.col_desc[1], d.col_fmt[1],
                    g_state.cp[0xA2], g_state.cp[0xB2], g_state.cp[0xA3], g_state.cp[0xB3]);
            fprintf(stderr, "[light] draw of %u verts (numcol %u, v0 col %08X %08X): chan0 cctrl=%04X actrl=%04X mat=%08X amb=%08X | chan1 cctrl=%04X actrl=%04X mat=%08X amb=%08X\n", d.count,
                    g_numcol, v0.col[0], v0.col[1], g_chan[0].cctrl, g_chan[0].actrl, tw(XF_REGS, 0x0C), tw(XF_REGS, 0x0A), g_chan[1].cctrl, g_chan[1].actrl, tw(XF_REGS, 0x0D), tw(XF_REGS, 0x0B));
            for (int c = 0; c < 2; c++) {
                uint32_t ctrl = g_chan[c].cctrl | g_chan[c].actrl;
                uint32_t mask = ((ctrl >> 2) & 0xF) | (((ctrl >> 11) & 0xF) << 4);
                for (int i = 0; i < 8; i++) {
                    if (!(mask & (1u << i))) continue;
                    load_light(i);
                    const LightParams& L = g_lights[i];
                    fprintf(stderr, "[light]   chan%d light%d col=%08X pos=%.1f,%.1f,%.1f dir=%.2f,%.2f,%.2f cos=%.2f,%.2f,%.2f dist=%.2f,%.2f,%.2f\n", c, i, tw(XF_LIGHT, i * 0x10 + 3),
                            L.pos.x, L.pos.y, L.pos.z, L.dir.x, L.dir.y, L.dir.z, L.cosatt.x, L.cosatt.y, L.cosatt.z, L.distatt.x, L.distatt.y, L.distatt.z);
                }
            }
        }
    }
    }
    t_plan_valid = true;
    memcpy(t_plan_snap, d.snap, sizeof(t_plan_snap));
    if (xfstats_on()) count_draw_stats(d);
    t_gpu_texgen = d.texgen != 0;
    GpuVertex* out = b.verts.data() + d.first_out;
    if (d.dec) {
        // Decoded by the vertex shader (Vertex decode on the GPU). What is left: the texgen
        // set, and the view-space positions the flat pass reads back, from Batch::raw.
        if (d.texgen_owner) fill_texgen_set(b.texgens.data() + (d.texgen - 1), d.pnmtx0, d.texmtx0);
        if (d.pnmtx0 != g_mtx_cached) load_matrices(d.pnmtx0);
        const DecodeDesc& D = b.decs[d.dec - 1];
        auto view = [&](uint32_t i) {
            InVertex v;
            dec_position(b, D, b.decparts[d.dec_part], d.dec_rec, i, v.pos);
            const Vec3 p = view_position(v);
            out[i].pos[0] = p.x; out[i].pos[1] = p.y; out[i].pos[2] = p.z;
            out[i].src_idx = ~0u;
            out[i].src_draw = t_draw_seq;
        };
        view(0);
        for (uint32_t i = d.count > 4 ? d.count - 4 : 1; i < d.count; i++) view(i);
        return;
    }
    uint32_t stride = 0;
    uint8_t* dst = packed_dest(b, d.cmd, d.first_out, stride);
    if (d.packed) {
        // Decoded into its packed vertices already (decode_packed). What is left: the texgen
        // set, a lit draw's normals into view space, as transform_vertex takes them, and the
        // view-space positions the flat pass reads back (below).
        if (d.texgen_owner) fill_texgen_set(b.texgens.data() + (d.texgen - 1), d.pnmtx0, d.texmtx0);
        if (d.pnmtx0 != g_mtx_cached) load_matrices(d.pnmtx0);
        if (d.lit && d.has_nrm) {
            const float* nm = g_nrmmtx;
            uint8_t* q = dst + offsetof(GpuVertex, nrm);
            for (uint32_t i = 0; i < d.count; i++, q += stride) {
                float a[3];
                memcpy(a, q, sizeof(a));
                const Vec3 n = normalize(v3(nm[0] * a[0] + nm[1] * a[1] + nm[2] * a[2],
                                            nm[3] * a[0] + nm[4] * a[1] + nm[5] * a[2],
                                            nm[6] * a[0] + nm[7] * a[1] + nm[8] * a[2]));
                const float w[3] = {n.x, n.y, n.z};
                memcpy(q, w, sizeof(w));
            }
        }
        auto view = [&](uint32_t i) {
            InVertex v;
            memcpy(v.pos, dst + (size_t)i * stride, sizeof(v.pos));
            const Vec3 p = view_position(v);
            out[i].pos[0] = p.x; out[i].pos[1] = p.y; out[i].pos[2] = p.z;
            out[i].src_idx = ~0u;
            out[i].src_draw = t_draw_seq;
        };
        view(0);
        for (uint32_t i = d.count > 4 ? d.count - 4 : 1; i < d.count; i++) view(i);
        return;
    }
    const InVertex* in = pd.in.data() + d.first_in;
    if (d.texgen_owner && d.count) fill_texgen_set(b.texgens.data() + (d.texgen - 1), in[0].pnmtx, in[0].texmtx);
    if (!dst) {
        for (uint32_t i = 0; i < d.count; i++) {
            transform_vertex(in[i], out[i], d.has_nrm, 8);
            out[i].src_idx = in[i].pos_idx;
            out[i].src_draw = t_draw_seq;
        }
        return;
    }
    // Straight into the draw's packed vertices, which are a GpuVertex's leading bytes
    // (Batch::packed). Batch::verts gets what the renderer reads back: the position, and
    // where the vertex came from for the draw log -- and the whole record for a 2D draw,
    // whose texture coordinates fit_uv_gradients reads, and under GCN_DRAWLOG. Each vertex
    // used to be written whole into Batch::verts and then copied: 136 bytes a vertex of
    // memory traffic more, and the copy's wide load stalled on the narrow stores just made
    // to what it read. That copy was the transform threads' largest single cost.
    static const bool full_verts = getenv("GCN_DRAWLOG") != nullptr;
    const bool full = full_verts || !t_persp;
    const uint32_t nout = (stride - kPackedHead) / 12;
    uint8_t* const first = dst;
    if (d.gpu_xf) {
        // Model space into the packed vertices; Batch::verts gets the view-space position of
        // the vertices the flat pass reads back (see The transform on the GPU).
        for (uint32_t i = 0; i < d.count; i++, dst += stride)
            transform_vertex(in[i], *reinterpret_cast<GpuVertex*>(dst), d.has_nrm, nout, true);
        auto view = [&](uint32_t i) {
            if (in[i].pnmtx != g_mtx_cached) load_matrices(in[i].pnmtx);
            const Vec3 p = view_position(in[i]);
            out[i].pos[0] = p.x; out[i].pos[1] = p.y; out[i].pos[2] = p.z;
            out[i].src_idx = in[i].pos_idx;
            out[i].src_draw = t_draw_seq;
        };
        view(0);
        for (uint32_t i = d.count > 4 ? d.count - 4 : 1; i < d.count; i++) view(i);
        return;
    }
    for (uint32_t i = 0; i < d.count; i++, dst += stride) {
        GpuVertex& pv = *reinterpret_cast<GpuVertex*>(dst);
        transform_vertex(in[i], pv, d.has_nrm, nout);
        GpuVertex& o = out[i];
        if (full) {
            memcpy(&o, dst, stride);
            for (uint32_t t = nout; t < 8; t++) { o.tex[t][0] = o.tex[t][1] = 0; o.tex[t][2] = 1; }
        } else {
            memcpy(o.pos, pv.pos, sizeof(o.pos));
        }
        o.src_idx = in[i].pos_idx;
        o.src_draw = t_draw_seq;
    }
    line_point_tex_offset(b, d.cmd, first, stride, d.count);
}

static void transform_range(const Pending& pd, size_t lo, size_t hi, Batch& b) {
    t_plan_valid = false;
    for (size_t i = lo; i < hi; i++) transform_draw(pd, pd.draws[i], b);
    if (xfstats_on()) flush_draw_stats();
}

// A frame's draws, handed out a chunk at a time to whichever of the worker and its helpers
// is free. They were split into equal shares of vertices, one per thread, but a vertex's
// cost varies severalfold with its lighting and texgens: in a scene of lit, skinned models
// beside plain ones one share took two and a half times the other, and the thread with the
// light share sat idle while the frame waited on the heavy one.
struct XfShare {
    const Pending* pd;
    Batch* batch;
    size_t n;
    std::atomic<size_t> next{0};
};
static void transform_share(XfShare& s) {
    constexpr size_t kChunk = 128;   // draws: most are 4-8 vertices, a few thousands
    for (;;) {
        const size_t lo = s.next.fetch_add(kChunk, std::memory_order_relaxed);
        if (lo >= s.n) return;
        transform_range(*s.pd, lo, std::min(s.n, lo + kChunk), *s.batch);
    }
}

// Helpers that take a share of each frame alongside the worker.
struct XfHelper {
    std::thread thread;
    std::mutex m;
    std::condition_variable cv;
    XfShare* share = nullptr;
    bool busy = false;
};
static std::vector<std::unique_ptr<XfHelper>> g_helpers;

static void helper_main(XfHelper* h) {
    plat_thread_role(ThreadRole::RenderWorker, "gx-transform");
    for (;;) {
        std::unique_lock<std::mutex> lk(h->m);
        h->cv.wait(lk, [h] { return h->busy && h->share; });
        XfShare* share = h->share;
        lk.unlock();
        transform_share(*share);
        lk.lock();
        h->share = nullptr;
        h->busy = false;
        h->cv.notify_all();
    }
}

static void transform_pending(const Pending& pd, Batch& b) {
    static const int threads = [] {
        // By default half the host's hardware threads, two to four: a frame's transform took
        // 8.7 ms on two and 5.0 on four (an eight-thread desktop, 368k vertices), which is
        // the difference between 120 frames a second and less at a raised refresh rate.
        // Two on Android, as it was tuned for the headset.
        const char* e = getenv("GCN_XF_THREADS");
#ifdef __ANDROID__
        const int def = 2;
#else
        const int def = std::clamp((int)std::thread::hardware_concurrency() / 2, 2, 4);
#endif
        const int n = e ? atoi(e) : def;
        return n < 1 ? 1 : n > 8 ? 8 : n;
    }();
    while ((int)g_helpers.size() < threads - 1) {
        auto h = std::make_unique<XfHelper>();
        h->thread = std::thread(helper_main, h.get());
        h->thread.detach();
        g_helpers.push_back(std::move(h));
    }
    const size_t n = pd.draws.size();
    if (threads == 1 || n < 64) {
        transform_range(pd, 0, n, b);
        return;
    }
    XfShare share;
    share.pd = &pd;
    share.batch = &b;
    share.n = n;
    for (int k = 1; k < threads; k++) {
        XfHelper* h = g_helpers[k - 1].get();
        std::lock_guard<std::mutex> lk(h->m);
        h->share = &share;
        h->busy = true;
        h->cv.notify_all();
    }
    transform_share(share);
    for (int k = 1; k < threads; k++) {
        XfHelper* h = g_helpers[k - 1].get();
        std::unique_lock<std::mutex> lk(h->m);
        h->cv.wait(lk, [h] { return !h->busy; });
    }
}

// The worker: transforms each submitted frame, then hands it to the renderer, in order.
struct XfJob {
    std::unique_ptr<Batch> batch;
    std::unique_ptr<Pending> pending;
};
static std::mutex g_xf_mutex;
static std::condition_variable g_xf_cv;
static std::deque<XfJob> g_xf_jobs;
// GCN_XF_DEPTH=n (default 1): how many frames may wait for the transform. Diagnostics.
static const size_t kMaxXfJobs = getenv("GCN_XF_DEPTH") ? (size_t)std::max(1, atoi(getenv("GCN_XF_DEPTH"))) : 1;

static void xf_worker() {
    plat_thread_role(ThreadRole::RenderWorker, "gx-transform");
    for (;;) {
        XfJob job;
        {
            std::unique_lock<std::mutex> lk(g_xf_mutex);
            g_xf_cv.wait(lk, [] { return !g_xf_jobs.empty(); });
            job = std::move(g_xf_jobs.front());
        }
        if (!job.pending) {  // nothing to transform; queued to keep its place (flush_batch)
            submit_batch(std::move(job.batch));
            std::lock_guard<std::mutex> lk(g_xf_mutex);
            g_xf_jobs.pop_front();
            g_xf_cv.notify_all();
            continue;
        }
        const auto t0 = std::chrono::steady_clock::now();
        transform_pending(*job.pending, *job.batch);
        if (frametime_on()) {
            size_t nv = 0;   // not in.size(): a packed draw has no InVertex (decode_packed)
            for (const XfDraw& d : job.pending->draws) nv += d.count;
            fprintf(stderr, "[xf] %zu draws, %zu vertices transformed in %.2fms\n", job.pending->draws.size(), nv, ms_since(t0));
        }
        if (xfstats_on()) {
            static uint32_t frames;
            if (++frames % 64 == 0) {
                std::lock_guard<std::mutex> lk(g_stats_mutex);
                const XfStats& S = g_stats;
                const double k = 1.0 / 64;
                fprintf(stderr, "[xfstats] per frame: verts %.0f (nrm %.0f lit %.0f alit %.0f) light evals %.0f  texgens %.0f (post %.0f emboss %.0f, on the GPU %.0f)\n",
                        S.verts * k, S.nrm * k, S.lit * k, S.alit * k, S.lights * k, S.texgens * k, S.post * k, S.emboss * k, S.gpu * k);
                g_stats = XfStats{};
            }
        }
        recycle_pending(std::move(job.pending));
        submit_batch(std::move(job.batch));
        {
            std::lock_guard<std::mutex> lk(g_xf_mutex);
            g_xf_jobs.pop_front();
            g_xf_cv.notify_all();
        }
    }
}

// Hands a finished frame to the worker, waiting while it has kMaxXfJobs in hand: like the
// render queue, a bound and not a hint.
static void submit_for_transform(std::unique_ptr<Batch> b, std::unique_ptr<Pending> pd) {
    // decode_flush decodes into the current Pending; by now it has been taken from
    // g_pending, so the caller flushes first (see the callers).
    static const bool started = [] {
        std::thread(xf_worker).detach();
        return true;
    }();
    (void)started;
    std::unique_lock<std::mutex> lk(g_xf_mutex);
    StallTimer stall(Stall::XfFull);
    g_xf_cv.wait(lk, [] { return g_xf_jobs.size() < kMaxXfJobs; });
    g_xf_jobs.push_back({std::move(b), std::move(pd)});
    g_xf_cv.notify_all();
}

// ---------------------------------------------------------------------------
// Deferred vertex decode
//
// Decoding a frame's vertices was the front end's largest cost, and most of it waiting on
// memory: a frame of 370k vertices wrote ~50 MB of InVertex records. The hardware reads a
// draw's vertex arrays some time after the draw is issued, and a game reuses an array
// only after the GPU has signalled that it is done with it (a draw-done, or a token it
// reads). So a draw's decode can wait until the front end is about to be idle or the guest
// is waiting on it, and the draws queued by then are decoded together on several threads
// (decode_flush). The front end keeps a copy of each draw's records (a few bytes a vertex),
// its layout and what it reads from the state (DecodeCtx); the first and last vertices are
// still decoded at once, for what the front end reads of them (the first's matrix index,
// the last's normal that a following draw without one inherits). gx/fifo.cpp moves the
// guest's waits onto the decode: see g_fe_decoded there.
//
// GCN_DECODE_DEFER=0 decodes every draw when it is made, as before.
// ---------------------------------------------------------------------------
struct DeferredDecode {
    Layout L;
    DecodeCtx ctx;
    uint32_t first_in, count;
    size_t rec_off;              // into g_defer_recs
    // Into the batch's packed vertices instead (decode_packed): at this byte offset of
    // Batch::packed, at this stride.
    bool packed = false;
    size_t packed_off = 0;
    uint32_t stride = 0;
    PackedPlan pp{};
};
static std::vector<DeferredDecode> g_defer;
static std::vector<uint8_t> g_defer_recs;
// One deferred draw, into the Pending or into the batch's packed vertices (`packed_base`,
// the current batch's Batch::packed, which no one resizes while a flush runs).
static void decode_deferred(const DeferredDecode& d, Pending* pd, uint8_t* packed_base) {
    if (d.packed) decode_packed(d.L, g_defer_recs.data() + d.rec_off, d.count, packed_base + d.packed_off, d.stride, d.ctx, d.pp);
    else decode_draw(d.L, g_defer_recs.data() + d.rec_off, d.count, pd->in.data() + d.first_in, d.ctx);
}

static bool decode_defer_on() {
    static const bool on = !(getenv("GCN_DECODE_DEFER") && atoi(getenv("GCN_DECODE_DEFER")) == 0) &&
                           !getenv("GCN_DECODE_OLD");
    return on && g_fe_threaded && !xf_sync();
}

namespace {
// The pool: helpers that run a round's items by index until none are left. A round is the
// deferred draws' decodes together with the scans of the draws decoded on the GPU
// (dec_scan), or the copies of their arrays (dec_copy).
struct DecodePool {
    std::mutex m;
    std::condition_variable cv, done_cv;
    uint64_t gen = 0;
    int finished = 0;   // helpers through the current round
    std::atomic<size_t> next{0};
    size_t items = 0;
    void (*task)(size_t) = nullptr;
};
DecodePool g_dpool;
// What a round's items work on: the flush's Pending, and the batch's packed vertices and
// raw bytes, which no one resizes while a round runs.
Pending* g_round_pd;
uint8_t* g_round_packed;
uint8_t* g_round_raw;
size_t g_round_raw_size;

void round_some() {
    for (;;) {
        const size_t i = g_dpool.next.fetch_add(1, std::memory_order_relaxed);
        if (i >= g_dpool.items) return;
        g_dpool.task(i);
    }
}

void decode_helper() {
    plat_thread_role(ThreadRole::RenderWorker, "gx-decode");
    uint64_t seen = 0;
    for (;;) {
        {
            std::unique_lock<std::mutex> lk(g_dpool.m);
            g_dpool.cv.wait(lk, [&] { return g_dpool.gen != seen; });
            seen = g_dpool.gen;
        }
        round_some();
        {
            std::lock_guard<std::mutex> lk(g_dpool.m);
            g_dpool.finished++;
        }
        g_dpool.done_cv.notify_all();
    }
}

// `items` of `task`, on the front end's thread and, when `wide`, the pool's too.
void run_round(size_t items, void (*task)(size_t), bool wide) {
    if (!items) return;
    if (!wide) {
        for (size_t i = 0; i < items; i++) task(i);
        return;
    }
    static const int helpers = [] {
        const int n = std::clamp((int)std::thread::hardware_concurrency() / 2, 2, 4) - 1;
        for (int k = 0; k < n; k++) std::thread(decode_helper).detach();
        return n;
    }();
    {
        std::lock_guard<std::mutex> lk(g_dpool.m);
        g_dpool.next = 0;
        g_dpool.items = items;
        g_dpool.task = task;
        g_dpool.finished = 0;
        g_dpool.gen++;
    }
    g_dpool.cv.notify_all();
    round_some();
    // Every helper goes through the round, work or none, before the lists are touched
    // again: one that woke late must not find the next frame's draws half appended.
    std::unique_lock<std::mutex> lk(g_dpool.m);
    g_dpool.done_cv.wait(lk, [] { return g_dpool.finished == helpers; });
}

// The first round's items: the GPU-decoded draws' scans, then the deferred decodes.
void first_round_item(size_t i) {
    if (i < g_dec_draws.size()) dec_scan(g_dec_draws[i], g_round_raw, g_round_raw_size);
    else decode_deferred(g_defer[i - g_dec_draws.size()], g_round_pd, g_round_packed);
}
void copy_item(size_t i) { dec_copy(g_dec_copies[i], g_round_raw); }
}  // namespace

// Decodes every deferred draw, and copies what the draws decoded on the GPU read of their
// arrays, on the front end's thread and the pool's.
void decode_flush() {
    if (g_defer.empty() && g_dec_draws.empty()) return;
    Pending& pd = pending();
    Batch* const b = g_batch.get();
    g_round_pd = &pd;
    g_round_packed = b ? b->packed.data() : nullptr;
    g_round_raw = b ? b->raw.data() : nullptr;
    g_round_raw_size = b ? b->raw.size() : 0;
    size_t verts = 0, dec_verts = 0;
    for (const auto& d : g_defer) verts += d.count;
    for (const auto& d : g_dec_draws) dec_verts += d.count;
    // A handful of vertices is not worth waking anyone for. A scan is a few instructions a
    // vertex, so it takes many more: the front end, faster with the decode on the GPU, idles
    // and flushes some thirty times a frame, and waking the pool for each was most of what
    // the pool did.
    run_round(g_dec_draws.size() + g_defer.size(), first_round_item, verts >= 2048 || dec_verts >= 65536);
    if (b && !g_dec_draws.empty()) {
        dec_place(*b);
        g_round_raw = b->raw.data();
        size_t bytes = 0;
        for (const auto& c : g_dec_copies) bytes += c.len;
        run_round(g_dec_copies.size(), copy_item, bytes >= (1u << 20));
    }
    g_defer.clear();
    g_defer_recs.clear();
    g_dec_draws.clear();
    g_dec_copies.clear();
}

// ---------------------------------------------------------------------------
// Draw
// ---------------------------------------------------------------------------

static void draw_impl(const DrawCall& dc);

void renderer_draw(const DrawCall& dc) {
    if (!frametime_on()) { draw_impl(dc); return; }
    const auto t0 = std::chrono::steady_clock::now();
    draw_impl(dc);
    g_fe_ms += ms_since(t0);
    g_fe_draws++;
}

static void draw_impl(const DrawCall& dc) {
    if (dc.count == 0) return;
    const Layout& L = layout_for(dc.vat);
    load_decode_defaults();
    const uint8_t* p = dc.data;
    g_draw_seq++;
    Pending& pd = pending();
    static const bool decode_old = getenv("GCN_DECODE_OLD") != nullptr;
    static const uint32_t vtxlog_frame = getenv("GCN_VTXLOG") ? (uint32_t)atoi(getenv("GCN_VTXLOG")) : 0;
    const bool vtxlog_now = vtxlog_frame && g_frame_counter == vtxlog_frame;
    // Whether the GPU transforms the draw and generates its texgens: decided before the
    // decode, since such a draw may be decoded straight into its packed vertices
    // (decode_packed). Both are functions of the registers and the records alone.
    const bool gpu_texgen = gpu_texgen_rule(L, dc);
    const uint8_t gpu_xf = gpu_xf_rule(L, dc, L.pnmtx ? p[L.off_pnmtx] : g_defpnmtx);
    const bool packed = gpu_xf && packed_decode_on() && !decode_old && L.vsize == dc.stride && !vtxlog_now &&
                        (gpu_texgen || (g_state.xf_regs[0x3F] & 15) == 0) && index_count(dc.prim, dc.count) != 0;
    const uint32_t first_in = (uint32_t)pd.in.size();
    if (!packed) pd.in.resize(first_in + dc.count);
    InVertex* const g_in = pd.in.data() + first_in;
    // The first vertex, for its matrix index, and the last, for the normal the next draw
    // inherits: decoded now even when the rest waits (DeferredDecode).
    InVertex v_first, v_last;
    // A packed draw's decode, made once its command has a place (see the end).
    DecodeCtx packed_ctx;
    PackedPlan packed_pp{};
    size_t packed_rec = 0;
    // Or by the vertex shader (Vertex decode on the GPU), from its records here in Batch::raw.
    bool dec = false;
    uint32_t dec_rec = 0;
    if (packed) {
        packed_ctx = decode_ctx(L);
        packed_pp = packed_plan(gpu_lit_rule([](uint32_t r) { return g_state.xf_regs[r]; }));
        const int level = gpu_decode_level();
        if (level > 0 && (level >= 2 || !(packed_pp.lit && L.nrm_desc)) && batch().raw.size() < kRawMax) {
            Batch& rb = batch();
            dec = true;
            dec_rec = (uint32_t)rb.raw.size();
            rb.raw.resize(rb.raw.size() + (size_t)dc.count * L.vsize);
            memcpy(rb.raw.data() + dec_rec, p, (size_t)dc.count * L.vsize);
        } else if (decode_defer_on()) {
            packed_rec = g_defer_recs.size();
            g_defer_recs.insert(g_defer_recs.end(), p, p + (size_t)dc.count * L.vsize);
        }
        const uint8_t* q = p;
        decode_vertex(L, q, v_first);
        q = p + (size_t)(dc.count - 1) * L.vsize;
        decode_vertex(L, q, v_last);
    } else if (!decode_old && L.vsize == dc.stride && decode_defer_on() && !vtxlog_now) {
        const size_t off = g_defer_recs.size();
        g_defer_recs.insert(g_defer_recs.end(), p, p + (size_t)dc.count * L.vsize);
        g_defer.push_back({L, decode_ctx(L), first_in, dc.count, off});
        const uint8_t* q = p;
        decode_vertex(L, q, v_first);
        q = p + (size_t)(dc.count - 1) * L.vsize;
        decode_vertex(L, q, v_last);
    } else {
        if (!decode_old && L.vsize == dc.stride) decode_draw(L, p, dc.count, g_in, decode_ctx(L));
        else for (uint32_t i = 0; i < dc.count; i++) decode_vertex(L, p, g_in[i]);
        v_first = g_in[0];
        v_last = g_in[dc.count - 1];
    }
    if (L.nrm_desc) {
        const InVertex& last = v_last;
        memcpy(g_last_nrm, last.nrm, sizeof(g_last_nrm));
        if (L.nbt) { memcpy(g_last_bin, last.bin, sizeof(g_last_bin)); memcpy(g_last_tan, last.tan, sizeof(g_last_tan)); }
    }
    // GCN_VTXLOG=<frame> prints each draw of that frame as the front end sees it: the
    // primitive, vertex layout, the first vertices' raw indices and positions, and the
    // position matrix each of them selects -- what the renderer's draw log cannot show,
    // since it only sees the transformed result.
    static const uint32_t vtxlog = getenv("GCN_VTXLOG") ? (uint32_t)atoi(getenv("GCN_VTXLOG")) : 0;
    if (vtxlog && g_frame_counter == vtxlog) {
        static uint32_t n;
        fprintf(stderr, "[vtx] %u prim=%02X vat=%u count=%u pnmtx=%u pos(desc=%u fmt=%u cnt=%u scale=%g) nrm(desc=%u) tex0(desc=%u) base0=%08X stride0=%u tex0addr=%08X\n",
                n++, dc.prim, dc.vat, dc.count, L.pnmtx, L.pos_desc, L.pos_fmt, L.pos_cnt, L.pos_scale, L.nrm_desc,
                L.tex_desc[0], g_state.cp[0xA0], g_state.cp[0xB0], (g_state.bp[0x94] & 0x1FFFFF) << 5);
        {
            // The first bytes of the position array, so a vertex buffer full of nonsense
            // can be told from an index pointing at the wrong one.
            const uint8_t* q = phys_ptr(g_state.cp[0xA0]);
            fprintf(stderr, "      posarray:");
            for (int i = 0; i < 32; i++) fprintf(stderr, "%s%02X", (i % 4) ? "" : " ", q[i]);
            fprintf(stderr, "\n");
        }
        // Near-duplicate positions within the draw: two vertices closer than 0.05 units
        // but not identical. Printed with their raw bytes, so a pair the model really
        // holds can be told from one the decode produced.
        for (uint32_t i = 0; i < dc.count; i++)
            for (uint32_t j = i + 1; j < dc.count; j++) {
                const float dx = g_in[i].pos[0] - g_in[j].pos[0], dy = g_in[i].pos[1] - g_in[j].pos[1], dz = g_in[i].pos[2] - g_in[j].pos[2];
                const float d2 = dx * dx + dy * dy + dz * dz;
                if (d2 > 0.0f && d2 < 0.05f * 0.05f && L.pos_desc >= 2 && g_in[i].pos_idx != g_in[j].pos_idx) {
                    const uint8_t* a = phys_ptr(g_state.cp[0xA0] + g_in[i].pos_idx * g_state.cp[0xB0]);
                    const uint8_t* bq = phys_ptr(g_state.cp[0xA0] + g_in[j].pos_idx * g_state.cp[0xB0]);
                    fprintf(stderr, "      neardup v%u(idx %u) v%u(idx %u) d=%.4f raw %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X | %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X\n",
                            i, g_in[i].pos_idx, j, g_in[j].pos_idx, sqrtf(d2),
                            a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11],
                            bq[0], bq[1], bq[2], bq[3], bq[4], bq[5], bq[6], bq[7], bq[8], bq[9], bq[10], bq[11]);
                }
            }
        // The texgens: each one's XF info and post word, and the texture matrix the first
        // vertex selects for it, with that vertex's normal and first coordinate -- enough to
        // work a coordinate out by hand.
        {
            const uint32_t ntex = g_state.xf_regs[0x3F] & 15;
            const InVertex& v0 = g_in[0];
            if (dc.count)
                fprintf(stderr, "      ntex=%u dualtex=%u v0 nrm=%.3f,%.3f,%.3f tex0=%.3f,%.3f\n", ntex,
                        g_state.xf_regs[0x12] & 1, v0.nrm[0], v0.nrm[1], v0.nrm[2], v0.tex[0][0], v0.tex[0][1]);
            for (uint32_t t = 0; t < ntex && t < 8 && dc.count; t++) {
                const uint32_t info = g_state.xf_regs[0x40 + t], post = g_state.xf_regs[0x50 + t];
                const uint32_t m = (v0.texmtx[t] & 63) * 4;
                fprintf(stderr, "      texgen%u info=%05X (type %u src %u form %u proj %u) post=%03X mtx%u | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f\n",
                        t, info, (info >> 4) & 7, (info >> 7) & 31, (info >> 2) & 1, (info >> 1) & 1, post, v0.texmtx[t] & 63,
                        xf_f(m), xf_f(m + 1), xf_f(m + 2), xf_f(m + 3), xf_f(m + 4), xf_f(m + 5), xf_f(m + 6), xf_f(m + 7),
                        xf_f(m + 8), xf_f(m + 9), xf_f(m + 10), xf_f(m + 11));
                if (g_state.xf_regs[0x12] & 1) {
                    const uint32_t pm = 0x500 + (post & 63) * 4;
                    fprintf(stderr, "        post%u%s | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f\n", post & 63,
                            (post >> 8) & 1 ? " normalized" : "", xf_f(pm), xf_f(pm + 1), xf_f(pm + 2), xf_f(pm + 3),
                            xf_f(pm + 4), xf_f(pm + 5), xf_f(pm + 6), xf_f(pm + 7), xf_f(pm + 8), xf_f(pm + 9), xf_f(pm + 10), xf_f(pm + 11));
                }
            }
        }
        uint32_t seen = 0xFFFFFFFF;
        for (uint32_t i = 0; i < dc.count && i < 12; i++) {
            const InVertex& v = g_in[i];
            fprintf(stderr, "      v%u pnmtx=%u idx=%u pos=%.2f,%.2f,%.2f\n", i, v.pnmtx, v.pos_idx, v.pos[0], v.pos[1], v.pos[2]);
            if (v.pnmtx != seen) {
                seen = v.pnmtx;
                const uint32_t m = (v.pnmtx & 63) * 4;
                fprintf(stderr, "      mtx%u | %.3f %.3f %.3f %.2f | %.3f %.3f %.3f %.2f | %.3f %.3f %.3f %.2f\n", v.pnmtx,
                        xf_f(m), xf_f(m + 1), xf_f(m + 2), xf_f(m + 3), xf_f(m + 4), xf_f(m + 5), xf_f(m + 6), xf_f(m + 7),
                        xf_f(m + 8), xf_f(m + 9), xf_f(m + 10), xf_f(m + 11));
            }
        }
    }
    // Transformed straight into the batch, each vertex once; the primitive's shape is
    // expressed by the indices below.
    Batch& b = batch();
    const uint32_t base = (uint32_t)b.verts.size();
    b.verts.resize(base + dc.count);
    XfDraw d;
    d.first_in = first_in;
    d.first_out = base;
    d.count = dc.count;
    d.seq = g_draw_seq;
    d.has_nrm = L.nrm_desc != 0;
    for (int c = 0; c < 2; c++) { d.col_desc[c] = (uint8_t)L.col_desc[c]; d.col_fmt[c] = (uint8_t)L.col_fmt[c]; }
    d.cmd = ~0u;
    d.packed = packed;
    d.lit = packed && packed_pp.lit;
    d.pnmtx0 = v_first.pnmtx;
    memcpy(d.texmtx0, v_first.texmtx, sizeof(d.texmtx0));
    d.dec = 0;
    d.dec_rec = dec_rec;
    d.dec_part = 0;
    for (int r = 0; r < XF_REGIONS; r++) {
        if (pd.snap_gen[r] != g_state.xf_gen[r]) {
            const uint32_t* src = (r == XF_REGS ? g_state.xf_regs : g_state.xf_mem) + kXfBase[r];
            const uint32_t* gens = g_state.xf_block_gen + (r == XF_REGS ? kXfRegBlocks : 0) + kXfBase[r] / 16;
            const uint32_t nb = kXfLen[r] / 16;
            for (uint32_t k = 0; k < nb; k++) {
                if (pd.blk_gen[r][k] == gens[k]) continue;
                pd.blk_off[r][k] = (uint32_t)pd.snap.size();
                pd.snap.insert(pd.snap.end(), src + 16 * k, src + 16 * k + 16);
                pd.blk_gen[r][k] = gens[k];
            }
            pd.snap_off[r] = (uint32_t)pd.snap.size();
            pd.snap.insert(pd.snap.end(), pd.blk_off[r], pd.blk_off[r] + nb);
            pd.snap_gen[r] = g_state.xf_gen[r];
        }
        d.snap[r] = pd.snap_off[r];
    }
    // Texgens on the GPU: a set for the draw, the last one's again while the registers and
    // the matrix memories are the snapshots it was made from and the position matrix is the
    // same (widescreen's move depends on it; see fill_texgen_set). A new batch starts empty.
    d.texgen = 0;
    d.texgen_owner = false;
    if (gpu_texgen) {
        static uint32_t c_key[4], c_texgen;
        static size_t c_size;
        const uint32_t key[4] = {d.snap[XF_REGS], d.snap[XF_MTX], d.snap[XF_POST], v_first.pnmtx};
        if (!b.texgens.empty() && b.texgens.size() == c_size && memcmp(key, c_key, sizeof(key)) == 0) {
            d.texgen = c_texgen;
        } else {
            d.texgen = (uint32_t)b.texgens.size() + 1;
            d.texgen_owner = true;
            b.texgens.resize(b.texgens.size() + kTexgenSetFloats(g_state.xf_regs[0x3F] & 15));
            memcpy(c_key, key, sizeof(key));
            c_texgen = d.texgen;
            c_size = b.texgens.size();
        }
    }
    d.gpu_xf = gpu_xf;
    pd.draws.push_back(d);
    if (xf_sync()) {
        t_plan_valid = false;  // snapshots restart every frame; no carrying a plan over
        transform_draw(pd, d, b);
    }
    GpuVertex* out = b.verts.data() + base;

    // GCN_MTXLOG=<n> prints the position matrix and projection of every draw in the nth
    // presented frame. The timebase is wall-clock driven, so frame N is a slightly
    // different moment in every run; pick a frame well inside a steady scene.
    // Whether the draw's position matrix places it in view space, and which entry of the
    // batch's matrix list it is: both functions of the matrix alone, so they are kept while
    // neither the matrix index nor XF's matrix memory has changed -- the common case, since
    // a model's draws follow one another under one matrix.
    static uint32_t c_gen = 0, c_pnmtx = ~0u, c_mtx = 0;
    static size_t c_mtxs_size = ~(size_t)0;
    static bool c_view_space = false;
    const uint32_t pnmtx0 = v_first.pnmtx;
    const bool mtx_cached = c_gen == g_state.xf_gen[XF_MTX] && c_pnmtx == pnmtx0 && c_mtxs_size == b.mtxs.size();
    if (!mtx_cached) c_view_space = pos_matrix_is_view_space(pnmtx0);
    uint32_t state = snapshot_state(c_view_space);
    if (g_mtxlog) {
        // GCN_WATCH=a,b,c prints those guest addresses every frame. Sparse snapshots cannot
        // tell a steady flag from one that blinks, so this samples every frame.
        static const char* watch = getenv("GCN_WATCH");
        static uint32_t watch_last_frame = ~0u;
        if (watch && g_frame_counter != watch_last_frame) {
            watch_last_frame = g_frame_counter;
            fprintf(stderr, "[watch] f%u", g_frame_counter);
            for (const char* s = watch; s && *s;) {
                const uint32_t a = (uint32_t)strtoul(s, nullptr, 0);
                fprintf(stderr, " %#x=%08x", a, mem_r32(a));
                const char* c = strchr(s, ',');
                s = c ? c + 1 : nullptr;
            }
            fprintf(stderr, "\n");
        }
        if (g_frame_counter == g_mtxlog) g_mtx_draw = 0;
    }
    if (mtxlog_frame()) {
        const uint32_t m = (v_first.pnmtx & 63) * 4;
        const PixelState& ps = b.states[state];
        fprintf(stderr, "[mtx] %3u n=%4u pnmtx=%2u st=%u | %8.3f %8.3f %8.3f %10.2f | %8.3f %8.3f %8.3f %10.2f"
                " | %8.3f %8.3f %8.3f %10.2f | out0=%.1f,%.1f,%.1f |",
                g_mtx_draw, dc.count, v_first.pnmtx & 63, state,
                xf_f(m + 0), xf_f(m + 1), xf_f(m + 2), xf_f(m + 3),
                xf_f(m + 4), xf_f(m + 5), xf_f(m + 6), xf_f(m + 7),
                xf_f(m + 8), xf_f(m + 9), xf_f(m + 10), xf_f(m + 11),
                out[0].pos[0], out[0].pos[1], out[0].pos[2]);
        // The textures too: a model is recognised by what it is textured with, so this
        // is what ties a draw in one pass to the same model drawn in another.
        for (int i = 0; i < 8; i++)
            if (ps.tex_id[i]) fprintf(stderr, " t%d=%u%s", i, ps.tex_id[i], ps.tex_is_efb[i] ? "*" : "");
        fprintf(stderr, "\n");
        fprintf(stderr, "[prj] %3u type=%d %9.4f %9.4f %9.4f %9.4f %9.4f %9.4f\n", g_mtx_draw,
                (int)g_state.xf_regs[0x26], xfr_f(0x20), xfr_f(0x21), xfr_f(0x22),
                xfr_f(0x23), xfr_f(0x24), xfr_f(0x25));
        g_mtx_draw++;
    }

    // GCN_PNMLOG=a-b lists the position matrices a frame actually uses, one line each time
    // the matrix changes, over a window of frames. What it is for: an object the game
    // places in front of the camera is told apart from world geometry by its rotation
    // being identity, so anything camera-attached that *animates* is misread as world
    // geometry for as long as it moves. This is how to see that happen.
    static int pnm_lo = -1, pnm_hi = -1;
    static bool pnm_parsed = false;
    if (!pnm_parsed) {
        pnm_parsed = true;
        if (const char* r = getenv("GCN_PNMLOG")) {
            pnm_lo = atoi(r);
            const char* dash = strchr(r, '-');
            pnm_hi = dash ? atoi(dash + 1) : pnm_lo;
        }
    }
    if (pnm_lo >= 0 && (int)g_frame_counter >= pnm_lo && (int)g_frame_counter <= pnm_hi &&
        dc.count) {
        const uint32_t m = (v_first.pnmtx & 63) * 4;
        static float last[12];
        static uint32_t last_frame = ~0u;
        float cur[12];
        for (int i = 0; i < 12; i++) cur[i] = xf_f(m + i);
        if (g_frame_counter != last_frame || memcmp(cur, last, sizeof(cur)) != 0) {
            memcpy(last, cur, sizeof(cur));
            last_frame = g_frame_counter;
            fprintf(stderr, "[pnm] f%u n=%4u id=%2u ident=%d | %7.3f %7.3f %7.3f %9.2f |"
                            " %7.3f %7.3f %7.3f %9.2f | %7.3f %7.3f %7.3f %9.2f\n",
                    g_frame_counter, dc.count, v_first.pnmtx & 63,
                    (int)pos_matrix_is_view_space(v_first.pnmtx), cur[0], cur[1], cur[2], cur[3],
                    cur[4], cur[5], cur[6], cur[7], cur[8], cur[9], cur[10], cur[11]);
        }
    }
    // The draw's position matrix, from its first vertex -- see pos_matrix_is_view_space
    // for why that one stands for the draw; also what the transform on the GPU applies (Cmd::xf).
    // Appended only when it differs from the last one appended, so the draws of one rigid
    // object share an index.
    uint32_t mtx;
    if (mtx_cached) {
        mtx = c_mtx;
    } else {
        mtx = (uint32_t)b.mtxs.size() / 12;
        const uint32_t m = (v_first.pnmtx & 63) * 4;
        float cur[12];
        for (int i = 0; i < 12; i++) cur[i] = xf_f(m + i);
        if (mtx > 0 && memcmp(cur, &b.mtxs[(mtx - 1) * 12], sizeof(cur)) == 0) {
            mtx--;
        } else {
            b.mtxs.insert(b.mtxs.end(), cur, cur + 12);
        }
        c_gen = g_state.xf_gen[XF_MTX];
        c_pnmtx = pnmtx0;
        c_mtx = mtx;
        c_mtxs_size = b.mtxs.size();
    }
    uint32_t first = (uint32_t)b.indices.size();
    uint8_t prim = 0;
    // Sized once and written through a pointer: a push_back per index, with its capacity
    // check, was a measurable part of a frame of twenty thousand small draws.
    const uint32_t nidx = index_count(dc.prim, dc.count);
    b.indices.resize(first + nidx);
    uint32_t* ip = b.indices.data() + first;
    auto push = [&](uint32_t i) { *ip++ = base + i; };
    // The common shapes a few indices at a time where SSE2 is there: four 32-bit indices a
    // store, from a pattern plus the run's first index. The same indices in the same order
    // as the scalar loops after them, which finish each shape's tail.
#if defined(_M_X64) || defined(__SSE2__)
    auto put4 = [&](__m128i pattern, uint32_t at) {
        _mm_storeu_si128(reinterpret_cast<__m128i*>(ip), _mm_add_epi32(pattern, _mm_set1_epi32((int)(base + at))));
        ip += 4;
    };
#endif
    switch (dc.prim) {
    case PRIM_QUADS: case PRIM_QUADS2: {
        uint32_t i = 0;
#if defined(_M_X64) || defined(__SSE2__)
        // Two quads, twelve indices: 0 1 2 0 2 3 | 4 5 6 4 6 7.
        const __m128i q0 = _mm_setr_epi32(0, 1, 2, 0), q1 = _mm_setr_epi32(2, 3, 4, 5), q2 = _mm_setr_epi32(6, 4, 6, 7);
        for (; i + 7 < dc.count; i += 8) { put4(q0, i); put4(q1, i); put4(q2, i); }
#endif
        for (; i + 3 < dc.count; i += 4) { push(i); push(i + 1); push(i + 2); push(i); push(i + 2); push(i + 3); }
        break;
    }
    case PRIM_TRIANGLES: {
        uint32_t i = 0;
#if defined(_M_X64) || defined(__SSE2__)
        const __m128i t0 = _mm_setr_epi32(0, 1, 2, 3), t1 = _mm_setr_epi32(4, 5, 6, 7), t2 = _mm_setr_epi32(8, 9, 10, 11);
        for (; i + 11 < dc.count; i += 12) { put4(t0, i); put4(t1, i); put4(t2, i); }
#endif
        for (; i + 2 < dc.count; i += 3) { push(i); push(i + 1); push(i + 2); }
        break;
    }
    case PRIM_TRISTRIP: {
        // Two triangles a step, the odd one wound the other way, rather than a test of the
        // parity per triangle: strips are most of the vertices a scene of display lists
        // draws, and this loop was a tenth of the front end's time.
        uint32_t i = 0;
#if defined(_M_X64) || defined(__SSE2__)
        // Four triangles, twelve indices: 0 1 2 2 1 3 | 2 3 4 4 3 5.
        const __m128i s0 = _mm_setr_epi32(0, 1, 2, 2), s1 = _mm_setr_epi32(1, 3, 2, 3), s2 = _mm_setr_epi32(4, 4, 3, 5);
        for (; i + 5 < dc.count; i += 4) { put4(s0, i); put4(s1, i); put4(s2, i); }
#endif
        for (; i + 3 < dc.count; i += 2) {
            push(i); push(i + 1); push(i + 2);
            push(i + 2); push(i + 1); push(i + 3);
        }
        if (i + 2 < dc.count) { push(i); push(i + 1); push(i + 2); }
        break;
    }
    case PRIM_TRIFAN:
        for (uint32_t i = 1; i + 1 < dc.count; i++) { push(0); push(i); push(i + 1); }
        break;
    case PRIM_LINES:
        prim = 1;
        for (uint32_t i = 0; i + 1 < dc.count; i += 2) { push(i); push(i + 1); }
        break;
    case PRIM_LINESTRIP:
        prim = 1;
        for (uint32_t i = 0; i + 1 < dc.count; i++) { push(i); push(i + 1); }
        break;
    case PRIM_POINTS:
        prim = 2;
        for (uint32_t i = 0; i < dc.count; i++) push(i);
        break;
    }
    uint32_t count = (uint32_t)(ip - (b.indices.data() + first));
    b.indices.resize(first + count);
    if (!count) return;
    // The draw's place in Batch::packed: after everything packed so far, at a multiple of
    // its stride. A draw merged into the last command lands right after it, since that
    // command's vertices are the last packed and its stride is the same.
    const uint32_t stride = packed_stride(draw_ntex(b.states[state]));
    size_t poff = 0;
    // A draw the vertex shader decodes takes no packed vertices, only its descriptor, and
    // has its arrays copied at the flush (g_dec_draws, decode_flush).
    DecodeDesc dec_desc;
    DecDraw dec_draw;
    DecPart dec_part{};
    if (dec) {
        dec_describe(L, packed_ctx, packed_pp, draw_ntex(b.states[state]), v_first.pnmtx, dec_desc, dec_draw);
        dec_desc.w[0] = (int32_t)dec_rec;
        dec_desc.w[1] = (int32_t)L.vsize;
        dec_desc.w[2] = (int32_t)base;
        dec_part.rec = (int32_t)dec_rec;
        for (uint32_t a = 0; a < kDecAttrs; a++) dec_part.guest[a] = (uint32_t)dec_desc.w[5 + 2 * a];
        dec_draw.rec = dec_rec;
        dec_draw.count = dc.count;
        dec_draw.vsize = L.vsize;
    } else {
        poff = (b.packed.size() + stride - 1) / stride * stride;
        b.packed.resize(poff + (size_t)dc.count * stride);
        if (packed) {
            if (decode_defer_on())
                g_defer.push_back({L, packed_ctx, first_in, dc.count, packed_rec, true, poff, stride, packed_pp});
            else
                decode_packed(L, p, dc.count, b.packed.data() + poff, stride, packed_ctx, packed_pp);
        }
    }
    // The draw's place among the GPU-decoded ones (Cmd::dec), whether its own command's or
    // the last one's; decoded now when the decode is not deferred.
    auto dec_pending = [&](uint32_t desc) {
        dec_draw.desc = desc;
        dec_draw.part = (uint32_t)b.decparts.size() - 1;
        pd.draws.back().dec = desc + 1;
        pd.draws.back().dec_part = dec_draw.part;
        g_dec_draws.push_back(dec_draw);
        if (!decode_defer_on()) decode_flush();
    };
    // Merge with the previous draw when state and primitive type match -- and for draws the
    // vertex shader decodes, when they decode alike (dec_alike). The draw continues the
    // command's last part when it reads the same arrays and its records follow the part's,
    // and starts a part of its own otherwise; GCN_GPU_DECODE_MERGE=0 starts a command instead.
    static const bool merge_parts = !(getenv("GCN_GPU_DECODE_MERGE") && atoi(getenv("GCN_GPU_DECODE_MERGE")) == 0);
    if (!b.cmds.empty()) {
        Cmd& last = b.cmds.back();
        bool same_dec = (last.dec != 0) == dec, new_part = false;
        if (same_dec && dec) {
            const DecodeDesc& ld = b.decs[last.dec - 1];
            const DecPart& lp = b.decparts[ld.part0 + ld.nparts - 1];
            const bool same_part = memcmp(lp.guest, dec_part.guest, sizeof(lp.guest)) == 0 &&
                                   (int64_t)dec_rec == (int64_t)lp.rec + ((int64_t)base - ld.w[2] - lp.vstart) * ld.w[1];
            same_dec = dec_alike(ld, dec_desc) && (merge_parts || same_part);
            new_part = !same_part;
        }
        if (last.type == CmdType::Draw && last.state == state && last.prim == prim &&
            last.mtx == mtx && last.texgen == pd.draws.back().texgen && last.xf == pd.draws.back().gpu_xf &&
            same_dec && last.first + last.count == first &&
            last.vfirst + last.vcount == base) {
            last.count += count;
            last.vcount += dc.count;
            pd.draws.back().cmd = (uint32_t)b.cmds.size() - 1;
            if (dec) {
                DecodeDesc& ld = b.decs[last.dec - 1];
                if (new_part) {
                    dec_part.vstart = (int32_t)base - ld.w[2];
                    b.decparts.push_back(dec_part);
                    ld.nparts++;
                }
                dec_pending(last.dec - 1);
            }
            return;
        }
    }
    Cmd c{};
    c.type = CmdType::Draw;
    c.prim = prim;
    c.state = state;
    c.first = first;
    c.count = count;
    c.mtx = mtx;
    c.texgen = pd.draws.back().texgen;
    c.xf = pd.draws.back().gpu_xf;
    c.vfirst = base;
    c.vcount = dc.count;
    c.base_vertex = dec ? 0 : (int32_t)((int64_t)(poff / stride) - base);
    pd.draws.back().cmd = (uint32_t)b.cmds.size();
    b.cmds.push_back(c);
    if (dec) {
        dec_desc.part0 = (uint32_t)b.decparts.size();
        dec_desc.nparts = 1;
        b.decparts.push_back(dec_part);
        b.decs.push_back(dec_desc);
        b.cmds.back().dec = (uint32_t)b.decs.size();
        dec_pending((uint32_t)b.decs.size() - 1);
    }
}

// ---------------------------------------------------------------------------
// BP side effects
// ---------------------------------------------------------------------------
void renderer_bp_write(uint32_t reg, uint32_t v) {
    if (reg >= 0xE0 && reg <= 0xE7) {
        uint32_t r = (reg - 0xE0) / 2, half = (reg - 0xE0) & 1;
        if ((v >> 23) & 1) g_tev_konst[r][half] = v;
        else g_tev_reg[r][half] = v;
        return;
    }
    if (reg == 0x65) {  // load TLUT
        uint32_t src = (g_state.bp[0x64] & 0x1FFFFF) << 5;
        uint32_t tmem = (v & 0x3FF) << 9;
        uint32_t count = ((v >> 10) & 0x7FF) * 16 * 2;
        tlut_load(src, tmem, count);
        return;
    }
}

// Whether a display copy finishes a frame, which is where a batch ends. A game whose EFB
// cannot hold a whole frame renders it in parts and copies each to its place in the XFB
// (render_gl.cpp assembles them, see Xfb there); ending a batch at every part handed a
// frontend several batches per game frame, and one that takes a batch per display frame
// ran the game at a fraction of its speed, while an eye drew each part as a frame of its
// own. So the rows each XFB has had written are tracked here as the renderer tracks them,
// and only the copy that completes one, or a copy of the whole frame, ends the batch.
// Copies to an address that never fills up (strips to a scratch buffer) then simply ride
// along in the next batch.
namespace {
struct XfbRows {
    uint32_t base, stride, h, n;
    std::vector<uint8_t> written;
};
std::vector<XfbRows> g_xfb_rows;
}  // namespace

static bool display_copy_ends_frame(const EfbCopyCmd& cc) {
    const uint32_t h = vi_display_height();
    if (!h || cc.dst_h >= h) return true;
    const uint32_t stride = cc.dst_w * 2;
    XfbRows* x = nullptr;
    for (auto& r : g_xfb_rows)
        if (r.stride == stride && r.h == h && cc.dest >= r.base && cc.dest < r.base + stride * h) x = &r;
    if (!x) {
        g_xfb_rows.push_back({cc.dest, stride, h, 0, std::vector<uint8_t>(h, 0)});
        if (g_xfb_rows.size() > 8) g_xfb_rows.erase(g_xfb_rows.begin());
        x = &g_xfb_rows.back();
    }
    const uint32_t row0 = (cc.dest - x->base) / stride;
    const uint32_t rows = std::min(cc.dst_h, h - row0);
    for (uint32_t r = row0; r < row0 + rows; r++)
        if (!x->written[r]) { x->written[r] = 1; x->n++; }
    if (x->n < h) return false;
    std::fill(x->written.begin(), x->written.end(), 0);
    x->n = 0;
    return true;
}

// Copies a game's CPU reads (set_copy_writeback in gx.h). The front end lists each as it
// meets it, with the display copies made before it; the renderer hands over its bytes as it
// makes it (copy_writeback_done); and the guest thread lands them in RAM at the display
// copy kWritebackLag after the copy's own frame's (copy_writebacks_land).
//
// It used to be done at once: the front end sent the batch so far to the renderer and waited
// for the bytes, so that the guest's next draw-done found them. But a frontend draws a batch
// as a frame, so each such copy cut the frame in two, and every piece became a frame of its
// own: a headset showed the frame before the copy, then the frame after it, each in a display
// frame of its own, and a game copying three buffers a frame flickered through four pieces at
// a quarter of its speed, the eyes never seeing the frame whole. Landing them later keeps the
// frame whole and never waits in practice: two display copies on, the renderer has had a
// frame's time to make them. The guest thread lands them at the same guest instruction in
// a replay, so replays stay exact.
struct Writeback {
    uint32_t ticket, frame, dest, w, h, format;
    bool ready = false;
    std::vector<uint8_t> bytes;
};
static std::mutex g_wb_mutex;
static std::condition_variable g_wb_cv;
static std::deque<Writeback> g_wb;
static uint32_t g_wb_ticket;
static constexpr uint32_t kWritebackLag = 2;

std::atomic<bool> g_renderer_writes_back{false};
static CopyWritebackFilter g_copy_writeback;
void set_copy_writeback(CopyWritebackFilter filter) { g_copy_writeback = filter; }

void copy_writeback_done(uint32_t ticket, std::vector<uint8_t>&& bytes) {
    std::lock_guard<std::mutex> lk(g_wb_mutex);
    for (auto& w : g_wb)
        if (w.ticket == ticket) {
            w.bytes = std::move(bytes);
            w.ready = true;
            break;
        }
    g_wb_cv.notify_all();
}

// On the guest thread, at the display copy that makes `frames` of them. A copy made after
// the display copy numbered f (its Writeback::frame) belongs to frame f + 1, and lands now
// if f + 1 + kWritebackLag <= frames. The filter is asked again first: in the frames since,
// the game may have let the memory go -- left the room whose buffers they were, say -- and
// the bytes are then dropped rather than written over whatever has it now.
// A restart in this process: the old run's copies land nowhere.
void copy_writebacks_forget() {
    std::lock_guard<std::mutex> lk(g_wb_mutex);
    g_wb.clear();
}

void copy_writebacks_land(uint32_t frames) {
    std::unique_lock<std::mutex> lk(g_wb_mutex);
    while (!g_wb.empty() && g_wb.front().frame + 1 + kWritebackLag <= frames) {
        Writeback& w = g_wb.front();
        if (!w.ready) {
            StallTimer stall(Stall::Finish);
            if (!g_wb_cv.wait_for(lk, std::chrono::seconds(2), [&w] { return w.ready; })) {
                fprintf(stderr, "[copy] write-back of %08X not done after 2 s; going on without it\n", w.dest);
                g_wb.pop_front();
                continue;
            }
        }
        const uint32_t phys = w.dest & 0x01FFFFFF;
        const bool land = !w.bytes.empty() && phys + w.bytes.size() <= RAM_SIZE && g_copy_writeback &&
                          g_copy_writeback(w.dest, w.w, w.h, w.format, false);
        if (land) {
            memcpy(phys_ptr(w.dest), w.bytes.data(), w.bytes.size());
            debug_guard_dma("EFB copy write-back", w.dest, (uint32_t)w.bytes.size());
        }
        // GCN_COPYLOG: each write-back as it lands, or is dropped, with how many of its bytes
        // are not zero (an id buffer with nothing in it is all zero).
        static const bool copylog = getenv("GCN_COPYLOG") != nullptr;
        if (copylog) {
            size_t nz = 0;
            for (uint8_t b : w.bytes) nz += b != 0;
            fprintf(stderr, "[copy] write-back of %08X from frame %u %s at %u: %zu bytes, %zu not zero\n", w.dest,
                    w.frame + 1, land ? "landed" : "dropped", frames, w.bytes.size(), nz);
        }
        g_wb.pop_front();
    }
}

void renderer_efb_copy(uint32_t dest_addr, bool /*unused*/) {
    const uint32_t* bp = g_state.bp;
    uint32_t v = bp[0x52];
    EfbCopyCmd cc{};
    cc.src_x = bp[0x49] & 0x3FF;
    cc.src_y = (bp[0x49] >> 10) & 0x3FF;
    cc.src_w = (bp[0x4A] & 0x3FF) + 1;
    cc.src_h = ((bp[0x4A] >> 10) & 0x3FF) + 1;
    cc.to_xfb = (v >> 14) & 1;
    cc.dest = dest_addr;
    bool half = (v >> 9) & 1;
    cc.dst_w = half ? cc.src_w / 2 : cc.src_w;
    cc.dst_h = half ? cc.src_h / 2 : cc.src_h;
    uint32_t tf = (v >> 3) & 0xF;
    cc.format = tf / 2 + (tf & 1) * 8;
    if ((v >> 15) & 1) cc.format |= 0x10;
    cc.depth = (bp[0x43] & 7) == 3;
    cc.clear = (v >> 11) & 1;
    cc.clear_color = (bp[0x41] >> 3) & 1;
    cc.clear_alpha = (bp[0x41] >> 4) & 1;
    cc.clear_z = (bp[0x40] >> 4) & 1;
    cc.clear_rgba = ((bp[0x4F] & 0xFF) << 24) | ((bp[0x50] >> 8 & 0xFF) << 16) | ((bp[0x50] & 0xFF) << 8) | ((bp[0x4F] >> 8) & 0xFF);
    cc.clear_z_value = bp[0x51] & 0xFFFFFF;
    // Logged after the fields are filled in; it used to print cc.clear before it was
    // assigned, so every copy appeared not to clear.
    static const bool copylog = getenv("GCN_COPYLOG") != nullptr;
    if (copylog) {
        // How many draw commands the batch holds since its last copy: what this copy can show.
        uint32_t draws = 0;
        const Batch& cb = batch();
        for (size_t i = cb.cmds.size(); i-- > 0 && cb.cmds[i].type == CmdType::Draw;) draws++;
        fprintf(stderr, "[copy] f%u xfb=%d dest=%08X dst=%ux%u src=%ux%u@%u,%u fmt=%X clear=%d "
                "half=%d pe=%06X pixfmt=%u depth=%d draws=%u seq=%u\n", g_frame_counter, cc.to_xfb, dest_addr, cc.dst_w, cc.dst_h,
                cc.src_w, cc.src_h, cc.src_x, cc.src_y, cc.format, cc.clear, (int)half, v, bp[0x43] & 7, (int)cc.depth, draws, (uint32_t)g_draw_seq);
    }
    if (!cc.to_xfb) cc.tex_id = texture_register_efb_copy(dest_addr, cc.dst_w, cc.dst_h, cc.format);
    // In the GCN_MTXLOG dump, so the draws it lists can be read against the pass
    // boundaries: which were drawn into an off-screen target and which into the scene.
    if (mtxlog_frame())
        fprintf(stderr, "[cpy] after draw %u: xfb=%d tex=%u dst=%ux%u src=%ux%u@%u,%u clear=%d\n",
                g_mtx_draw, cc.to_xfb, cc.tex_id, cc.dst_w, cc.dst_h, cc.src_w, cc.src_h,
                cc.src_x, cc.src_y, cc.clear);
    // For display copies the presentation must see the EFB before the copy's clear.
    if (cc.to_xfb) {
        Cmd pc{};
        pc.type = CmdType::Present;
        pc.copy = cc;
        batch().cmds.push_back(pc);
    }
    cc.writeback = !cc.to_xfb && g_copy_writeback && g_renderer_writes_back.load() &&
                   g_copy_writeback(dest_addr, cc.dst_w, cc.dst_h, cc.format, cc.clear);
    Cmd c{};
    c.type = CmdType::EfbCopy;
    c.copy = cc;
    if (cc.writeback) {
        std::lock_guard<std::mutex> lk(g_wb_mutex);
        c.copy.writeback_ticket = ++g_wb_ticket;
        Writeback w;
        w.ticket = g_wb_ticket;
        w.frame = g_frame_counter;
        w.dest = dest_addr;
        w.w = cc.dst_w;
        w.h = cc.dst_h;
        w.format = cc.format;
        g_wb.push_back(std::move(w));
    }
    batch().cmds.push_back(c);
    static int trace_frame = getenv("GCN_TRACE_FRAME") ? atoi(getenv("GCN_TRACE_FRAME")) : -1;
    if ((int)g_frame_counter == trace_frame) {
        Batch& bb = batch();
        fprintf(stderr, "[trace] frame %u copy xfb=%d fmt=%X src %ux%u@%u,%u dst %ux%u\n", g_frame_counter, cc.to_xfb, cc.format, cc.src_w, cc.src_h,
                cc.src_x, cc.src_y, cc.dst_w, cc.dst_h);
        for (size_t i = 0; i < bb.cmds.size(); i++) {
            const Cmd& cmd = bb.cmds[i];
            if (cmd.type != CmdType::Draw) { fprintf(stderr, "  [%zu] copy/present\n", i); continue; }
            const PixelState& ps = bb.states[cmd.state];
            uint32_t ns = ((ps.bp[0] >> 10) & 15) + 1;
            fprintf(stderr, "  [%zu] draw n=%u stages=%u tex0=%u%s blend=%06X z=%06X pixfmt=%X order0=%06X c0=%06X a0=%06X c1=%06X a1=%06X kc0=%08X/%08X\n", i, cmd.count, ns,
                    ps.tex_id[0], ps.tex_is_efb[0] ? "(efb)" : "", ps.bp[0x41], ps.bp[0x40], ps.bp[0x43], ps.bp[0x28], ps.bp[0xC0], ps.bp[0xC1], ps.bp[0xC2], ps.bp[0xC3],
                    ps.tev_konst[0][0], ps.tev_konst[0][1]);
            for (uint32_t st = 0; st < ns; st++)
                fprintf(stderr, "      st%u order=%03X cenv=%06X aenv=%06X ksel=%06X\n", st, (ps.bp[0x28 + st / 2] >> ((st & 1) * 12)) & 0xFFF,
                        ps.bp[0xC0 + 2 * st], ps.bp[0xC1 + 2 * st], ps.bp[0xF6 + st / 2]);
            for (int m = 0; m < 8; m++)
                if (ps.tex_id[m]) fprintf(stderr, "      map%d id=%u img0=%06X img3=%06X\n", m, ps.tex_id[m], ps.bp[(m < 4 ? 0x88 + m : 0xA8 + m - 4)], ps.bp[(m < 4 ? 0x94 + m : 0xB4 + m - 4)]);
            for (int m = 0; m < 3; m++) {
                uint32_t a = (ps.bp[0x94 + m] & 0x1FFFFF) << 5;
                const uint8_t* q = phys_ptr(a);
                uint64_t sum = 0; uint32_t mn = 255, mx = 0;
                for (int i = 0; i < 64000; i++) { sum += q[i]; mn = std::min<uint32_t>(mn, q[i]); mx = std::max<uint32_t>(mx, q[i]); }
                fprintf(stderr, "      plane%d @%08X avg=%llu min=%u max=%u\n", m, a, (unsigned long long)(sum / 64000), mn, mx);
            }
            fprintf(stderr, "      num_texgens=%u (bp genmode %u) xf texgen0=%08X texgen1=%08X\n", ps.num_texgens, ps.bp[0] & 15,
                    g_state.xf_regs[0x40], g_state.xf_regs[0x41]);
            for (uint32_t i = cmd.first; i < cmd.first + 2 && i < bb.indices.size(); i++) {
                const uint32_t v = bb.indices[i];
                fprintf(stderr, "      v%u pos=(%g,%g,%g) col0=%02X%02X%02X%02X col1=%02X%02X%02X%02X\n", v,
                        bb.verts[v].pos[0], bb.verts[v].pos[1], bb.verts[v].pos[2],
                        bb.verts[v].col[0][0], bb.verts[v].col[0][1], bb.verts[v].col[0][2], bb.verts[v].col[0][3],
                        bb.verts[v].col[1][0], bb.verts[v].col[1][1], bb.verts[v].col[1][2], bb.verts[v].col[1][3]);
                for (int tc = 0; tc < 8; tc++)
                    fprintf(stderr, "        tex%d=(%g,%g,%g)\n", tc, bb.verts[v].tex[tc][0],
                            bb.verts[v].tex[tc][1], bb.verts[v].tex[tc][2]);
            }
            for (int r = 0; r < 4; r++)
                fprintf(stderr, "      reg%d %06X %06X konst%d %06X %06X\n", r, ps.tev_reg[r][0], ps.tev_reg[r][1], r, ps.tev_konst[r][0], ps.tev_konst[r][1]);
        }
    }
    if (cc.to_xfb && getenv("GCN_GXSTATS")) {
        Batch& bb = batch();
        uint32_t draws = 0;
        for (auto& cmd : bb.cmds) draws += cmd.type == CmdType::Draw;
        fprintf(stderr, "[gx] frame %u: %u draws, %zu verts, %zu states, %zu new tex, copy %ux%u@%u,%u\n", g_frame_counter, draws,
                bb.verts.size(), bb.states.size(), bb.new_textures.size(), cc.src_w, cc.src_h, cc.src_x, cc.src_y);
        if (!bb.states.empty()) {
            const PixelState& ps = bb.states.back();
            fprintf(stderr, "     genmode %06X order %06X cenv %06X aenv %06X tex0 id %u img0 %06X img3 %06X mode0 %06X blend %06X z %06X\n",
                    ps.bp[0], ps.bp[0x28], ps.bp[0xC0], ps.bp[0xC1], ps.tex_id[0], ps.bp[0x88], ps.bp[0x94], ps.bp[0x80], ps.bp[0x41], ps.bp[0x40]);
            fprintf(stderr, "     proj %g %g %g %g %g %g type %g  vp %g %g %g %g %g %g\n", ps.proj[0], ps.proj[1], ps.proj[2], ps.proj[3],
                    ps.proj[4], ps.proj[5], ps.proj[6], ps.viewport[0], ps.viewport[1], ps.viewport[2], ps.viewport[3], ps.viewport[4], ps.viewport[5]);
        }
        for (size_t i = 0; i < bb.verts.size() && i < 3; i++) {
            const GpuVertex& gv = bb.verts[i];
            fprintf(stderr, "     v%zu pos %g %g %g col %02X%02X%02X%02X tex0 %g %g %g\n", i, gv.pos[0], gv.pos[1], gv.pos[2], gv.col[0][0], gv.col[0][1],
                    gv.col[0][2], gv.col[0][3], gv.tex[0][0], gv.tex[0][1], gv.tex[0][2]);
        }
    }
    if (cc.to_xfb) {
        if (frametime_on()) {
            const Batch& bb = batch();
            size_t decoded = 0;
            for (auto& t : bb.new_textures)
                for (auto& l : t->levels) decoded += l.size() * 4;
            const auto now = std::chrono::steady_clock::now();
            const double interval = g_last_present.time_since_epoch().count() ? ms_since(g_last_present) : 0.0;
            fprintf(stderr, "[ft] f%u guest %6.2fms  fe %6.2fms (tex %5.2f)  draws %4u/%4zu  verts %6zu  idx %6zu  states %4zu  newtex %3zu (%zuKB)  queue %zu\n",
                    g_frame_counter, interval, g_fe_ms, g_tex_ms, g_fe_draws, bb.cmds.size(), bb.verts.size(), bb.indices.size(),
                    bb.states.size(), bb.new_textures.size(), decoded / 1024, queue_depth());
            g_last_present = now;
            g_fe_ms = g_tex_ms = 0;
            g_fe_draws = 0;
        }
        g_frame_counter++;
        texture_evict();
        // With the front end on its own thread these are the guest's business, and the
        // skim does them where the guest issued the copy: see SkimSync::Frame in fifo.cpp.
        if (!g_fe_threaded) {
            g_frames_submitted++;
            clock_frame_mark();
            copy_writebacks_land(g_frames_submitted.load());
            debug_guest_check("frame");
            heap_trace_frame(g_frames_submitted.load());
        }
        if (display_copy_ends_frame(cc)) {
            g_have_last_state = false;
            if (lat::on() && g_batch) {   // GCN_LATENCY (latency.h); g_frame_counter is the guest's count here
                g_batch->lat_frame = g_frame_counter;
                lat::frame(g_frame_counter, lat::FeDone);
            }
            flush_batch();
        }
    }
}

}  // namespace gx

uint32_t gx_frames_submitted() { return gx::g_frames_submitted.load(); }
