// Makes the key list a game ships (gcn_add_game's SHADER_KEYS; see render_set_shader_keys
// in runtime/gx/render_gl.h) from shader caches that runs have left behind, and from key
// lists made before:
//
//   shader_keys OUT.bin IN.bin...
//
// Every key is made canonical by the renderer's own canonicalize_shader_key and kept once,
// in the order first seen -- the order the game first asked for them, so a load that
// stops early has the earliest -- with every draw state any input has it drawn in
// (graphics.md, "Warming programs"), the sample count left out: the renderer puts in the
// run's own. The binaries are left behind: they belong to one driver. Reads caches of
// revision 0 (keys only) and 1, and key lists with or without draw states; writes a list
// with them (kShaderKeysFormat). Built by the `shader_keys` target of a desktop build.
#include "gx/shadergen.h"
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <vector>

using namespace gx;

// render_gl.cpp's cache format.
static constexpr uint32_t kCacheMagic = 0x43535257;
static constexpr uint32_t kCacheFormat = kShaderKeyFormat | 1u << 24, kCacheFormatRev0 = kShaderKeyFormat;

static bool read_file(const char* path, std::vector<uint8_t>& out) {
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    out.resize(n > 0 ? (size_t)n : 0);
    const bool ok = out.empty() || fread(out.data(), 1, out.size(), f) == out.size();
    fclose(f);
    return ok;
}

int main(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s OUT.bin IN.bin...\n", argv[0]);
        return 2;
    }
    std::vector<ShaderKey> keys;
    std::unordered_map<ShaderKey, std::vector<uint32_t>, ShaderKeyHash> draws;
    size_t nstates = 0;
    auto add = [&](ShaderKey k, const uint8_t* w, uint32_t n) {
        canonicalize_shader_key(k);
        auto it = draws.find(k);
        if (it == draws.end()) {
            keys.push_back(k);
            it = draws.emplace(k, std::vector<uint32_t>()).first;
        }
        for (uint32_t i = 0; i < n; i++) {
            uint32_t s;
            memcpy(&s, w + 4 * i, 4);
            s &= ~(3u << 24);   // the sample count is the run's
            bool have = false;
            for (uint32_t x : it->second) have |= x == s;
            if (!have) {
                it->second.push_back(s);
                nstates++;
            }
        }
    };
    for (int i = 2; i < argc; i++) {
        std::vector<uint8_t> d;
        if (!read_file(argv[i], d)) {
            fprintf(stderr, "%s: cannot read\n", argv[i]);
            return 1;
        }
        uint32_t magic = 0, ver = 0;
        if (d.size() >= 8) {
            memcpy(&magic, d.data(), 4);
            memcpy(&ver, d.data() + 4, 4);
        }
        const bool list = magic == kShaderKeysMagic && (ver == kShaderKeyFormat || ver == kShaderKeysFormat);
        const bool cache = magic == kCacheMagic && (ver == kCacheFormat || ver == kCacheFormatRev0);
        if (!list && !cache) {
            fprintf(stderr, "%s: neither a shader cache nor a key list in format %08x\n", argv[i], kShaderKeyFormat);
            return 1;
        }
        // A cache's record: the key, the source's hash (8 bytes), [revision 1: the number of
        // draw states and the states], the binary's format and length (4 each), the binary.
        // A list's: the key, [with draw states: their number and the states]. A truncated
        // last record is dropped.
        const bool with_draws = cache ? ver == kCacheFormat : ver == kShaderKeysFormat;
        const size_t before = keys.size(), states_before = nstates;
        size_t records = 0;
        size_t o = cache ? (ver == kCacheFormat ? 24 : 16) : 8;
        auto u32 = [&](size_t at) {
            uint32_t v;
            memcpy(&v, d.data() + at, 4);
            return v;
        };
        while (true) {
            size_t q = o + sizeof(ShaderKey) + (cache ? 8 : 0);
            uint32_t n = 0;
            if (with_draws) {
                if (q + 4 > d.size()) break;
                n = u32(q);
                q += 4;
            }
            const size_t states_at = q;
            q += (size_t)n * 4;
            if (cache) {
                if (q + 8 > d.size()) break;
                q += 8 + u32(q + 4);
            }
            if (q > d.size()) break;
            ShaderKey k;
            memcpy(&k, d.data() + o, sizeof(k));
            add(k, d.data() + states_at, n);
            records++;
            o = q;
        }
        printf("%s: %zu records, %zu new keys, %zu new draw states\n", argv[i], records, keys.size() - before,
               nstates - states_before);
    }
    FILE* f = fopen(argv[1], "wb");
    if (!f) {
        fprintf(stderr, "%s: cannot write\n", argv[1]);
        return 1;
    }
    const uint32_t hdr[2] = {kShaderKeysMagic, kShaderKeysFormat};
    fwrite(hdr, sizeof(hdr), 1, f);
    for (const ShaderKey& k : keys) {
        const std::vector<uint32_t>& v = draws[k];
        const uint32_t n = (uint32_t)v.size();
        fwrite(&k, sizeof(k), 1, f);
        fwrite(&n, 4, 1, f);
        if (n) fwrite(v.data(), 4, n, f);
    }
    const long size = ftell(f);
    fclose(f);
    printf("%s: %zu keys, %zu draw states, %ld bytes\n", argv[1], keys.size(), nstates, size);
    return 0;
}
