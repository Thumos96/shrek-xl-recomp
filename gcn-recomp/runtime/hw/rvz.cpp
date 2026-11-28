// Dolphin's RVZ and WIA images, read in place. The format is described in rvz.py's
// docstring (recomp/rvz.py), which decodes the same images to an .iso at build time; this
// is the same reading, a group at a time, for a GameCube disc (no partitions):
//
//   header 1, 0x48 bytes; header 2 after it: disc type, compression, chunk size, the disc's
//   first 0x80 bytes, and where the raw-data and group tables are. The tables are
//   compressed like the groups.
//   raw-data entry  a range of the disc, stored as a run of groups of `chunk` bytes from
//                   its offset rounded down to 0x8000
//   group entry     where the group's bytes are (offset / 4) and their size (RVZ: the top
//                   bit says compressed, and a third word is the size of its packed
//                   stream); a size of 0 is a group of zeros
//
// An RVZ group with a packed size decodes to a stream of records: a big-endian size whose
// top bit marks padding, then that many bytes of data or a 68-byte seed from which the
// disc's pseudo-random padding is generated again (Junk below).
#include "rvz.h"
#include "../platform.h"
#include <zstd.h>
#include <algorithm>
#include <cstring>
#include <mutex>
#include <vector>

namespace {

uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
uint64_t be64(const uint8_t* p) { return (uint64_t)be32(p) << 32 | be32(p + 4); }

constexpr uint32_t kBlock = 0x8000;  // padding is generated in step with 0x8000-byte blocks
constexpr int kLfgK = 521, kLfgJ = 32, kSeedWords = 17;

// The padding generator: a lagged Fibonacci generator over 521 words, put out as their
// big-endian bytes.
struct Junk {
    uint32_t w[kLfgK];
    uint32_t pos = 0;  // byte position in w

    explicit Junk(const uint8_t* seed) {
        for (int i = 0; i < kSeedWords; i++) w[i] = be32(seed + 4 * i);
        for (int i = kSeedWords; i < kLfgK; i++) w[i] = (w[i - 17] << 23) ^ (w[i - 16] >> 9) ^ w[i - 1];
        for (uint32_t& x : w) x = (x & 0xFF00FFFFu) | ((x >> 2) & 0x00FF0000u);
        for (int i = 0; i < 4; i++) forward();
    }
    void forward() {
        for (int i = 0; i < kLfgJ; i++) w[i] ^= w[i + kLfgK - kLfgJ];
        for (int i = kLfgJ; i < kLfgK; i++) w[i] ^= w[i - kLfgJ];
    }
    void skip(uint32_t n) {
        pos += n;
        while (pos >= kLfgK * 4) { forward(); pos -= kLfgK * 4; }
    }
    void take(uint8_t* out, uint32_t n) {
        while (n--) {
            *out++ = (uint8_t)(w[pos >> 2] >> (24 - 8 * (pos & 3)));
            if (++pos == kLfgK * 4) { forward(); pos = 0; }
        }
    }
};

struct Raw { uint64_t off, end, base; uint32_t group, count; };
struct Cached { uint32_t group = UINT32_MAX; std::vector<uint8_t> data; };

PlatFile* g_f;
bool g_rvz;
uint32_t g_comp, g_chunk;
uint8_t g_disc_header[0x80];
std::vector<Raw> g_raws;
std::vector<uint8_t> g_groups;  // the decoded group table
std::mutex g_mutex;
Cached g_cache[4];
uint32_t g_cache_next;
ZSTD_DCtx* g_dctx;

bool decompress(const std::vector<uint8_t>& in, std::vector<uint8_t>& out, std::string* err = nullptr) {
    if (g_comp == 0) { out = in; return true; }
    // Zstandard (5); rvz_unsupported has turned the others away.
    ZSTD_DCtx_reset(g_dctx, ZSTD_reset_session_only);
    out.clear();
    ZSTD_inBuffer ib{in.data(), in.size(), 0};
    size_t ret = 1;
    while (ret != 0) {
        const size_t have = out.size();
        out.resize(have + std::max<size_t>(ZSTD_DStreamOutSize(), in.size() * 2));
        ZSTD_outBuffer ob{out.data() + have, out.size() - have, 0};
        ret = ZSTD_decompressStream(g_dctx, &ob, &ib);
        out.resize(have + ob.pos);
        if (ZSTD_isError(ret)) {
            if (err) *err = ZSTD_getErrorName(ret);
            return false;
        }
        if (ib.pos == ib.size && ob.pos == 0) break;  // truncated input
    }
    return ret == 0;
}

bool read_file(uint64_t off, uint32_t n, std::vector<uint8_t>& out) {
    out.resize(n);
    return n == 0 || plat_read_at(g_f, off, out.data(), n);
}

// Group `gi` (an index into the group table) of `raw`, its `k`th: `len` bytes of the disc
// from `start`.
bool decode_group(uint32_t gi, uint64_t start, uint32_t len, std::vector<uint8_t>& out) {
    const size_t esz = g_rvz ? 12 : 8;
    if ((size_t)(gi + 1) * esz > g_groups.size()) return false;
    const uint8_t* e = &g_groups[gi * esz];
    const uint64_t where = (uint64_t)be32(e) * 4;
    uint32_t size = be32(e + 4);
    const uint32_t packed = g_rvz ? be32(e + 8) : 0;
    bool compressed = g_comp != 0;
    if (g_rvz) { compressed = compressed && (size & 0x80000000u); size &= 0x7FFFFFFFu; }
    if (size == 0) { out.assign(len, 0); return true; }
    std::vector<uint8_t> raw, data;
    if (!read_file(where, size, raw)) return false;
    if (compressed) { if (!decompress(raw, data)) return false; }
    else data.swap(raw);
    if (!packed) {
        if (data.size() < len) return false;
        data.resize(len);
        out.swap(data);
        return true;
    }
    out.clear();
    out.reserve(len);
    size_t p = 0;
    while (out.size() < len) {
        if (p + 4 > data.size()) return false;
        const uint32_t word = be32(&data[p]);
        p += 4;
        const uint32_t n = word & 0x7FFFFFFFu;
        const size_t have = out.size();
        if (have + n > len) return false;
        out.resize(have + n);
        if (word & 0x80000000u) {
            if (p + 4 * kSeedWords > data.size()) return false;
            Junk g(&data[p]);
            p += 4 * kSeedWords;
            g.skip((uint32_t)((start + have) % kBlock));
            g.take(&out[have], n);
        } else {
            if (p + n > data.size()) return false;
            memcpy(&out[have], &data[p], n);
            p += n;
        }
    }
    return true;
}

const std::vector<uint8_t>* group(uint32_t gi, uint64_t start, uint32_t len) {
    for (Cached& c : g_cache)
        if (c.group == gi) return &c.data;
    Cached& c = g_cache[g_cache_next++ % 4];
    c.group = UINT32_MAX;
    if (!decode_group(gi, start, len, c.data)) return nullptr;
    c.group = gi;
    return &c.data;
}

}  // namespace

std::string rvz_unsupported(const uint8_t* hdr) {
    const uint32_t type = be32(hdr + 0x48), comp = be32(hdr + 0x4C);
    if (type != 1) return "it is a Wii disc";
    if (comp == 0 || comp == 5) return std::string();
    static const char* names[] = {"none", "purge", "bzip2", "LZMA", "LZMA2", "Zstandard"};
    return std::string("it is compressed with ") + (comp < 6 ? names[comp] : "an unknown method") +
           ", which the game reads only once the build has decoded it (Zstandard, Dolphin's default "
           "for .rvz, it reads directly)";
}

bool rvz_open(PlatFile* f, std::string& err) {
    uint8_t h[0x48 + 0xDC];
    if (!plat_read_at(f, 0, h, sizeof(h))) { err = "cannot read its header"; return false; }
    err = rvz_unsupported(h);
    if (!err.empty()) return false;
    g_f = f;
    g_rvz = !memcmp(h, "RVZ\x01", 4);
    const uint8_t* h2 = h + 0x48;
    g_comp = be32(h2 + 4);
    g_chunk = be32(h2 + 0xC);
    memcpy(g_disc_header, h2 + 0x10, sizeof(g_disc_header));
    if (be32(h2 + 0x90)) { err = "it has partitions, which a GameCube disc does not"; return false; }
    if (!g_chunk) { err = "its chunk size is 0"; return false; }
    if (!g_dctx) g_dctx = ZSTD_createDCtx();
    const uint32_t n_raw = be32(h2 + 0xB4), n_grp = be32(h2 + 0xC4);
    std::vector<uint8_t> packed, raws;
    if (!read_file(be64(h2 + 0xB8), be32(h2 + 0xC0), packed) || !decompress(packed, raws, &err) ||
        !read_file(be64(h2 + 0xC8), be32(h2 + 0xD0), packed) || !decompress(packed, g_groups, &err) ||
        raws.size() < (size_t)n_raw * 24 || g_groups.size() < (size_t)n_grp * (g_rvz ? 12 : 8)) {
        if (err.empty()) err = "its tables cannot be read";
        return false;
    }
    g_raws.clear();
    for (uint32_t r = 0; r < n_raw; r++) {
        const uint8_t* e = &raws[r * 24];
        Raw raw;
        raw.off = be64(e);
        raw.end = raw.off + be64(e + 8);
        raw.base = raw.off - raw.off % kBlock;
        raw.group = be32(e + 16);
        raw.count = be32(e + 20);
        g_raws.push_back(raw);
    }
    std::sort(g_raws.begin(), g_raws.end(), [](const Raw& a, const Raw& b) { return a.off < b.off; });
    return true;
}

bool rvz_read(uint64_t offset, void* dst, uint32_t len) {
    std::lock_guard<std::mutex> lk(g_mutex);
    uint8_t* p = (uint8_t*)dst;
    while (len) {
        uint32_t n = len;
        if (offset < sizeof(g_disc_header)) {
            n = (uint32_t)std::min<uint64_t>(n, sizeof(g_disc_header) - offset);
            memcpy(p, g_disc_header + offset, n);
        } else {
            const Raw* raw = nullptr;
            for (const Raw& r : g_raws)
                if (offset < r.end) { raw = &r; break; }
            if (!raw || offset < raw->off) {
                // Not stored: zeros up to the next stored range.
                if (raw) n = (uint32_t)std::min<uint64_t>(n, raw->off - offset);
                memset(p, 0, n);
            } else {
                const uint64_t k = (offset - raw->base) / g_chunk;
                const uint64_t start = raw->base + k * g_chunk;
                const uint32_t glen = (uint32_t)std::min<uint64_t>(g_chunk, raw->end - start);
                if (k >= raw->count) return false;
                const std::vector<uint8_t>* g = group(raw->group + (uint32_t)k, start, glen);
                if (!g) return false;
                const uint32_t in = (uint32_t)(offset - start);
                n = (uint32_t)std::min<uint64_t>(n, glen - in);
                memcpy(p, g->data() + in, n);
            }
        }
        p += n;
        offset += n;
        len -= n;
    }
    return true;
}
