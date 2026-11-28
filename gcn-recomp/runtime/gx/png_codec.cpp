// PNG for texture packs (texpack.h): a reader for the PNGs a pack holds, and a writer for
// dumps that compresses. png.cpp's writer, for screenshots and frame dumps, stores its
// pixels uncompressed, which is fast and as exact, but a dump folder of a few thousand
// textures is worth making smaller. Inflate follows RFC 1951 the way zlib's puff.c (Mark
// Adler, zlib license) does, its canonical-Huffman decode in particular (CREDITS.md);
// deflate here uses only the fixed codes, with LZ77 over a 32 KB window, which with PNG's
// row filters gets most of what a full encoder would.
#include "texpack.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <filesystem>

namespace gx {
namespace {

// ---- CRC-32 and Adler-32 ----
uint32_t crc_table_entry(uint32_t n) {
    uint32_t c = n;
    for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
    return c;
}
const uint32_t* crc_table() {
    static const struct T {
        uint32_t t[256];
        T() { for (uint32_t i = 0; i < 256; i++) t[i] = crc_table_entry(i); }
    } table;
    return table.t;
}
uint32_t crc32(const uint8_t* p, size_t n, uint32_t c = 0xFFFFFFFFu) {
    const uint32_t* t = crc_table();
    for (size_t i = 0; i < n; i++) c = t[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c;
}
uint32_t adler32(const uint8_t* p, size_t n) {
    uint32_t a = 1, b = 0;
    while (n) {
        const size_t k = n < 5552 ? n : 5552;   // the most bytes before b can overflow
        for (size_t i = 0; i < k; i++) { a += p[i]; b += a; }
        a %= 65521; b %= 65521;
        p += k; n -= k;
    }
    return (b << 16) | a;
}
uint32_t rd32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
void put32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back((uint8_t)(x >> 24)); v.push_back((uint8_t)(x >> 16)); v.push_back((uint8_t)(x >> 8)); v.push_back((uint8_t)x);
}

const uint16_t kLenBase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
const uint8_t kLenExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
const uint16_t kDistBase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769,
                                1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
const uint8_t kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

// ---- inflate ----
struct BitIn {
    const uint8_t* p;
    size_t n, pos = 0;
    uint32_t buf = 0;
    int cnt = 0;
    bool err = false;
    uint32_t bits(int need) {
        uint32_t v = buf;
        while (cnt < need) {
            if (pos >= n) { err = true; return 0; }
            v |= (uint32_t)p[pos++] << cnt;
            cnt += 8;
        }
        buf = need == 32 ? 0 : v >> need;
        cnt -= need;
        return v & ((1u << need) - 1);
    }
};
struct Huff {
    uint16_t count[16];
    uint16_t symbol[320];
};
// Canonical code from code lengths. False if over-subscribed; an incomplete code is let
// through (a stream with a single distance code has one).
bool huff_build(Huff& h, const uint8_t* len, int n) {
    memset(h.count, 0, sizeof(h.count));
    for (int s = 0; s < n; s++) h.count[len[s]]++;
    if (h.count[0] == n) return true;
    int left = 1;
    for (int l = 1; l < 16; l++) {
        left = (left << 1) - h.count[l];
        if (left < 0) return false;
    }
    uint16_t offs[16];
    offs[1] = 0;
    for (int l = 1; l < 15; l++) offs[l + 1] = (uint16_t)(offs[l] + h.count[l]);
    for (int s = 0; s < n; s++)
        if (len[s]) h.symbol[offs[len[s]]++] = (uint16_t)s;
    return true;
}
int huff_decode(BitIn& s, const Huff& h) {
    int code = 0, first = 0, index = 0;
    for (int l = 1; l < 16; l++) {
        code |= (int)s.bits(1);
        if (s.err) return -1;
        const int count = h.count[l];
        if (code - count < first) return h.symbol[index + (code - first)];
        index += count;
        first = (first + count) << 1;
        code <<= 1;
    }
    return -1;
}
bool inflate_codes(BitIn& s, std::vector<uint8_t>& out, size_t limit, const Huff& lit, const Huff& dist) {
    for (;;) {
        int sym = huff_decode(s, lit);
        if (sym < 0) return false;
        if (sym < 256) {
            if (out.size() >= limit) return false;
            out.push_back((uint8_t)sym);
        } else if (sym == 256) {
            return true;
        } else {
            sym -= 257;
            if (sym >= 29) return false;
            const size_t len = kLenBase[sym] + s.bits(kLenExtra[sym]);
            const int ds = huff_decode(s, dist);
            if (ds < 0 || ds >= 30) return false;
            const size_t d = kDistBase[ds] + s.bits(kDistExtra[ds]);
            if (s.err || d > out.size() || out.size() + len > limit) return false;
            const size_t from = out.size() - d;
            for (size_t i = 0; i < len; i++) out.push_back(out[from + i]);
        }
    }
}
// A raw deflate stream into `out`, which may grow to `limit` bytes and no further.
bool inflate(const uint8_t* p, size_t n, std::vector<uint8_t>& out, size_t limit) {
    BitIn s{p, n};
    static const struct Fixed {
        Huff lit, dist;
        Fixed() {
            uint8_t l[288];
            int i = 0;
            for (; i < 144; i++) l[i] = 8;
            for (; i < 256; i++) l[i] = 9;
            for (; i < 280; i++) l[i] = 7;
            for (; i < 288; i++) l[i] = 8;
            huff_build(lit, l, 288);
            for (i = 0; i < 30; i++) l[i] = 5;
            huff_build(dist, l, 30);
        }
    } fixed;
    int last;
    do {
        last = (int)s.bits(1);
        const uint32_t type = s.bits(2);
        if (s.err) return false;
        if (type == 0) {
            s.buf = 0;
            s.cnt = 0;
            if (s.pos + 4 > n) return false;
            const uint32_t len = p[s.pos] | (uint32_t)p[s.pos + 1] << 8;
            const uint32_t nlen = p[s.pos + 2] | (uint32_t)p[s.pos + 3] << 8;
            s.pos += 4;
            if (len != (~nlen & 0xFFFF) || s.pos + len > n || out.size() + len > limit) return false;
            out.insert(out.end(), p + s.pos, p + s.pos + len);
            s.pos += len;
        } else if (type == 1) {
            if (!inflate_codes(s, out, limit, fixed.lit, fixed.dist)) return false;
        } else if (type == 2) {
            const int nlen = (int)s.bits(5) + 257, ndist = (int)s.bits(5) + 1, ncode = (int)s.bits(4) + 4;
            if (s.err || nlen > 286 || ndist > 30) return false;
            static const uint8_t order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
            uint8_t lengths[320] = {};
            for (int i = 0; i < ncode; i++) lengths[order[i]] = (uint8_t)s.bits(3);
            Huff lencode, lit, dist;
            if (s.err || !huff_build(lencode, lengths, 19)) return false;
            int i = 0;
            while (i < nlen + ndist) {
                const int sym = huff_decode(s, lencode);
                if (sym < 0) return false;
                if (sym < 16) {
                    lengths[i++] = (uint8_t)sym;
                    continue;
                }
                uint8_t v = 0;
                int rep;
                if (sym == 16) {
                    if (i == 0) return false;
                    v = lengths[i - 1];
                    rep = 3 + (int)s.bits(2);
                } else if (sym == 17) {
                    rep = 3 + (int)s.bits(3);
                } else {
                    rep = 11 + (int)s.bits(7);
                }
                if (s.err || i + rep > nlen + ndist) return false;
                while (rep--) lengths[i++] = v;
            }
            if (lengths[256] == 0) return false;
            if (!huff_build(lit, lengths, nlen) || !huff_build(dist, lengths + nlen, ndist)) return false;
            if (!inflate_codes(s, out, limit, lit, dist)) return false;
        } else {
            return false;
        }
    } while (!last);
    return true;
}

// ---- deflate (fixed codes) ----
struct BitOut {
    std::vector<uint8_t>& v;
    uint64_t acc = 0;
    int n = 0;
    void put(uint32_t bits, int count) {
        acc |= (uint64_t)bits << n;
        n += count;
        while (n >= 8) {
            v.push_back((uint8_t)acc);
            acc >>= 8;
            n -= 8;
        }
    }
    void flush() {
        if (n > 0) v.push_back((uint8_t)acc);
        acc = 0;
        n = 0;
    }
};
uint32_t reverse_bits(uint32_t c, int len) {
    uint32_t r = 0;
    for (int i = 0; i < len; i++) r |= ((c >> i) & 1) << (len - 1 - i);
    return r;
}
struct FixedCodes {
    uint16_t lit[288];
    uint8_t lit_len[288];
    uint16_t dist[30];
    uint8_t len_sym[259];    // length -> index into kLenBase
    uint8_t dist_sym[32769]; // distance -> index into kDistBase
    FixedCodes() {
        for (int s = 0; s < 288; s++) {
            uint32_t code;
            int len;
            if (s < 144) { code = 0x30 + s; len = 8; }
            else if (s < 256) { code = 0x190 + (s - 144); len = 9; }
            else if (s < 280) { code = (uint32_t)(s - 256); len = 7; }
            else { code = 0xC0 + (s - 280); len = 8; }
            lit[s] = (uint16_t)reverse_bits(code, len);
            lit_len[s] = (uint8_t)len;
        }
        for (int d = 0; d < 30; d++) dist[d] = (uint16_t)reverse_bits((uint32_t)d, 5);
        for (int l = 3; l <= 258; l++) {
            int i = 28;
            while (kLenBase[i] > l) i--;
            len_sym[l] = (uint8_t)i;
        }
        for (int d = 1; d <= 32768; d++) {
            int i = 29;
            while (kDistBase[i] > d) i--;
            dist_sym[d] = (uint8_t)i;
        }
    }
};
void deflate_fixed(const uint8_t* p, size_t n, std::vector<uint8_t>& out) {
    static const FixedCodes fc;
    BitOut b{out};
    b.put(1, 1);   // the last block
    b.put(1, 2);   // fixed codes
    constexpr int kHashBits = 15, kWindow = 32768, kMaxChain = 32;
    std::vector<int32_t> head(1 << kHashBits, -1), prev(kWindow, -1);
    auto hash3 = [&](size_t i) { return ((p[i] << 10) ^ (p[i + 1] << 5) ^ p[i + 2]) & ((1 << kHashBits) - 1); };
    auto insert = [&](size_t i) {
        if (i + 3 > n) return;
        const int h = hash3(i);
        prev[i & (kWindow - 1)] = head[h];
        head[h] = (int32_t)i;
    };
    auto literal = [&](uint8_t c) { b.put(fc.lit[c], fc.lit_len[c]); };
    size_t i = 0;
    while (i < n) {
        size_t best = 0, best_d = 0;
        if (i + 3 <= n) {
            int32_t cand = head[hash3(i)];
            const size_t max_len = std::min<size_t>(258, n - i);
            for (int chain = 0; cand >= 0 && chain < kMaxChain; chain++) {
                const size_t d = i - (size_t)cand;
                if (d > (size_t)kWindow || d == 0) break;
                if (p[cand + best] == p[i + best]) {
                    size_t l = 0;
                    while (l < max_len && p[cand + l] == p[i + l]) l++;
                    if (l > best) {
                        best = l;
                        best_d = d;
                        if (l == max_len) break;
                    }
                }
                const int32_t next = prev[cand & (kWindow - 1)];
                if (next >= cand) break;   // the slot has been reused for a later position
                cand = next;
            }
        }
        if (best >= 3) {
            const int ls = fc.len_sym[best];
            b.put(fc.lit[257 + ls], fc.lit_len[257 + ls]);
            if (kLenExtra[ls]) b.put((uint32_t)(best - kLenBase[ls]), kLenExtra[ls]);
            const int ds = fc.dist_sym[best_d];
            b.put(fc.dist[ds], 5);
            if (kDistExtra[ds]) b.put((uint32_t)(best_d - kDistBase[ds]), kDistExtra[ds]);
            for (size_t k = 0; k < best; k++) insert(i + k);
            i += best;
        } else {
            literal(p[i]);
            insert(i);
            i++;
        }
    }
    b.put(fc.lit[256], fc.lit_len[256]);
    b.flush();
}

void chunk(std::vector<uint8_t>& f, const char* type, const uint8_t* data, size_t n) {
    put32(f, (uint32_t)n);
    const size_t at = f.size();
    f.insert(f.end(), type, type + 4);
    f.insert(f.end(), data, data + n);
    put32(f, crc32(f.data() + at, n + 4) ^ 0xFFFFFFFFu);
}

uint8_t paeth(int a, int b, int c) {
    const int p = a + b - c, pa = abs(p - a), pb = abs(p - b), pc = abs(p - c);
    return (uint8_t)(pa <= pb && pa <= pc ? a : pb <= pc ? b : c);
}

}  // namespace

bool png_write_rgba(const std::filesystem::path& path, const uint8_t* rgba, uint32_t w, uint32_t h) {
    const size_t stride = (size_t)w * 4;
    // Each row with the filter that leaves the smallest sum of its bytes taken as signed,
    // the usual heuristic.
    std::vector<uint8_t> raw((stride + 1) * h), cand(stride);
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t* row = rgba + y * stride;
        const uint8_t* up = y ? rgba + (y - 1) * stride : nullptr;
        uint8_t* dst = raw.data() + y * (stride + 1);
        uint64_t best_sum = ~0ull;
        for (int f = 0; f < 5; f++) {
            uint64_t sum = 0;
            for (size_t x = 0; x < stride; x++) {
                const int a = x >= 4 ? row[x - 4] : 0, b = up ? up[x] : 0, c = (up && x >= 4) ? up[x - 4] : 0;
                uint8_t v = row[x];
                switch (f) {
                case 1: v = (uint8_t)(v - a); break;
                case 2: v = (uint8_t)(v - b); break;
                case 3: v = (uint8_t)(v - ((a + b) >> 1)); break;
                case 4: v = (uint8_t)(v - paeth(a, b, c)); break;
                default: break;
                }
                cand[x] = v;
                sum += v < 128 ? v : 256 - v;
            }
            if (sum < best_sum) {
                best_sum = sum;
                dst[0] = (uint8_t)f;
                memcpy(dst + 1, cand.data(), stride);
            }
        }
    }
    std::vector<uint8_t> z = {0x78, 0x01};
    deflate_fixed(raw.data(), raw.size(), z);
    if (z.size() > raw.size() + raw.size() / 64 + 16) {
        // Noise, which the fixed codes make larger: stored blocks instead.
        z.resize(2);
        for (size_t pos = 0; pos < raw.size() || pos == 0;) {
            const size_t n = std::min<size_t>(65535, raw.size() - pos);
            z.push_back(pos + n == raw.size() ? 1 : 0);
            z.push_back((uint8_t)n); z.push_back((uint8_t)(n >> 8));
            z.push_back((uint8_t)~n); z.push_back((uint8_t)(~n >> 8));
            z.insert(z.end(), raw.begin() + pos, raw.begin() + pos + n);
            pos += n;
            if (!n) break;
        }
    }
    put32(z, adler32(raw.data(), raw.size()));

    std::vector<uint8_t> f = {137, 80, 78, 71, 13, 10, 26, 10};
    uint8_t ihdr[13];
    ihdr[0] = (uint8_t)(w >> 24); ihdr[1] = (uint8_t)(w >> 16); ihdr[2] = (uint8_t)(w >> 8); ihdr[3] = (uint8_t)w;
    ihdr[4] = (uint8_t)(h >> 24); ihdr[5] = (uint8_t)(h >> 16); ihdr[6] = (uint8_t)(h >> 8); ihdr[7] = (uint8_t)h;
    ihdr[8] = 8; ihdr[9] = 6; ihdr[10] = 0; ihdr[11] = 0; ihdr[12] = 0;
    chunk(f, "IHDR", ihdr, 13);
    chunk(f, "IDAT", z.data(), z.size());
    chunk(f, "IEND", nullptr, 0);
    // Written under another name and renamed, so that a reader (or a crash) never sees half a file.
    const std::filesystem::path& final_path = path;
    std::filesystem::path tmp = final_path;
    tmp += ".part";
    {
        std::ofstream o(tmp, std::ios::binary);
        if (!o) return false;
        o.write((const char*)f.data(), (std::streamsize)f.size());
        if (!o) return false;
    }
    std::error_code ec;
    std::filesystem::rename(tmp, final_path, ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
    return true;
}

bool png_decode_rgba(const uint8_t* d, size_t n, std::vector<uint8_t>& rgba, uint32_t& w, uint32_t& h, std::string& err) {
    static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    if (n < 8 || memcmp(d, sig, 8) != 0) { err = "not a PNG"; return false; }
    size_t pos = 8;
    uint32_t depth = 0, ctype = 0, interlace = 0;
    bool have_ihdr = false;
    std::vector<uint8_t> idat;
    uint8_t pal[256][4];
    uint32_t npal = 0;
    for (auto& e : pal) e[0] = e[1] = e[2] = 0, e[3] = 255;
    bool have_key = false;
    uint16_t key[3] = {};
    bool end = false;
    while (!end) {
        if (pos + 12 > n) { err = "truncated"; return false; }
        const uint32_t len = rd32(d + pos);
        const char* type = (const char*)d + pos + 4;
        if (len > n - pos - 12) { err = "truncated"; return false; }
        const uint8_t* c = d + pos + 8;
        if ((crc32(d + pos + 4, len + 4) ^ 0xFFFFFFFFu) != rd32(c + len)) { err = "bad CRC"; return false; }
        if (!memcmp(type, "IHDR", 4)) {
            if (len != 13) { err = "bad IHDR"; return false; }
            w = rd32(c);
            h = rd32(c + 4);
            depth = c[8];
            ctype = c[9];
            interlace = c[12];
            if (c[10] != 0 || c[11] != 0) { err = "unknown compression or filter"; return false; }
            have_ihdr = true;
        } else if (!memcmp(type, "PLTE", 4)) {
            npal = std::min<uint32_t>(len / 3, 256);
            for (uint32_t i = 0; i < npal; i++) pal[i][0] = c[i * 3], pal[i][1] = c[i * 3 + 1], pal[i][2] = c[i * 3 + 2];
        } else if (!memcmp(type, "tRNS", 4)) {
            if (ctype == 3) {
                for (uint32_t i = 0; i < len && i < 256; i++) pal[i][3] = c[i];
            } else if (ctype == 0 && len >= 2) {
                have_key = true;
                key[0] = (uint16_t)(c[0] << 8 | c[1]);
            } else if (ctype == 2 && len >= 6) {
                have_key = true;
                for (int k = 0; k < 3; k++) key[k] = (uint16_t)(c[k * 2] << 8 | c[k * 2 + 1]);
            }
        } else if (!memcmp(type, "IDAT", 4)) {
            idat.insert(idat.end(), c, c + len);
        } else if (!memcmp(type, "IEND", 4)) {
            end = true;
        }
        pos += 12 + (size_t)len;
    }
    if (!have_ihdr) { err = "no IHDR"; return false; }
    if (interlace > 1) { err = "unknown interlace method"; return false; }
    if (w == 0 || h == 0 || w > 16384 || h > 16384) { err = "size out of range"; return false; }
    uint32_t channels;
    switch (ctype) {
    case 0: channels = 1; break;
    case 2: channels = 3; break;
    case 3: channels = 1; break;
    case 4: channels = 2; break;
    case 6: channels = 4; break;
    default: err = "unknown colour type"; return false;
    }
    const bool depth_ok = ctype == 0 ? (depth == 1 || depth == 2 || depth == 4 || depth == 8 || depth == 16)
                        : ctype == 3 ? (depth == 1 || depth == 2 || depth == 4 || depth == 8)
                                     : (depth == 8 || depth == 16);
    if (!depth_ok) { err = "bad bit depth"; return false; }
    if (ctype == 3 && npal == 0) { err = "no palette"; return false; }
    const size_t bits_px = (size_t)channels * depth;
    const size_t bpp = std::max<size_t>(1, bits_px / 8);
    auto stride_of = [&](uint32_t pw) { return ((size_t)pw * bits_px + 7) / 8; };
    // The image as one pass, or Adam7's seven: each pass a smaller image of every dx-th
    // pixel of every dy-th row from (x0, y0), filtered on its own; a pass with no pixels has
    // no rows at all, not even filter bytes.
    struct Pass {
        uint32_t x0, y0, dx, dy;
    };
    static const Pass kAdam7[7] = {{0, 0, 8, 8}, {4, 0, 8, 8}, {0, 4, 4, 8}, {2, 0, 4, 4},
                                   {0, 2, 2, 4}, {1, 0, 2, 2}, {0, 1, 1, 2}};
    static const Pass kWhole[1] = {{0, 0, 1, 1}};
    const Pass* passes = interlace ? kAdam7 : kWhole;
    const int npasses = interlace ? 7 : 1;
    auto pass_w = [&](const Pass& p) { return w > p.x0 ? (w - p.x0 + p.dx - 1) / p.dx : 0; };
    auto pass_h = [&](const Pass& p) { return h > p.y0 ? (h - p.y0 + p.dy - 1) / p.dy : 0; };
    size_t raw_size = 0;
    for (int i = 0; i < npasses; i++) {
        const uint32_t pw = pass_w(passes[i]), ph = pass_h(passes[i]);
        if (pw && ph) raw_size += (stride_of(pw) + 1) * ph;
    }
    if (idat.size() < 2 || (idat[0] & 0x0F) != 8 || ((idat[0] << 8) | idat[1]) % 31 != 0 || (idat[1] & 0x20)) {
        err = "bad zlib header";
        return false;
    }
    std::vector<uint8_t> raw;
    raw.reserve(raw_size);
    if (!inflate(idat.data() + 2, idat.size() - 2, raw, raw_size) || raw.size() != raw_size) {
        err = "bad compressed data";
        return false;
    }
    rgba.assign((size_t)w * h * 4, 0);
    const uint32_t maxv = (1u << std::min<uint32_t>(depth, 8)) - 1;
    size_t off = 0;
    for (int pi = 0; pi < npasses; pi++) {
        const Pass& ps = passes[pi];
        const uint32_t pw = pass_w(ps), ph = pass_h(ps);
        if (!pw || !ph) continue;
        const size_t stride = stride_of(pw);
        uint8_t* const base = raw.data() + off;
        off += (stride + 1) * ph;
        // Undo the row filters in place.
        for (uint32_t y = 0; y < ph; y++) {
            uint8_t* row = base + y * (stride + 1);
            const uint8_t f = row[0];
            uint8_t* cur = row + 1;
            const uint8_t* up = y ? base + (y - 1) * (stride + 1) + 1 : nullptr;
            if (f > 4) { err = "bad row filter"; return false; }
            for (size_t x = 0; x < stride; x++) {
                const int a = x >= bpp ? cur[x - bpp] : 0, b = up ? up[x] : 0, c = (up && x >= bpp) ? up[x - bpp] : 0;
                switch (f) {
                case 1: cur[x] = (uint8_t)(cur[x] + a); break;
                case 2: cur[x] = (uint8_t)(cur[x] + b); break;
                case 3: cur[x] = (uint8_t)(cur[x] + ((a + b) >> 1)); break;
                case 4: cur[x] = (uint8_t)(cur[x] + paeth(a, b, c)); break;
                default: break;
                }
            }
        }
        for (uint32_t y = 0; y < ph; y++) {
            const uint8_t* row = base + y * (stride + 1) + 1;
            uint8_t* out = rgba.data() + (size_t)(ps.y0 + y * ps.dy) * w * 4;
            // Sample k of pixel x: its full value (16 bits at depth 16), for the colour key.
            auto sample = [&](uint32_t x, uint32_t k) -> uint32_t {
                const size_t bit = ((size_t)x * channels + k) * depth;
                if (depth == 16) return (uint32_t)row[bit / 8] << 8 | row[bit / 8 + 1];
                if (depth == 8) return row[bit / 8];
                return (row[bit / 8] >> (8 - depth - bit % 8)) & maxv;
            };
            auto to8 = [&](uint32_t v) -> uint8_t { return depth == 16 ? (uint8_t)(v >> 8) : (uint8_t)(v * 255 / maxv); };
            for (uint32_t x = 0; x < pw; x++) {
                uint8_t* o = out + (size_t)(ps.x0 + x * ps.dx) * 4;
                switch (ctype) {
                case 0: {
                    const uint32_t v = sample(x, 0);
                    o[0] = o[1] = o[2] = to8(v);
                    o[3] = have_key && v == key[0] ? 0 : 255;
                    break;
                }
                case 2: {
                    const uint32_t r = sample(x, 0), g = sample(x, 1), b = sample(x, 2);
                    o[0] = to8(r); o[1] = to8(g); o[2] = to8(b);
                    o[3] = have_key && r == key[0] && g == key[1] && b == key[2] ? 0 : 255;
                    break;
                }
                case 3: {
                    const uint32_t i = sample(x, 0);
                    memcpy(o, pal[i < npal ? i : 0], 4);
                    break;
                }
                case 4:
                    o[0] = o[1] = o[2] = to8(sample(x, 0));
                    o[3] = to8(sample(x, 1));
                    break;
                default:
                    for (uint32_t k = 0; k < 4; k++) o[k] = to8(sample(x, k));
                    break;
                }
            }
        }
    }
    return true;
}

bool png_read_rgba(const std::filesystem::path& path, std::vector<uint8_t>& rgba, uint32_t& w, uint32_t& h, std::string& err) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) { err = "cannot open"; return false; }
    const std::streamsize n = f.tellg();
    if (n <= 0 || n > (std::streamsize)1 << 30) { err = "empty or too large"; return false; }
    std::vector<uint8_t> data((size_t)n);
    f.seekg(0);
    if (!f.read((char*)data.data(), n)) { err = "cannot read"; return false; }
    return png_decode_rgba(data.data(), data.size(), rgba, w, h, err);
}

}  // namespace gx
