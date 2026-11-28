// GX FIFO command stream parser.
#include "../runtime.h"
#include "gx.h"
#include "texture.h"
#include <cmath>
#include <cstring>
#include <memory>
#include <unordered_map>
#if defined(_M_X64) || defined(__x86_64__)
#include <nmmintrin.h>
#if defined(_MSC_VER)
#include <intrin.h>
#endif
#elif defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#endif

const char* func_name(uint32_t addr);
void pe_signal_token(uint16_t token, bool interrupt);
void pe_signal_finish();

namespace gx {

State g_state;

static inline uint16_t be16(const uint8_t* p) { return (uint16_t)((p[0] << 8) | p[1]); }
static inline uint32_t be32(const uint8_t* p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }

static const uint32_t kCompSize[8] = {1, 1, 2, 2, 4, 0, 0, 0};
static const uint32_t kColorSize[8] = {2, 3, 4, 2, 3, 4, 0, 0};

static inline uint32_t attr_size(uint32_t desc, uint32_t direct_size) {
    switch (desc) {
    case 1: return direct_size;
    case 2: return 1;
    case 3: return 2;
    default: return 0;
    }
}

bool g_fe_threaded = false;

static uint32_t vertex_size_from(const uint32_t* cp, int vat) {
    uint32_t vcd_lo = cp[0x50], vcd_hi = cp[0x60];
    uint32_t a = cp[0x70 + vat], b = cp[0x80 + vat], c = cp[0x90 + vat];
    uint32_t size = 0;
    if (vcd_lo & 1) size++;                      // PNMTXIDX
    for (int i = 0; i < 8; i++) if (vcd_lo & (2u << i)) size++;  // TEXnMTXIDX
    // position
    {
        uint32_t cnt = (a & 1) ? 3 : 2;
        size += attr_size((vcd_lo >> 9) & 3, cnt * kCompSize[(a >> 1) & 7]);
    }
    // normal
    {
        uint32_t desc = (vcd_lo >> 11) & 3;
        if (desc) {
            bool nbt = (a >> 9) & 1;
            bool idx3 = (a >> 31) & 1;
            uint32_t comp = kCompSize[(a >> 10) & 7];
            if (desc == 1) size += (nbt ? 9 : 3) * comp;
            else {
                uint32_t isz = desc == 2 ? 1 : 2;
                size += (nbt && idx3) ? 3 * isz : isz;
            }
        }
    }
    // colors
    size += attr_size((vcd_lo >> 13) & 3, kColorSize[(a >> 14) & 7]);
    size += attr_size((vcd_lo >> 15) & 3, kColorSize[(a >> 18) & 7]);
    // texcoords
    uint32_t tcnt[8], tfmt[8];
    tcnt[0] = (a >> 21) & 1; tfmt[0] = (a >> 22) & 7;
    tcnt[1] = b & 1;         tfmt[1] = (b >> 1) & 7;
    tcnt[2] = (b >> 9) & 1;  tfmt[2] = (b >> 10) & 7;
    tcnt[3] = (b >> 18) & 1; tfmt[3] = (b >> 19) & 7;
    tcnt[4] = (b >> 27) & 1; tfmt[4] = (b >> 28) & 7;
    tcnt[5] = (c >> 5) & 1;  tfmt[5] = (c >> 6) & 7;
    tcnt[6] = (c >> 14) & 1; tfmt[6] = (c >> 15) & 7;
    tcnt[7] = (c >> 23) & 1; tfmt[7] = (c >> 24) & 7;
    for (int i = 0; i < 8; i++) {
        uint32_t desc = (vcd_hi >> (2 * i)) & 3;
        size += attr_size(desc, (tcnt[i] ? 2 : 1) * kCompSize[tfmt[i]]);
    }
    return size;
}

static uint32_t vertex_size_uncached(int vat) { return vertex_size_from(g_state.cp, vat); }

static void load_cp(uint8_t reg, uint32_t v) {
    g_state.cp[reg] = v;
    g_state.cp_gen++;
}

static void load_xf(uint32_t addr, uint32_t n, const uint8_t* data) {
#ifdef GCN_CALL_TRACE
    // GCN_POSMTX_STACK=<x>,<y>,<z> prints the guest call stack the first few times a
    // position matrix with that view-space translation (within 0.5) is loaded, which
    // names the code placing the object. Needs a build with GCN_TRACE_CALLS; see
    // ENTER()/RET() in recomp.h.
    // The guest's call stack is only there to read while the front end runs inline
    // (GCN_GX_SYNC=1); on its own thread it is somewhere else entirely by now.
    static const char* want = getenv("GCN_POSMTX_STACK");
    if (want && !g_fe_threaded && n == 12 && (addr & 3) == 0 && addr < 0x100) {
        float wx = 0, wy = 0, wz = 0;
        sscanf(want, "%f,%f,%f", &wx, &wy, &wz);
        float tx, ty, tz;
        const uint32_t w0 = be32(data + 12), w1 = be32(data + 28), w2 = be32(data + 44);
        memcpy(&tx, &w0, 4);
        memcpy(&ty, &w1, 4);
        memcpy(&tz, &w2, 4);
        static int shown;
        if (fabsf(tx - wx) < 0.5f && fabsf(ty - wy) < 0.5f && fabsf(tz - wz) < 0.5f && shown++ < 3) {
            CPU* c = cpu_current();
            fprintf(stderr, "[posmtx] frame %u id=%u t=%.2f,%.2f,%.2f, guest call stack innermost first:\n",
                    g_frame_counter, addr / 4, (double)tx, (double)ty, (double)tz);
            const uint32_t have = c && c->depth < 256 ? c->depth : 0;
            for (uint32_t i = 1; i <= have; i++)
                fprintf(stderr, "[posmtx]   %08X %s\n", c->stack[have - i],
                        func_name(c->stack[have - i]));
        }
    }
#endif
    // With GCN_VTXLOG=<frame>, every position-matrix load of that frame is printed as
    // the game sent it, so a matrix that reaches a draw wrong can be traced to the load.
    static const uint32_t vtxlog = getenv("GCN_VTXLOG") ? (uint32_t)atoi(getenv("GCN_VTXLOG")) : 0;
    if (vtxlog && g_frame_counter == vtxlog && addr < 0x100) {
        fprintf(stderr, "[xfload] addr=%03X n=%u:", addr, n);
        for (uint32_t i = 0; i < n; i++) {
            const uint32_t w = be32(data + 4 * i);
            float f;
            memcpy(&f, &w, 4);
            fprintf(stderr, " %.2f", f);
        }
        fprintf(stderr, "\n");
    }
    for (uint32_t i = 0; i < n; i++, addr++) {
        uint32_t v = be32(data + 4 * i);
        if (addr < 0x800) {
            if (g_state.xf_mem[addr] != v) {
                g_state.xf_mem[addr] = v;
                xf_mem_written(addr);
                // Lights: part of a state lit on the GPU (PixelState::lights).
                if (addr >= 0x600 && addr < 0x680) g_state.pixel_dirty = true;
            }
        } else if (addr >= 0x1000 && addr < 0x1100) {
            const uint32_t reg = addr - 0x1000;
            uint32_t& r = g_state.xf_regs[reg];
            if (r == v) continue;
            r = v;
            xf_reg_written(reg);
            // The ones the pixel state is built from: clip mode, colour channel count,
            // viewport, projection, texgen count. The rest feed the vertex transform only.
            // The colour channels' registers and the texgens' (which decide whether a draw
            // can be lit on the GPU) belong to it too: PixelState::gpu_lit.
            if (reg == 0x05 || reg == 0x09 || (reg >= 0x0A && reg <= 0x11) || (reg >= 0x1A && reg <= 0x26) ||
                reg == 0x3F || (reg >= 0x40 && reg <= 0x47))
                g_state.pixel_dirty = true;
        }
    }
}

static void load_indexed(int array, uint32_t w) {
    uint32_t index = w >> 16;
    uint32_t size = ((w >> 12) & 0xF) + 1;
    uint32_t addr = w & 0xFFF;
    uint32_t base = g_state.cp[0xA0 + array];
    uint32_t stride = g_state.cp[0xB0 + array];
    const uint8_t* src = phys_ptr(base + index * stride);
    for (uint32_t i = 0; i < size; i++) {
        if (addr + i < 0x800) {
            const uint32_t v = be32(src + 4 * i);
            if (g_state.xf_mem[addr + i] != v) {
                g_state.xf_mem[addr + i] = v;
                xf_mem_written(addr + i);
                if (addr + i >= 0x600 && addr + i < 0x680) g_state.pixel_dirty = true;
            }
        }
    }
}

// A texture copy's destination marked in RAM where the guest issued it (efb_copy_mark):
// the destination and size as renderer_efb_copy reads them from the BP registers.
static void copy_mark(const uint32_t* bp, uint32_t v) {
    const uint32_t dest = (bp[0x4B] & 0x1FFFFF) << 5;
    const uint32_t w = (bp[0x4A] & 0x3FF) + 1, h = ((bp[0x4A] >> 10) & 0x3FF) + 1;
    const bool half = (v >> 9) & 1;
    efb_copy_mark(dest, half ? w / 2 : w, half ? h / 2 : h);
}

static void load_bp(uint32_t w) {
    uint32_t reg = w >> 24;
    uint32_t v = w & 0xFFFFFF;
    if (reg == 0xFE) { g_state.bp_mask = v; return; }
    if (g_state.bp_mask != 0xFFFFFF) {
        v = (g_state.bp[reg] & ~g_state.bp_mask) | (v & g_state.bp_mask);
        g_state.bp_mask = 0xFFFFFF;
    }
    if (g_state.bp[reg] != v) g_state.pixel_dirty = true;
    g_state.bp[reg] = v;
    switch (reg) {
    case 0x45:  // PE_DONE
        if ((v & 2) && !g_fe_threaded) pe_signal_finish();
        break;
    case 0x47: if (!g_fe_threaded) pe_signal_token((uint16_t)v, false); break;
    case 0x48: if (!g_fe_threaded) pe_signal_token((uint16_t)v, true); break;
    case 0x52: {  // copy execute
        uint32_t dest = (g_state.bp[0x4B] & 0x1FFFFF) << 5;
        if (!g_fe_threaded) copy_mark(g_state.bp, v);  // else the skim did, on the guest thread
        renderer_efb_copy(dest, (v >> 14) & 1);
        // The copy may have minted a texture id for an address a draw samples.
        g_state.pixel_dirty = true;
        break;
    }
    case 0x65: g_state.pixel_dirty = true; break;  // TLUT load: palette contents changed
    }
    renderer_bp_write(reg, v);
}

// Cached against State::cp_gen, since it is derived from the CP registers alone. It is
// asked for once per draw command, and a race frame issues some 13,000 of those.
uint32_t vertex_size(int vat) {
    static uint32_t cached[8];
    static uint32_t valid, gen;
    if (gen != g_state.cp_gen) { valid = 0; gen = g_state.cp_gen; }
    if (!(valid & (1u << vat))) {
        cached[vat] = vertex_size_uncached(vat);
        valid |= 1u << vat;
    }
    return cached[vat];
}

// ---- skim (see gx.h) ----
static uint32_t s_cp[256];
static uint32_t s_cp_gen = 1;
static uint32_t s_bp[256];
static uint32_t s_bp_mask = 0xFFFFFF;

static uint32_t skim_vertex_size(int vat) {
    static uint32_t cached[8];
    static uint32_t valid, gen;
    if (gen != s_cp_gen) { valid = 0; gen = s_cp_gen; }
    if (!(valid & (1u << vat))) {
        cached[vat] = vertex_size_from(s_cp, vat);
        valid |= 1u << vat;
    }
    return cached[vat];
}

// The BP write's effect as far as the guest can see it, with the write mask applied the
// way load_bp applies it.
static void skim_bp(uint32_t w, SkimOut& out, SkimSyncFn sync) {
    const uint32_t reg = w >> 24;
    uint32_t v = w & 0xFFFFFF;
    if (reg == 0xFE) { s_bp_mask = v; return; }
    if (s_bp_mask != 0xFFFFFF) {
        v = (s_bp[reg] & ~s_bp_mask) | (v & s_bp_mask);
        s_bp_mask = 0xFFFFFF;
    }
    s_bp[reg] = v;
    switch (reg) {
    case 0x45: if (v & 2) sync(SkimSync::Finish, v, out); break;
    case 0x47: sync(SkimSync::Token, v, out); break;
    case 0x48: sync(SkimSync::TokenInt, v, out); break;
    case 0x52:
        if ((v >> 14) & 1) sync(SkimSync::Frame, v, out);  // display copy
        else copy_mark(s_bp, v);
        break;
    }
}

uint32_t skim(const uint8_t* data, uint32_t len, bool partial_ok, SkimOut& out, SkimSyncFn sync, uint32_t* need_out);

// ---------------------------------------------------------------------------
// The display-list cache. The skim inlines every list a game calls into the batch for the
// front end, since the game may rewrite a list's memory before the front end gets to it. A
// game drawing its scenery from display lists calls megabytes of them a frame (one, some
// 2,200 lists and 2.1 MB, against 168 KB through the FIFO), and copying them was about 6% of
// its guest thread: not the copy itself, a few dozen microseconds in cache, but reading
// lists that are not in cache and writing batches that another core then reads. A list
// the skim has copied before is kept, and while its bytes are what they were, the batch
// takes a reference to the kept copy instead (SkimOut::Ref), which the front end processes
// in its place. Only a list of draws and XF and indexed loads is kept: those the skim only
// measures. A list that writes BP or CP registers, or calls another, changes what the skim
// tracks, and is skimmed as before every time.
//
// Whether the bytes are what they were is checked at every call (GCN_DL_CACHE): `hash`, the
// default, bytes_check over the list compared with the kept copy's; `compare`, the list against the
// kept copy byte for byte; `0`, no cache. A list's draws also depend on the vertex sizes of
// the formats it uses, which a CP write between two calls can change, so those are kept and
// compared too.
// ---------------------------------------------------------------------------
namespace {

enum class DlMode { Off, Hash, Compare };
DlMode dl_mode() {
    static const DlMode m = [] {
        const char* e = getenv("GCN_DL_CACHE");
        if (!e || !strcmp(e, "hash")) return DlMode::Hash;
        if (!strcmp(e, "compare")) return DlMode::Compare;
        return DlMode::Off;
    }();
    return m;
}

#if defined(_M_X64) || defined(__x86_64__)
bool has_crc32c() {
#if defined(_MSC_VER)
    static const bool on = [] { int r[4]; __cpuid(r, 1); return ((r[2] >> 20) & 1) != 0; }();
#else
    static const bool on = __builtin_cpu_supports("sse4.2");
#endif
    return on;
}
#if !defined(_MSC_VER)
__attribute__((target("sse4.2")))
#endif
Check128 hash_crc(const uint8_t* p, size_t n) {
    uint64_t a = 0x9E3779B9u, b = 0x85EBCA6Bu, c = 0xC2B2AE35u, d = 0x27D4EB2Fu;
    size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        uint64_t w0, w1, w2, w3;
        memcpy(&w0, p + i, 8); memcpy(&w1, p + i + 8, 8); memcpy(&w2, p + i + 16, 8); memcpy(&w3, p + i + 24, 8);
        a = _mm_crc32_u64(a, w0); b = _mm_crc32_u64(b, w1); c = _mm_crc32_u64(c, w2); d = _mm_crc32_u64(d, w3);
    }
    for (; i + 8 <= n; i += 8) { uint64_t w; memcpy(&w, p + i, 8); a = _mm_crc32_u64(a, w); }
    for (; i < n; i++) b = _mm_crc32_u8((uint32_t)b, p[i]);
    Check128 r;
    r.a = (a << 32) | (uint32_t)b;
    r.b = (c << 32) | (uint32_t)d;
    return r;
}
#elif defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
bool has_crc32c() { return true; }
Check128 hash_crc(const uint8_t* p, size_t n) {
    uint32_t a = 0x9E3779B9u, b = 0x85EBCA6Bu, c = 0xC2B2AE35u, d = 0x27D4EB2Fu;
    size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        uint64_t w0, w1, w2, w3;
        memcpy(&w0, p + i, 8); memcpy(&w1, p + i + 8, 8); memcpy(&w2, p + i + 16, 8); memcpy(&w3, p + i + 24, 8);
        a = __crc32cd(a, w0); b = __crc32cd(b, w1); c = __crc32cd(c, w2); d = __crc32cd(d, w3);
    }
    for (; i + 8 <= n; i += 8) { uint64_t w; memcpy(&w, p + i, 8); a = __crc32cd(a, w); }
    for (; i < n; i++) b = __crc32cb(b, p[i]);
    Check128 r;
    r.a = ((uint64_t)a << 32) | b;
    r.b = ((uint64_t)c << 32) | d;
    return r;
}
#else
bool has_crc32c() { return false; }
Check128 hash_crc(const uint8_t*, size_t) { return {}; }
#endif

// Four FNV-1a lanes (texture.cpp's), where there is no CRC32C: twice, with different seeds.
uint64_t hash_fnv(const uint8_t* p, size_t n, uint64_t seed) {
    constexpr uint64_t kPrime = 0x100000001b3ull;
    uint64_t h0 = 0xcbf29ce484222325ull ^ seed, h1 = h0 ^ 0x9e3779b97f4a7c15ull,
             h2 = h0 ^ 0x3c6ef372fe94f82bull, h3 = h0 ^ 0xdaa66d2b78dd3b40ull;
    size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        uint64_t w0, w1, w2, w3;
        memcpy(&w0, p + i, 8); memcpy(&w1, p + i + 8, 8); memcpy(&w2, p + i + 16, 8); memcpy(&w3, p + i + 24, 8);
        h0 = (h0 ^ w0) * kPrime; h0 ^= h0 >> 29;
        h1 = (h1 ^ w1) * kPrime; h1 ^= h1 >> 29;
        h2 = (h2 ^ w2) * kPrime; h2 ^= h2 >> 29;
        h3 = (h3 ^ w3) * kPrime; h3 ^= h3 >> 29;
    }
    uint64_t h = (h0 ^ (h1 * kPrime)) ^ ((h2 ^ (h3 * kPrime)) * kPrime);
    for (; i < n; i++) h = (h ^ p[i]) * kPrime;
    return h;
}


struct DlEntry {
    std::shared_ptr<const std::vector<uint8_t>> buf;   // the list's bytes, all `size` of them
    Check128 hash;
    uint32_t used = 0;       // how many the skim passes on (not a truncated last command)
    uint8_t vats = 0;        // the vertex formats its draws use
    uint32_t vsize[8] = {};  // and their sizes when it was kept
    uint32_t misses = 0;     // found rewritten, in a row
    uint32_t skip = 0;       // calls left to skim as before (a list rewritten between calls)
    bool impure = false;     // writes BP or CP, or calls a list: never kept
    // The entry the call after this one looked up, last time, and its key: lists are called
    // in the same order frame after frame, so this is nearly always the next one (dl_call).
    DlEntry* next = nullptr;
    uint64_t next_key = 0;
};
// Keyed by address and size. MSVC's std::hash for an integer is FNV-1a a byte at a time, eight
// dependent multiplies per lookup, and a frame of display lists looks up a couple of thousand:
// that hash was 1.6% of the guest thread. One multiply with the high half folded into the low
// (which the buckets are chosen by) does as well here, and nothing iterates the map, so its
// order cannot matter.
struct DlKeyHash {
    size_t operator()(uint64_t k) const {
        const uint64_t h = k * 0x9E3779B97F4A7C15ull;
        return (size_t)(h ^ (h >> 32));
    }
};
std::unordered_map<uint64_t, DlEntry, DlKeyHash> g_dl;
size_t g_dl_bytes;
DlEntry* g_dl_prev;   // the entry of the last call, for its guess at the next
// Kept lists the cache has let go of, until the next call puts them in the chunk being built
// (see SkimOut::keep): a chunk already handed over may still refer to them.
std::vector<std::shared_ptr<const std::vector<uint8_t>>> g_dl_retired;

void dl_clear() {
    for (auto& kv : g_dl)
        if (kv.second.buf) g_dl_retired.push_back(std::move(kv.second.buf));
    g_dl.clear();
    g_dl_bytes = 0;
    g_dl_prev = nullptr;
}
constexpr size_t kDlMaxBytes = 64u << 20;

// Walks a list as skim does with partial_ok false. False for a list skim does more with than
// measure; else how many bytes skim passes on, and which vertex formats the draws use.
bool dl_scan(const uint8_t* d, uint32_t len, uint32_t* used, uint8_t* vats) {
    uint32_t pos = 0;
    *vats = 0;
    while (pos < len) {
        const uint8_t* p = d + pos;
        const uint32_t avail = len - pos;
        const uint8_t cmd = p[0];
        uint32_t need = 1;
        switch (cmd) {
        case 0x08: case 0x40: case 0x61: return false;
        case 0x10:
            if (avail < 5) goto done;
            need = 5 + 4 * (((be32(p + 1) >> 16) & 0xF) + 1);
            break;
        case 0x20: case 0x28: case 0x30: case 0x38: need = 5; break;
        default:
            if (cmd & 0x80) {
                if (avail < 3) goto done;
                need = 3 + skim_vertex_size(cmd & 7) * be16(p + 1);
                *vats |= (uint8_t)(1u << (cmd & 7));
            }
            break;
        }
        if (avail < need) goto done;
        pos += need;
    }
done:
    *used = pos;
    return true;
}

void dl_forget(DlEntry& e) {
    if (!e.buf) return;
    g_dl_bytes -= e.buf->size();
    g_dl_retired.push_back(std::move(e.buf));
    e.buf.reset();
}

}  // namespace

Check128 bytes_check(const uint8_t* p, size_t n) {
    if (has_crc32c()) return hash_crc(p, n);
    Check128 c;
    c.a = hash_fnv(p, n, n);
    c.b = hash_fnv(p, n, ~(uint64_t)n);
    return c;
}

static void dl_call(uint32_t addr, uint32_t size, SkimOut& out, SkimSyncFn sync) {
    const uint8_t* src = phys_ptr(addr);
    const DlMode mode = dl_mode();
    if (mode == DlMode::Off || size == 0) {
        skim(src, size, false, out, sync);
        return;
    }
    if (!g_dl_retired.empty()) {
        for (auto& b : g_dl_retired) out.keep.push_back(std::move(b));
        g_dl_retired.clear();
    }
    // The last call's guess first, the map only when it is wrong: its lookup, a hash and a walk
    // of a bucket's list out of cache, was 2% of the guest thread.
    const uint64_t key = ((uint64_t)addr << 32) | size;
    DlEntry* ep;
    if (g_dl_prev && g_dl_prev->next && g_dl_prev->next_key == key) {
        ep = g_dl_prev->next;
    } else {
        ep = &g_dl[key];
        if (g_dl_prev) {
            g_dl_prev->next = ep;
            g_dl_prev->next_key = key;
        }
    }
    g_dl_prev = ep;
    DlEntry& e = *ep;
    if (e.impure || e.skip) {
        if (e.skip) e.skip--;
        skim(src, size, false, out, sync);
        return;
    }
    if (e.buf) {
        bool same = true;
        for (int v = 0; v < 8 && same; v++)
            if ((e.vats >> v) & 1) same = skim_vertex_size(v) == e.vsize[v];
        if (same) same = mode == DlMode::Compare ? memcmp(src, e.buf->data(), size) == 0 : bytes_check(src, size) == e.hash;
        if (same) {
            e.misses = 0;
            if (e.used) out.add_ref(e.buf.get(), e.used);
            return;
        }
        // Rewritten since it was kept. A list rewritten between every pair of calls is not
        // worth keeping: after a few in a row it is skimmed as before for a while.
        if (++e.misses >= 3) {
            dl_forget(e);
            e.misses = 0;
            e.skip = 256;
            skim(src, size, false, out, sync);
            return;
        }
    }
    uint32_t used;
    uint8_t vats;
    if (!dl_scan(src, size, &used, &vats)) {
        dl_forget(e);
        e.impure = true;
        skim(src, size, false, out, sync);
        return;
    }
    dl_forget(e);
    if (g_dl_bytes + size > kDlMaxBytes) {  // many lists, or lists that keep moving: start over
        dl_clear();
        skim(src, size, false, out, sync);
        return;
    }
    e.buf = std::make_shared<const std::vector<uint8_t>>(src, src + size);
    g_dl_bytes += size;
    e.hash = mode == DlMode::Hash ? bytes_check(src, size) : Check128{};
    e.used = used;
    e.vats = vats;
    for (int v = 0; v < 8; v++) e.vsize[v] = ((vats >> v) & 1) ? skim_vertex_size(v) : 0;
    if (used) out.add_ref(e.buf.get(), used);
}

void skim_restart() {
    dl_clear();   // the front end is idle here (fifo.cpp), so the retired lists could go now
    g_dl_retired.clear();
}

void process_batch(const SkimOut& b) {
    size_t pos = 0;
    for (const SkimOut::Ref& r : b.refs) {
        if (r.at > pos) process(b.bytes.data() + pos, (uint32_t)(r.at - pos), false);
        process(r.buf->data(), r.len, false);
        pos = r.at;
    }
    if (b.bytes.size() > pos) process(b.bytes.data() + pos, (uint32_t)(b.bytes.size() - pos), false);
}

// The commands are appended a run at a time: [run, pos) is what has been skimmed and not yet
// appended. An insert per command -- some ten bytes for a BP write, a draw's vertices -- was a
// fifth of the guest thread's time on a scene of many small draws, call overhead and a small
// copy each time. A run ends where `out` is used by something else: a display list, appended
// by the recursion, and a BP write that syncs (skim_bp), whose bytes must be in `out` first.
uint32_t skim(const uint8_t* data, uint32_t len, bool partial_ok, SkimOut& out, SkimSyncFn sync, uint32_t* need_out) {
    uint32_t pos = 0, run = 0;
    uint32_t need = 0;
    auto flush = [&] {
        if (pos > run) out.bytes.insert(out.bytes.end(), data + run, data + pos);
        run = pos;
    };
    while (pos < len) {
        const uint8_t* p = data + pos;
        const uint32_t avail = len - pos;
        const uint8_t cmd = p[0];
        need = 0;
        switch (cmd) {
        case 0x00: case 0x48: case 0x44: need = 1; break;
        case 0x08:
            if (avail < 6) goto partial;
            s_cp[p[1]] = be32(p + 2);
            s_cp_gen++;
            need = 6;
            break;
        case 0x10: {
            if (avail < 5) goto partial;
            const uint32_t n = ((be32(p + 1) >> 16) & 0xF) + 1;
            need = 5 + 4 * n;
            if (avail < need) goto partial;
            break;
        }
        case 0x20: case 0x28: case 0x30: case 0x38:
            if (avail < 5) goto partial;
            need = 5;
            break;
        case 0x40: {
            if (avail < 9) goto partial;
            // Inlined: the list's memory may be rewritten before the front end reads it.
            const uint32_t addr = be32(p + 1) & 0x03FFFFFF, size = be32(p + 5);
            flush();
            dl_call(addr, size, out, sync);
            pos += 9;
            run = pos;
            continue;
        }
        case 0x61: {
            if (avail < 5) goto partial;
            const uint32_t w = be32(p + 1), reg = w >> 24;
            pos += 5;
            if (reg == 0x45 || reg == 0x47 || reg == 0x48 || reg == 0x52) flush();   // skim_bp may sync
            skim_bp(w, out, sync);
            continue;
        }
        default:
            if (cmd & 0x80) {
                if (avail < 3) goto partial;
                const uint32_t count = be16(p + 1);
                need = 3 + skim_vertex_size(cmd & 7) * count;
                if (avail < need) goto partial;
                break;
            }
            need = 1;  // process() logs it and skips a byte; so will the front end
            break;
        }
        pos += need;
        continue;
    partial:
        // A display list's truncated last command is dropped, as process() drops it.
        flush();
        if (need_out) *need_out = need;
        return partial_ok ? pos : len;
    }
    flush();
    return pos;
}

uint32_t process(const uint8_t* data, uint32_t len, bool partial_ok) {
    uint32_t pos = 0;
    while (pos < len) {
        const uint8_t* p = data + pos;
        uint32_t avail = len - pos;
        uint8_t cmd = p[0];
        uint32_t need;
        switch (cmd) {
        case 0x00: pos += 1; continue;           // NOP
        case 0x48: pos += 1; continue;           // invalidate vertex cache
        case 0x08:                               // LOAD_CP_REG
            if (avail < 6) goto partial;
            load_cp(p[1], be32(p + 2));
            pos += 6;
            continue;
        case 0x10: {                             // LOAD_XF_REG
            if (avail < 5) goto partial;
            uint32_t w = be32(p + 1);
            uint32_t n = ((w >> 16) & 0xF) + 1;
            need = 5 + 4 * n;
            if (avail < need) goto partial;
            load_xf(w & 0xFFFF, n, p + 5);
            pos += need;
            continue;
        }
        case 0x20: case 0x28: case 0x30: case 0x38:  // LOAD_INDX_A..D
            if (avail < 5) goto partial;
            load_indexed(12 + ((cmd - 0x20) >> 3), be32(p + 1));
            pos += 5;
            continue;
        case 0x40: {                             // CALL_DL
            if (avail < 9) goto partial;
            uint32_t addr = be32(p + 1) & 0x03FFFFFF, size = be32(p + 5);
            process(phys_ptr(addr), size, false);
            pos += 9;
            continue;
        }
        case 0x44: pos += 1; continue;
        case 0x61:                               // LOAD_BP_REG
            if (avail < 5) goto partial;
            load_bp(be32(p + 1));
            pos += 5;
            continue;
        default:
            if (cmd & 0x80) {
                if (avail < 3) goto partial;
                int vat = cmd & 7;
                uint16_t count = be16(p + 1);
                uint32_t vsz = vertex_size(vat);
                // A draw in a format the game never set is the parser off its stream: the
                // bytes here are not a command. Said once; GCN_FEED_DUMP has the stream.
                if (!g_state.cp[0x70 + vat]) {
                    static bool warned;
                    if (!warned) { warned = true; LOG(LOG_GX, "draw %02X of %u vertices with VAT%d never set at +%u of %u: the command stream is misparsed", cmd, count, vat, pos, len); }
                }
                need = 3 + vsz * count;
                if (avail < need) goto partial;
                DrawCall dc{(uint8_t)(cmd & 0xF8), (uint8_t)vat, count, p + 3, vsz};
                renderer_draw(dc);
                pos += need;
                continue;
            }
            LOG(LOG_GX, "unknown GX opcode %02X at +%u of %u", cmd, pos, len);
            pos += 1;  // resync by skipping
            continue;
        }
    partial:
        if (!partial_ok) LOG(LOG_GX, "truncated command %02X in display list", cmd);
        return partial_ok ? pos : len;
    }
    return pos;
}


}  // namespace gx
