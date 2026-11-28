// DDS for texture packs (texpack.h): the header, legacy and DX10, and decoders for the
// block formats a pack's DDS files use, for a GL that cannot sample them itself. BC1-BC3
// follow the S3TC extension's description; BC7 follows the BPTC one (the mode table,
// partition and anchor tables, and weights are the format's own).
#include "texpack.h"

#include <algorithm>
#include <cstring>
#include <fstream>

namespace gx {
namespace {

uint32_t le32(const uint8_t* p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
uint16_t le16(const uint8_t* p) { return (uint16_t)(p[0] | p[1] << 8); }

// ---- BC1-BC3 ----
void rgb565(uint16_t c, int out[3]) {
    const int r = (c >> 11) & 31, g = (c >> 5) & 63, b = c & 31;
    out[0] = (r << 3) | (r >> 2);
    out[1] = (g << 2) | (g >> 4);
    out[2] = (b << 3) | (b >> 2);
}
// A BC1 colour block into 16 RGBA texels. `four`: always the four-colour mode, as BC2 and
// BC3's colour blocks are; BC1 has three colours and transparent black where c0 <= c1.
void bc1_colors(const uint8_t* b, bool four, uint8_t out[16][4]) {
    const uint16_t c0 = le16(b), c1 = le16(b + 2);
    int p[4][4];
    rgb565(c0, p[0]);
    rgb565(c1, p[1]);
    p[0][3] = p[1][3] = p[2][3] = p[3][3] = 255;
    if (four || c0 > c1) {
        for (int k = 0; k < 3; k++) {
            p[2][k] = (2 * p[0][k] + p[1][k]) / 3;
            p[3][k] = (p[0][k] + 2 * p[1][k]) / 3;
        }
    } else {
        for (int k = 0; k < 3; k++) {
            p[2][k] = (p[0][k] + p[1][k]) / 2;
            p[3][k] = 0;
        }
        p[3][3] = 0;
    }
    const uint32_t idx = le32(b + 4);
    for (int i = 0; i < 16; i++) {
        const int* c = p[(idx >> (2 * i)) & 3];
        for (int k = 0; k < 4; k++) out[i][k] = (uint8_t)c[k];
    }
}
void bc3_alpha(const uint8_t* b, uint8_t out[16][4]) {
    const int a0 = b[0], a1 = b[1];
    int a[8] = {a0, a1};
    if (a0 > a1) {
        for (int i = 1; i < 7; i++) a[i + 1] = ((7 - i) * a0 + i * a1) / 7;
    } else {
        for (int i = 1; i < 5; i++) a[i + 1] = ((5 - i) * a0 + i * a1) / 5;
        a[6] = 0;
        a[7] = 255;
    }
    uint64_t bits = 0;
    for (int i = 0; i < 6; i++) bits |= (uint64_t)b[2 + i] << (8 * i);
    for (int i = 0; i < 16; i++) out[i][3] = (uint8_t)a[(bits >> (3 * i)) & 7];
}

// ---- BC7 ----
struct Bc7Mode {
    uint8_t subsets, part_bits, rot_bits, isb_bits, color_bits, alpha_bits, ep_pbits, sh_pbits, ib, ib2;
};
const Bc7Mode kBc7Modes[8] = {
    {3, 4, 0, 0, 4, 0, 1, 0, 3, 0}, {2, 6, 0, 0, 6, 0, 0, 1, 3, 0}, {3, 6, 0, 0, 5, 0, 0, 0, 2, 0},
    {2, 6, 0, 0, 7, 0, 1, 0, 2, 0}, {1, 0, 2, 1, 5, 6, 0, 0, 2, 3}, {1, 0, 2, 0, 7, 8, 0, 0, 2, 2},
    {1, 0, 0, 0, 7, 7, 1, 0, 4, 0}, {2, 6, 0, 0, 5, 5, 1, 0, 2, 0},
};
// Two subsets: bit i of entry p is pixel i's subset.
const uint16_t kPart2[64] = {
    0xCCCC, 0x8888, 0xEEEE, 0xECC8, 0xC880, 0xFEEC, 0xFEC8, 0xEC80, 0xC800, 0xFFEC, 0xFE80, 0xE800, 0xFFE8,
    0xFF00, 0xFFF0, 0xF000, 0xF710, 0x008E, 0x7100, 0x08CE, 0x008C, 0x7310, 0x3100, 0x8CCE, 0x088C, 0x3110,
    0x6666, 0x366C, 0x17E8, 0x0FF0, 0x718E, 0x399C, 0xAAAA, 0xF0F0, 0x5A5A, 0x33CC, 0x3C3C, 0x55AA, 0x9696,
    0xA55A, 0x73CE, 0x13C8, 0x324C, 0x3BDC, 0x6996, 0xC33C, 0x9966, 0x0660, 0x0272, 0x04E4, 0x4E40, 0x2720,
    0xC936, 0x936C, 0x39C6, 0x639C, 0x9336, 0x9CC6, 0x817E, 0xE718, 0xCCF0, 0x0FCC, 0x7744, 0xEE22};
// Three subsets: bits 2i..2i+1 of entry p are pixel i's subset.
const uint32_t kPart3[64] = {
    0xAA685050, 0x6A5A5040, 0x5A5A4200, 0x5450A0A8, 0xA5A50000, 0xA0A05050, 0x5555A0A0, 0x5A5A5050,
    0xAA550000, 0xAA555500, 0xAAAA5500, 0x90909090, 0x94949494, 0xA4A4A4A4, 0xA9A59450, 0x2A0A4250,
    0xA5945040, 0x0A425054, 0xA5A5A500, 0x55A0A0A0, 0xA8A85454, 0x6A6A4040, 0xA4A45000, 0x1A1A0500,
    0x0050A4A4, 0xAAA59090, 0x14696914, 0x69691400, 0xA08585A0, 0xAA821414, 0x50A4A450, 0x6A5A0200,
    0xA9A58000, 0x5090A0A8, 0xA8A09050, 0x24242424, 0x00AA5500, 0x24924924, 0x24499224, 0x50A50A50,
    0x500AA550, 0xAAAA4444, 0x66660000, 0xA5A0A5A0, 0x50A050A0, 0x69286928, 0x44AAAA44, 0x66666600,
    0xAA444444, 0x54A854A8, 0x95809580, 0x96969600, 0xA85454A8, 0x80959580, 0xAA141414, 0x96960000,
    0xAAAA1414, 0xA05050A0, 0xA0A5A5A0, 0x96000000, 0x40804080, 0xA9A8A9A8, 0xAAAAAA44, 0x2A4A5254};
const uint8_t kAnchor2[64] = {15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15,
                              15, 2,  8,  2,  2,  8,  8,  15, 2,  8,  2,  2,  8,  8,  2,  2,
                              15, 15, 6,  8,  2,  8,  15, 15, 2,  8,  2,  2,  2,  15, 15, 6,
                              6,  2,  6,  8,  15, 15, 2,  2,  15, 15, 15, 15, 15, 2,  2,  15};
const uint8_t kAnchor3a[64] = {3,  3,  15, 15, 8,  3,  15, 15, 8,  8,  6,  6,  6,  5,  3,  3,
                               3,  3,  8,  15, 3,  3,  6,  10, 5,  8,  8,  6,  8,  5,  15, 15,
                               8,  15, 3,  5,  6,  10, 8,  15, 15, 3,  15, 5,  15, 15, 15, 15,
                               3,  15, 5,  5,  5,  8,  5,  10, 5,  10, 8,  13, 15, 12, 3,  3};
const uint8_t kAnchor3b[64] = {15, 8,  8,  3,  15, 15, 3,  8,  15, 15, 15, 15, 15, 15, 15, 8,
                               15, 8,  15, 3,  15, 8,  15, 8,  3,  15, 6,  10, 15, 15, 10, 8,
                               15, 3,  15, 10, 10, 8,  9,  10, 6,  15, 8,  15, 3,  6,  6,  8,
                               15, 3,  15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 3,  15, 15, 8};
const uint8_t kW2[4] = {0, 21, 43, 64};
const uint8_t kW3[8] = {0, 9, 18, 27, 37, 46, 55, 64};
const uint8_t kW4[16] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};
const uint8_t* weights(int bits) { return bits == 2 ? kW2 : bits == 3 ? kW3 : kW4; }

struct Bits {
    const uint8_t* p;
    int pos = 0;
    uint32_t get(int n) {
        uint32_t v = 0;
        for (int i = 0; i < n; i++, pos++) v |= (uint32_t)((p[pos >> 3] >> (pos & 7)) & 1) << i;
        return v;
    }
};

void bc7_block(const uint8_t* b, uint8_t out[16][4]) {
    int mode = 0;
    while (mode < 8 && !(b[0] & (1 << mode))) mode++;
    if (mode == 8) {   // reserved: transparent black
        memset(out, 0, 64);
        return;
    }
    const Bc7Mode& m = kBc7Modes[mode];
    Bits bits{b, mode + 1};
    const uint32_t part = bits.get(m.part_bits), rot = bits.get(m.rot_bits), isb = bits.get(m.isb_bits);
    const int ns = m.subsets;
    int ep[3][2][4];   // [subset][endpoint][channel]
    for (int c = 0; c < 3; c++)
        for (int s = 0; s < ns; s++)
            for (int e = 0; e < 2; e++) ep[s][e][c] = (int)bits.get(m.color_bits);
    for (int s = 0; s < ns; s++)
        for (int e = 0; e < 2; e++) ep[s][e][3] = m.alpha_bits ? (int)bits.get(m.alpha_bits) : 255;
    int cbits = m.color_bits, abits = m.alpha_bits;
    if (m.ep_pbits) {
        for (int s = 0; s < ns; s++)
            for (int e = 0; e < 2; e++) {
                const int pb = (int)bits.get(1);
                for (int c = 0; c < 3; c++) ep[s][e][c] = ep[s][e][c] << 1 | pb;
                if (m.alpha_bits) ep[s][e][3] = ep[s][e][3] << 1 | pb;
            }
        cbits++;
        if (abits) abits++;
    } else if (m.sh_pbits) {
        for (int s = 0; s < ns; s++) {
            const int pb = (int)bits.get(1);
            for (int e = 0; e < 2; e++)
                for (int c = 0; c < 3; c++) ep[s][e][c] = ep[s][e][c] << 1 | pb;
        }
        cbits++;
    }
    auto expand = [](int v, int n) { return (v << (8 - n)) | (v >> (2 * n - 8)); };
    for (int s = 0; s < ns; s++)
        for (int e = 0; e < 2; e++) {
            for (int c = 0; c < 3; c++) ep[s][e][c] = expand(ep[s][e][c], cbits);
            if (abits) ep[s][e][3] = expand(ep[s][e][3], abits);
        }
    int subset[16], anchor[3] = {0, 0, 0};
    for (int i = 0; i < 16; i++)
        subset[i] = ns == 1 ? 0 : ns == 2 ? (kPart2[part] >> i) & 1 : (kPart3[part] >> (2 * i)) & 3;
    if (ns == 2) anchor[1] = kAnchor2[part];
    if (ns == 3) {
        anchor[1] = kAnchor3a[part];
        anchor[2] = kAnchor3b[part];
    }
    auto is_anchor = [&](int i) { return i == anchor[0] || (ns > 1 && i == anchor[1]) || (ns > 2 && i == anchor[2]); };
    int idx[16], idx2[16];
    for (int i = 0; i < 16; i++) idx[i] = (int)bits.get(is_anchor(i) ? m.ib - 1 : m.ib);
    if (m.ib2)
        for (int i = 0; i < 16; i++) idx2[i] = (int)bits.get(i == 0 ? m.ib2 - 1 : m.ib2);
    for (int i = 0; i < 16; i++) {
        const int (*e)[4] = ep[subset[i]];
        int ci, ai, cb, ab;
        if (m.ib2) {
            ci = isb ? idx2[i] : idx[i];
            ai = isb ? idx[i] : idx2[i];
            cb = isb ? m.ib2 : m.ib;
            ab = isb ? m.ib : m.ib2;
        } else {
            ci = ai = idx[i];
            cb = ab = m.ib;
        }
        const int wc = weights(cb)[ci], wa = weights(ab)[ai];
        int px[4];
        for (int c = 0; c < 3; c++) px[c] = ((64 - wc) * e[0][c] + wc * e[1][c] + 32) >> 6;
        px[3] = ((64 - wa) * e[0][3] + wa * e[1][3] + 32) >> 6;
        if (rot) std::swap(px[3], px[rot - 1]);
        for (int c = 0; c < 4; c++) out[i][c] = (uint8_t)px[c];
    }
}

}  // namespace

size_t dds_level_size(uint32_t fmt, uint32_t w, uint32_t h) {
    if (fmt == kDdsRGBA8) return (size_t)w * h * 4;
    const size_t blocks = (size_t)std::max(1u, (w + 3) / 4) * std::max(1u, (h + 3) / 4);
    return blocks * (fmt == kDdsBC1 ? 8 : 16);
}

void bc_decode_level(uint32_t fmt, const uint8_t* src, uint32_t w, uint32_t h, uint8_t* rgba) {
    if (fmt == kDdsRGBA8) {
        memcpy(rgba, src, (size_t)w * h * 4);
        return;
    }
    const uint32_t bw = std::max(1u, (w + 3) / 4), bh = std::max(1u, (h + 3) / 4);
    const size_t bsize = fmt == kDdsBC1 ? 8 : 16;
    uint8_t px[16][4];
    for (uint32_t by = 0; by < bh; by++)
        for (uint32_t bx = 0; bx < bw; bx++) {
            const uint8_t* b = src + ((size_t)by * bw + bx) * bsize;
            switch (fmt) {
            case kDdsBC1: bc1_colors(b, false, px); break;
            case kDdsBC2:
                bc1_colors(b + 8, true, px);
                for (int i = 0; i < 16; i++) px[i][3] = (uint8_t)(((b[i / 2] >> (4 * (i & 1))) & 15) * 17);
                break;
            case kDdsBC3:
                bc1_colors(b + 8, true, px);
                bc3_alpha(b, px);
                break;
            default: bc7_block(b, px); break;
            }
            for (int i = 0; i < 16; i++) {
                const uint32_t x = bx * 4 + (i & 3), y = by * 4 + (i >> 2);
                if (x < w && y < h) memcpy(rgba + ((size_t)y * w + x) * 4, px[i], 4);
            }
        }
}

// A DDS: "DDS ", the 124-byte header, the DX10 header where the pixel format's FourCC is
// "DX10", then each level in turn, biggest first. Formats: DXT1 (BC1), DXT2/DXT3 (BC2),
// DXT4/DXT5 (BC3) by FourCC; BC1-BC3 and BC7, and R8G8B8A8 and B8G8R8A8, by DXGI format
// (the _SRGB ones too, their values taken as they are, as the game's own textures are);
// and 32-bit RGB with masks (with or without alpha), whose texels are put into RGBA order.
// A texture array, cube map or volume is refused.
bool dds_decode(const uint8_t* d, size_t n, DdsImage& img, std::string& err) {
    if (n < 128 || memcmp(d, "DDS ", 4) != 0 || le32(d + 4) != 124) { err = "not a DDS"; return false; }
    const uint8_t* hd = d + 4;
    const uint32_t flags = le32(hd + 4), h = le32(hd + 8), w = le32(hd + 12);
    uint32_t mips = (flags & 0x20000) ? le32(hd + 24) : 1;
    const uint8_t* pf = hd + 72;
    const uint32_t pf_flags = le32(pf + 4), fourcc = le32(pf + 8), bitcount = le32(pf + 12);
    const uint32_t caps2 = le32(hd + 108);
    if (w == 0 || h == 0 || w > 16384 || h > 16384) { err = "size out of range"; return false; }
    if (caps2 & 0x200 || caps2 & 0x200000) { err = "a cube map or volume, not a 2D texture"; return false; }
    size_t off = 128;
    uint32_t masks[4] = {0, 0, 0, 0};
    bool swizzle = false;
    auto cc = [](const char* s) { return (uint32_t)s[0] | (uint32_t)s[1] << 8 | (uint32_t)s[2] << 16 | (uint32_t)s[3] << 24; };
    if (pf_flags & 0x4) {   // DDPF_FOURCC
        if (fourcc == cc("DXT1")) img.format = kDdsBC1;
        else if (fourcc == cc("DXT2") || fourcc == cc("DXT3")) img.format = kDdsBC2;
        else if (fourcc == cc("DXT4") || fourcc == cc("DXT5")) img.format = kDdsBC3;
        else if (fourcc == cc("DX10")) {
            if (n < 148) { err = "truncated"; return false; }
            const uint32_t dxgi = le32(d + 128), dim = le32(d + 132), array = le32(d + 140);
            off = 148;
            if (dim != 3 || array > 1) { err = "not a single 2D texture"; return false; }
            switch (dxgi) {
            case 71: case 72: img.format = kDdsBC1; break;
            case 74: case 75: img.format = kDdsBC2; break;
            case 77: case 78: img.format = kDdsBC3; break;
            case 98: case 99: img.format = kDdsBC7; break;
            case 28: case 29: img.format = kDdsRGBA8; break;
            case 87: case 91:
                img.format = kDdsRGBA8;
                swizzle = true;
                masks[0] = 0x00FF0000; masks[1] = 0x0000FF00; masks[2] = 0x000000FF; masks[3] = 0xFF000000;
                break;
            default: err = "unsupported DXGI format " + std::to_string(dxgi); return false;
            }
        } else {
            char s[5] = {(char)fourcc, (char)(fourcc >> 8), (char)(fourcc >> 16), (char)(fourcc >> 24), 0};
            for (char& c : s) if (c && (c < 32 || c > 126)) c = '?';
            err = std::string("unsupported format ") + s;
            return false;
        }
    } else if ((pf_flags & 0x40) && bitcount == 32) {   // DDPF_RGB
        img.format = kDdsRGBA8;
        masks[0] = le32(pf + 16);
        masks[1] = le32(pf + 20);
        masks[2] = le32(pf + 24);
        masks[3] = (pf_flags & 0x1) ? le32(pf + 28) : 0;
        swizzle = !(masks[0] == 0xFF && masks[1] == 0xFF00 && masks[2] == 0xFF0000 && masks[3] == 0xFF000000);
    } else {
        err = "unsupported pixel format (only BC1-BC3, BC7 and 32-bit RGBA/BGRA are read)";
        return false;
    }
    if (mips == 0) mips = 1;
    img.width = w;
    img.height = h;
    img.levels.clear();
    uint32_t lw = w, lh = h;
    for (uint32_t l = 0; l < mips && l < 16; l++) {
        const size_t sz = dds_level_size(img.format, lw, lh);
        if (off + sz > n) {
            if (l == 0) { err = "truncated"; return false; }
            break;   // a short chain: the levels that are whole
        }
        img.levels.emplace_back(d + off, d + off + sz);
        off += sz;
        if (lw == 1 && lh == 1) break;
        lw = std::max(1u, lw / 2);
        lh = std::max(1u, lh / 2);
    }
    if (swizzle) {
        // Each channel from wherever its mask puts it, as 8 bits; no mask, no channel
        // (alpha 255).
        auto shift_of = [](uint32_t m) { int s = 0; while (m && !(m & 1)) { m >>= 1; s++; } return s; };
        int sh[4];
        for (int k = 0; k < 4; k++) sh[k] = shift_of(masks[k]);
        for (auto& lv : img.levels)
            for (size_t i = 0; i + 4 <= lv.size(); i += 4) {
                const uint32_t v = le32(&lv[i]);
                for (int k = 0; k < 4; k++)
                    lv[i + k] = masks[k] ? (uint8_t)((v & masks[k]) >> sh[k]) : (k == 3 ? 255 : 0);
            }
    }
    return true;
}

bool dds_read(const std::filesystem::path& path, DdsImage& img, std::string& err) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) { err = "cannot open"; return false; }
    const std::streamsize n = f.tellg();
    if (n <= 0 || n > (std::streamsize)1 << 30) { err = "empty or too large"; return false; }
    std::vector<uint8_t> data((size_t)n);
    f.seekg(0);
    if (!f.read((char*)data.data(), n)) { err = "cannot read"; return false; }
    return dds_decode(data.data(), data.size(), img, err);
}

}  // namespace gx
