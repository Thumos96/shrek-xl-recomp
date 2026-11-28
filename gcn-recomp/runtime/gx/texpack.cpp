// Texture dumping and custom textures; see texpack.h and docs/graphics.md, "Texture packs".
#include "texpack.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "../runtime.h"
#include "render.h"
#include "texture.h"

namespace fs = std::filesystem;

namespace gx {

// ---------------------------------------------------------------------------
// XXH64, from its specification (xxHash, Yann Collet): what Dolphin names textures by.
// ---------------------------------------------------------------------------
namespace {
constexpr uint64_t kP1 = 11400714785074694791ull, kP2 = 14029467366897019727ull, kP3 = 1609587929392839161ull,
                   kP4 = 9650029242287828579ull, kP5 = 2870177450012600261ull;
inline uint64_t rotl(uint64_t x, int r) { return (x << r) | (x >> (64 - r)); }
inline uint64_t rd64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) v = v << 8 | p[i];   // little-endian, whatever the host
    return v;
}
inline uint32_t rd32le(const uint8_t* p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
inline uint64_t round64(uint64_t acc, uint64_t in) { return rotl(acc + in * kP2, 31) * kP1; }
inline uint64_t merge64(uint64_t h, uint64_t v) { return (h ^ round64(0, v)) * kP1 + kP4; }
}  // namespace

uint64_t xxh64(const void* data, size_t len, uint64_t seed) {
    const uint8_t* p = (const uint8_t*)data;
    const uint8_t* const end = p + len;
    uint64_t h;
    if (len >= 32) {
        uint64_t v1 = seed + kP1 + kP2, v2 = seed + kP2, v3 = seed, v4 = seed - kP1;
        for (; p + 32 <= end; p += 32) {
            v1 = round64(v1, rd64(p));
            v2 = round64(v2, rd64(p + 8));
            v3 = round64(v3, rd64(p + 16));
            v4 = round64(v4, rd64(p + 24));
        }
        h = rotl(v1, 1) + rotl(v2, 7) + rotl(v3, 12) + rotl(v4, 18);
        h = merge64(h, v1);
        h = merge64(h, v2);
        h = merge64(h, v3);
        h = merge64(h, v4);
    } else {
        h = seed + kP5;
    }
    h += len;
    for (; p + 8 <= end; p += 8) h = rotl(h ^ round64(0, rd64(p)), 27) * kP1 + kP4;
    if (p + 4 <= end) {
        h = rotl(h ^ (uint64_t)rd32le(p) * kP1, 23) * kP2 + kP3;
        p += 4;
    }
    for (; p < end; p++) h = rotl(h ^ (uint64_t)*p * kP5, 11) * kP1;
    h ^= h >> 33;
    h *= kP2;
    h ^= h >> 29;
    h *= kP3;
    h ^= h >> 32;
    return h;
}

// ---------------------------------------------------------------------------
// Names
// ---------------------------------------------------------------------------
std::string TexPackName::str(bool wildcard_tlut, bool flip_m) const {
    char buf[96];
    int n = snprintf(buf, sizeof(buf), "tex1_%ux%u%s_%016llx", width, height, (mipmapped != flip_m) ? "_m" : "",
                     (unsigned long long)tex);
    if (has_tlut) {
        if (wildcard_tlut) n += snprintf(buf + n, sizeof(buf) - n, "_$");
        else n += snprintf(buf + n, sizeof(buf) - n, "_%016llx", (unsigned long long)tlut);
    }
    snprintf(buf + n, sizeof(buf) - n, "_%u", fmt);
    return buf;
}

// As Dolphin's TextureInfo::CalculateTextureName: the texels' hash is over level 0 alone, as
// many bytes as its blocks fill; the palette's over the entries from the lowest index level
// 0 uses to the highest, as TMEM holds them. For CI14X2 Dolphin reads each index as the
// byte-swap of a single byte (its source swaps m_ptr[i] where m_ptr is a byte pointer), so
// every index it sees is a multiple of 256: the high byte's low six bits. That is copied
// here as it is, since the point is to land on the names Dolphin gives.
TexPackName texpack_name(const uint8_t* level0, uint32_t bytes, const uint8_t* tlut, uint32_t tlut_entries,
                         uint32_t fmt, uint32_t w, uint32_t h, bool mipmapped) {
    TexPackName n{};
    n.width = w;
    n.height = h;
    n.fmt = fmt;
    n.mipmapped = mipmapped;
    n.tex = xxh64(level0, bytes, 0);
    n.has_tlut = tlut_entries != 0;
    if (n.has_tlut) {
        uint32_t lo = 0xFFFF, hi = 0;
        if (fmt == TF_CI4) {
            for (uint32_t i = 0; i < bytes; i++) {
                const uint32_t a = level0[i] & 15, b = level0[i] >> 4;
                lo = std::min({lo, a, b});
                hi = std::max({hi, a, b});
            }
        } else if (fmt == TF_CI8) {
            for (uint32_t i = 0; i < bytes; i++) {
                lo = std::min<uint32_t>(lo, level0[i]);
                hi = std::max<uint32_t>(hi, level0[i]);
            }
        } else {
            for (uint32_t i = 0; i < bytes; i += 2) {
                const uint32_t v = ((uint32_t)level0[i] << 8) & 0x3FFF;
                lo = std::min(lo, v);
                hi = std::max(hi, v);
            }
        }
        if (lo > hi) lo = hi = 0;
        uint32_t first = std::min(lo, tlut_entries - 1);
        uint32_t count = std::min(hi + 1, tlut_entries) - first;
        n.tlut = xxh64(tlut + first * 2, (size_t)count * 2, 0);
    }
    return n;
}

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------
namespace {

// GCN_DUMP_TEXTURES, GCN_LOAD_TEXTURES, GCN_PREFETCH_TEXTURES (0 or 1) start them, for a
// frontend without the options menu; the menu then sets them as its settings say.
bool env_on(const char* k) {
    const char* v = getenv(k);
    return v && atoi(v) != 0;
}
std::atomic<bool> g_dump{env_on("GCN_DUMP_TEXTURES")}, g_load{env_on("GCN_LOAD_TEXTURES")},
    g_prefetch{env_on("GCN_PREFETCH_TEXTURES")};
std::atomic<uint32_t> g_gen{0};
std::atomic<bool> g_s3tc{false}, g_bptc{false};

size_t custom_bytes(const CustomTex& c) {
    size_t n = 0;
    for (auto& l : c.levels) n += l.size() * 4;
    for (auto& b : c.blocks) n += b.size();
    return n;
}

// A texture the pack has: its files (level 0, and any _mipN) and, once read, the replacement.
struct PackEntry {
    std::vector<fs::path> files;    // [level]; an empty path where the pack has no such level
    fs::path dds;                   // the name's .dds
    bool dds_first = false;         // the .dds comes before the PNG (do_scan), so it is the one drawn
    uint32_t orig_w = 0, orig_h = 0;
    enum State { kIdle, kLoading, kReady, kFailed } state = kIdle;
    std::shared_ptr<const CustomTex> img;
    std::vector<std::pair<uint32_t, uint32_t>> waiters;   // (texture id, its level count)
    uint32_t last_use = 0;
};

struct Job {
    enum Kind { kDump, kLoad, kScan } kind;
    std::shared_ptr<TexData> td;    // kDump
    std::string name;               // kDump: the base name; kLoad: the entry's key
};

std::mutex g_mu;                    // everything below
std::condition_variable g_cv, g_done_cv;
std::deque<Job> g_jobs;
int g_workers = 0;
int g_pending_dumps = 0;
std::unordered_map<std::string, PackEntry> g_index;
enum { kNoIndex, kScanning, kIndexed } g_index_state = kNoIndex;
std::string g_index_id;             // the disc ID the index was read for
std::vector<TexReady> g_ready;
// Counts, for the menu and the logs.
uint32_t g_dumped_textures = 0, g_dumped_files = 0, g_loaded = 0, g_failed = 0;
uint32_t g_dumped_reported = 0;
double g_dump_ms = 0.0;             // the writers' time, all told
size_t g_loaded_bytes = 0;

// Front end only.
std::unordered_set<std::string> g_dumped_names;
std::string g_dump_id;

fs::path user_dir() { return fs::path("textures"); }

void worker_main();
void start_workers_locked() {
    // Two: enough to keep up with a dump of a new area and to read a pack in the background,
    // and few enough to leave the guest and the renderer their cores.
    while (g_workers < 2) {
        g_workers++;
        std::thread(worker_main).detach();
    }
}
void push_job(Job j) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (j.kind == Job::kDump) g_pending_dumps++;
    g_jobs.push_back(std::move(j));
    start_workers_locked();
    g_cv.notify_one();
}

std::string lower(std::string s) {
    for (char& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

// ---- dumping ----
void do_dump(const Job& j) {
    const auto t0 = std::chrono::steady_clock::now();
    const fs::path dir = user_dir() / "dump" / disc_id();
    std::error_code ec;
    fs::create_directories(dir, ec);
    const TexData& t = *j.td;
    uint32_t w = t.width, h = t.height, files = 0;
    for (size_t l = 0; l < t.levels.size(); l++) {
        const std::string file = j.name + (l ? "_mip" + std::to_string(l) : std::string()) + ".png";
        const fs::path path = dir / file;
        if (!fs::exists(path, ec)) {
            if (png_write_rgba(path, (const uint8_t*)t.levels[l].data(), w, h)) files++;
            else fprintf(stderr, "[texpack] cannot write a dump into %s\n", dir.string().c_str());
        }
        w = w > 1 ? w / 2 : 1;
        h = h > 1 ? h / 2 : 1;
    }
    std::lock_guard<std::mutex> lk(g_mu);
    if (files) g_dumped_textures++;
    g_dumped_files += files;
    g_dump_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

// ---- the pack's index ----
// Every PNG and DDS under textures/load/<disc ID>/, and under the folder named by the ID's
// first three characters (Dolphin's region-free folder), subfolders included. A name is the
// file's stem in lower case without its _mipN, and without Dolphin's _arb (arbitrary mipmaps,
// which are taken as ordinary ones here).
//
// Where one name has several files, the first wins, as in Dolphin 2609b: the ID's folder
// before the region-free one, and within a folder the files in the order of their paths
// (case ignored). So a .dds beside a .png of its name is drawn (".dds" sorts first), and a
// PNG in a subfolder that sorts before the DDS's is drawn instead. The other kind stays as
// the fallback for a file that cannot be read.
void do_scan(const std::string& id) {
    std::unordered_map<std::string, PackEntry> idx;
    size_t files = 0;
    std::vector<fs::path> roots = {user_dir() / "load" / id};
    if (id.size() >= 3) roots.push_back(user_dir() / "load" / id.substr(0, 3));
    for (const fs::path& root : roots) {
        std::error_code ec;
        if (!fs::is_directory(root, ec)) continue;
        std::vector<std::pair<std::string, fs::path>> found;   // (path in lower case, path)
        for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
             !ec && it != end; it.increment(ec))
            if (it->is_regular_file(ec)) found.push_back({lower(it->path().generic_string()), it->path()});
        std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        for (const auto& [key, p] : found) {
            const std::string ext = lower(p.extension().string());
            if (ext != ".png" && ext != ".dds") continue;
            std::string stem = lower(p.stem().string());
            if (stem.compare(0, 5, "tex1_") != 0) continue;
            uint32_t level = 0;
            const size_t mip = stem.rfind("_mip");
            if (mip != std::string::npos && mip + 4 < stem.size() &&
                stem.find_first_not_of("0123456789", mip + 4) == std::string::npos) {
                level = (uint32_t)atoi(stem.c_str() + mip + 4);
                stem.resize(mip);
            }
            if (stem.size() > 4 && stem.compare(stem.size() - 4, 4, "_arb") == 0) stem.resize(stem.size() - 4);
            if (level > 15) continue;
            uint32_t ow = 0, oh = 0;
            if (sscanf(stem.c_str() + 5, "%ux%u", &ow, &oh) != 2 || !ow || !oh) continue;
            if (ext == ".dds") {
                if (level) continue;   // a DDS carries its own mips
                PackEntry& e = idx[stem];
                if (!e.dds.empty()) continue;   // the first of its name
                e.dds = p;
                e.dds_first = e.files.empty() || e.files[0].empty();
                e.orig_w = ow;
                e.orig_h = oh;
                files++;
                continue;
            }
            PackEntry& e = idx[stem];
            if (e.files.size() <= level) e.files.resize(level + 1);
            if (!e.files[level].empty()) continue;   // the first of its name
            e.files[level] = p;
            e.orig_w = ow;
            e.orig_h = oh;
            files++;
        }
    }
    for (auto it = idx.begin(); it != idx.end();)   // a name needs its level 0, or a DDS
        it = it->second.dds.empty() && (it->second.files.empty() || it->second.files[0].empty()) ? idx.erase(it) : std::next(it);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_load || g_index_state != kScanning) return;   // turned off while the folder was read
        g_index = std::move(idx);
        g_index_state = kIndexed;
        g_index_id = id;
        if (g_prefetch) {
            for (auto& [k, e] : g_index) {
                e.state = PackEntry::kLoading;
                g_jobs.push_back({Job::kLoad, nullptr, k});
            }
            start_workers_locked();
            g_cv.notify_all();
        }
        fprintf(stderr, "[texpack] %zu custom textures (%zu files) in textures/load/%s%s\n", g_index.size(), files,
                id.c_str(), g_prefetch ? ", prefetching" : "");
    }
    g_gen++;   // what is cached was looked up in no index, or the last one
}

// A level half the size of `src`, each texel the mean of the 2x2 under it.
std::vector<uint32_t> half_level(const std::vector<uint32_t>& src, uint32_t w, uint32_t h, uint32_t& nw, uint32_t& nh) {
    nw = w > 1 ? w / 2 : 1;
    nh = h > 1 ? h / 2 : 1;
    std::vector<uint32_t> out((size_t)nw * nh);
    for (uint32_t y = 0; y < nh; y++)
        for (uint32_t x = 0; x < nw; x++) {
            const uint32_t x0 = std::min(x * 2, w - 1), x1 = std::min(x * 2 + 1, w - 1);
            const uint32_t y0 = std::min(y * 2, h - 1), y1 = std::min(y * 2 + 1, h - 1);
            const uint32_t c[4] = {src[(size_t)y0 * w + x0], src[(size_t)y0 * w + x1], src[(size_t)y1 * w + x0],
                                   src[(size_t)y1 * w + x1]};
            uint32_t v = 0;
            for (int s = 0; s < 32; s += 8) {
                const uint32_t sum = ((c[0] >> s) & 255) + ((c[1] >> s) & 255) + ((c[2] >> s) & 255) + ((c[3] >> s) & 255);
                v |= ((sum + 2) / 4) << s;
            }
            out[(size_t)y * nw + x] = v;
        }
    return out;
}

// The levels of a DDS. Its own block levels go to the GL as they are where it samples
// the format and the file has a mip chain; otherwise each level is decoded here, and a
// file of one level has the rest of its chain made from it, as a PNG's would be.
void load_dds(const DdsImage& d, CustomTex& img) {
    img.width = d.width;
    img.height = d.height;
    const uint32_t gl = d.format == kDdsBC1 ? kGlBC1 : d.format == kDdsBC2 ? kGlBC2 : d.format == kDdsBC3 ? kGlBC3
                      : d.format == kDdsBC7 ? kGlBC7 : 0;
    const bool gl_has = (gl && gl != kGlBC7 && g_s3tc) || (gl == kGlBC7 && g_bptc);
    if (gl_has && d.levels.size() > 1) {
        img.gl_format = gl;
        img.dds_format = d.format;
        img.blocks = d.levels;
        return;
    }
    uint32_t w = d.width, h = d.height;
    for (const auto& lv : d.levels) {
        std::vector<uint32_t> px((size_t)w * h);
        bc_decode_level(d.format, lv.data(), w, h, (uint8_t*)px.data());
        img.levels.push_back(std::move(px));
        w = std::max(1u, w / 2);
        h = std::max(1u, h / 2);
    }
    if (d.levels.size() == 1) {
        w = d.width;
        h = d.height;
        while (w > 1 || h > 1) {
            uint32_t nw, nh;
            img.levels.push_back(half_level(img.levels.back(), w, h, nw, nh));
            w = nw;
            h = nh;
        }
    }
}

// A name's PNG and its _mipN files.
bool load_png(const std::vector<fs::path>& files, CustomTex& img, std::string& err) {
    std::vector<uint8_t> px;
    uint32_t w = 0, h = 0;
    if (!png_read_rgba(files[0], px, w, h, err)) return false;
    img.width = w;
    img.height = h;
    std::vector<uint32_t> lv((size_t)w * h);
    memcpy(lv.data(), px.data(), lv.size() * 4);
    img.levels.push_back(std::move(lv));
    // The pack's own mips where it has them, each half the last; made from the level
    // above from the first it lacks (or has at another size) down to 1x1.
    bool from_files = true;
    while (w > 1 || h > 1) {
        const size_t l = img.levels.size();
        uint32_t nw, nh;
        if (from_files && l < files.size() && !files[l].empty()) {
            std::string merr;
            uint32_t fw = 0, fh = 0;
            if (png_read_rgba(files[l], px, fw, fh, merr) && fw == std::max(1u, w / 2) && fh == std::max(1u, h / 2)) {
                std::vector<uint32_t> m((size_t)fw * fh);
                memcpy(m.data(), px.data(), m.size() * 4);
                img.levels.push_back(std::move(m));
                w = fw;
                h = fh;
                continue;
            }
            fprintf(stderr, "[texpack] %s: %s; its mips are made from the level above instead\n",
                    files[l].filename().string().c_str(), merr.empty() ? "not half the size of the level above" : merr.c_str());
        }
        from_files = false;
        img.levels.push_back(half_level(img.levels.back(), w, h, nw, nh));
        w = nw;
        h = nh;
    }
    return true;
}

void do_load(const std::string& key) {
    std::vector<fs::path> files;
    fs::path dds;
    uint32_t ow = 1;
    bool dds_first = false;   // the DDS is tried first, the PNG first otherwise (do_scan)
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_index.find(key);
        if (it == g_index.end()) return;
        files = it->second.files;
        dds = it->second.dds;
        dds_first = it->second.dds_first;
        ow = it->second.orig_w;
    }
    auto img = std::make_shared<CustomTex>();
    const bool have_png = !files.empty() && !files[0].empty();
    bool ok = false;
    if (have_png && !dds_first) {
        std::string err;
        ok = load_png(files, *img, err);
        if (!ok)
            fprintf(stderr, "[texpack] %s: %s; %s\n", files[0].filename().string().c_str(), err.c_str(),
                    dds.empty() ? "the game's own texture stays" : "its DDS is used instead");
    }
    if (!ok && !dds.empty()) {
        std::string err;
        DdsImage d;
        if (dds_read(dds, d, err)) {
            *img = CustomTex();
            load_dds(d, *img);
            ok = true;
        } else {
            fprintf(stderr, "[texpack] %s: %s; %s\n", dds.filename().string().c_str(), err.c_str(),
                    have_png && dds_first ? "its PNG is used instead" : "the game's own texture stays");
        }
    }
    if (!ok && have_png && dds_first) {
        std::string err;
        *img = CustomTex();
        ok = load_png(files, *img, err);
        if (!ok)
            fprintf(stderr, "[texpack] %s: %s; the game's own texture stays\n", files[0].filename().string().c_str(), err.c_str());
    }
    if (ok) img->lod_shift = std::log2((float)img->width / (float)ow);
    const size_t bytes = custom_bytes(*img);
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_index.find(key);
    if (it == g_index.end()) return;   // the index was read again meanwhile
    PackEntry& e = it->second;
    if (ok) {
        e.state = PackEntry::kReady;
        e.img = img;
        g_loaded++;
        g_loaded_bytes += bytes;
        for (auto [id, levels] : e.waiters) g_ready.push_back({id, levels, img});
    } else {
        e.state = PackEntry::kFailed;
        g_failed++;
    }
    e.waiters.clear();
    // Each time the readers catch up with what there is to read: how many of the pack's
    // textures the game has drawn (or prefetch has read), all told.
    static uint32_t read_total = 0;
    read_total++;
    if (std::none_of(g_jobs.begin(), g_jobs.end(), [](const Job& j) { return j.kind == Job::kLoad; }))
        fprintf(stderr, "[texpack] %u custom textures read so far (%u unreadable), %zu MB held\n", read_total, g_failed,
                g_loaded_bytes >> 20);
}

void worker_main() {
    for (;;) {
        Job j;
        {
            std::unique_lock<std::mutex> lk(g_mu);
            g_cv.wait(lk, [] { return !g_jobs.empty(); });
            j = std::move(g_jobs.front());
            g_jobs.pop_front();
        }
        switch (j.kind) {
        case Job::kDump: do_dump(j); break;
        case Job::kLoad: do_load(j.name); break;
        case Job::kScan: do_scan(j.name); break;
        }
        if (j.kind == Job::kDump) {
            std::lock_guard<std::mutex> lk(g_mu);
            g_pending_dumps--;
            // Each time the writers catch up with what there is to dump.
            if (!g_pending_dumps && g_dumped_textures != g_dumped_reported) {
                g_dumped_reported = g_dumped_textures;
                fprintf(stderr, "[texpack] dumped %u textures (%u files) so far, %.0f ms of writing\n", g_dumped_textures,
                        g_dumped_files, g_dump_ms);
            }
            g_done_cv.notify_all();
        }
    }
}

}  // namespace

// ---------------------------------------------------------------------------
// Interface
// ---------------------------------------------------------------------------
void texpack_set(bool dump, bool load, bool prefetch) {
    const bool was_dump = g_dump.exchange(dump), was_load = g_load.exchange(load);
    const bool was_prefetch = g_prefetch.exchange(prefetch);
    std::lock_guard<std::mutex> lk(g_mu);
    if (load != was_load && !load) {
        // Off: the pack is forgotten, and read again when it comes back on, so that a pack
        // changed on disk meanwhile is seen.
        g_index.clear();
        g_index_state = kNoIndex;
        for (auto it = g_jobs.begin(); it != g_jobs.end();)
            it = it->kind == Job::kLoad ? g_jobs.erase(it) : std::next(it);
        g_ready.clear();
    }
    if (prefetch && !was_prefetch && load && g_index_state == kIndexed) {
        for (auto& [k, e] : g_index)
            if (e.state == PackEntry::kIdle) {
                e.state = PackEntry::kLoading;
                g_jobs.push_back({Job::kLoad, nullptr, k});
            }
        start_workers_locked();
        g_cv.notify_all();
    }
    if (load != was_load || (dump && !was_dump)) g_gen++;
}
void texpack_set_compressed_formats(bool s3tc, bool bptc) {
    g_s3tc = s3tc;
    g_bptc = bptc;
}
bool texpack_dump_on() { return g_dump.load(std::memory_order_relaxed); }
bool texpack_load_on() { return g_load.load(std::memory_order_relaxed); }
bool texpack_active() { return texpack_dump_on() || texpack_load_on(); }
uint32_t texpack_generation() { return g_gen.load(std::memory_order_relaxed); }

void texpack_new_texture(const TexPackName& n, const std::shared_ptr<TexData>& td) {
    const char* id = disc_id();
    if (!id[0]) return;
    if (texpack_dump_on()) {
        if (g_dump_id != id) {
            g_dump_id = id;
            g_dumped_names.clear();
        }
        std::string name = n.str();
        if (g_dumped_names.insert(name).second) push_job({Job::kDump, td, std::move(name)});
    }
    if (!texpack_load_on()) return;
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_index_state == kNoIndex || (g_index_state == kIndexed && g_index_id != id)) {
        g_index_state = kScanning;
        g_jobs.push_front({Job::kScan, nullptr, id});
        start_workers_locked();
        g_cv.notify_one();
        return;
    }
    if (g_index_state != kIndexed || g_index.empty()) return;
    // The exact name, then the palette as a wildcard ($), as Dolphin looks them up; then the
    // same two with the mip flag the other way, since whether `_m` is set goes by the sampler
    // the texture was first drawn with, which a game need not keep.
    std::string key;
    auto it = g_index.end();
    for (int k = 0; k < 4 && it == g_index.end(); k++) {
        const bool wild = k & 1, flip = k >> 1;
        if (wild && !n.has_tlut) continue;
        it = g_index.find(n.str(wild, flip));
    }
    if (it == g_index.end()) return;
    PackEntry& e = it->second;
    e.last_use = g_frame_counter;
    switch (e.state) {
    case PackEntry::kReady:
        td->custom = e.img;
        break;
    case PackEntry::kFailed:
        break;
    case PackEntry::kIdle:
        e.state = PackEntry::kLoading;
        g_jobs.push_front({Job::kLoad, nullptr, it->first});
        start_workers_locked();
        g_cv.notify_one();
        [[fallthrough]];
    case PackEntry::kLoading:
        e.waiters.push_back({td->id, (uint32_t)td->levels.size()});
        break;
    }
}

// GCN_TEXPACK_AT=<frame>:<dump><load><prefetch>,...: the options set as the menu would, at
// those frames of the front end (each digit 0 or 1), to test a change from a replay.
void texpack_tick(uint32_t frame) {
    struct At {
        uint32_t frame;
        bool d, l, p;
    };
    static std::vector<At> ats = [] {
        std::vector<At> v;
        const char* e = getenv("GCN_TEXPACK_AT");
        while (e && *e) {
            unsigned f;
            char b[4] = {};
            if (sscanf(e, "%u:%3[01]", &f, b) == 2 && strlen(b) == 3) v.push_back({f, b[0] == '1', b[1] == '1', b[2] == '1'});
            e = strchr(e, ',');
            if (e) e++;
        }
        return v;
    }();
    for (auto it = ats.begin(); it != ats.end();)
        if (frame >= it->frame) {
            fprintf(stderr, "[texpack] f%u: dump %d, load %d, prefetch %d (GCN_TEXPACK_AT)\n", frame, it->d, it->l, it->p);
            texpack_set(it->d, it->l, it->p);
            it = ats.erase(it);
        } else {
            ++it;
        }
}

void texpack_trim(uint32_t frame) {
    if (g_prefetch) return;
    static constexpr uint32_t kIdleFrames = 60 * 120;   // about two minutes
    std::lock_guard<std::mutex> lk(g_mu);
    for (auto& [k, e] : g_index)
        if (e.state == PackEntry::kReady && frame - e.last_use > kIdleFrames) {
            const size_t bytes = custom_bytes(*e.img);
            g_loaded_bytes -= std::min(bytes, g_loaded_bytes);
            g_loaded--;
            e.img.reset();
            e.state = PackEntry::kIdle;
        }
}

void texpack_take_ready(std::vector<TexReady>& out) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_ready.empty()) return;
    out.insert(out.end(), g_ready.begin(), g_ready.end());
    g_ready.clear();
}

void texpack_finish(int ms) {
    std::unique_lock<std::mutex> lk(g_mu);
    g_done_cv.wait_for(lk, std::chrono::milliseconds(ms), [] { return g_pending_dumps == 0; });
    if (g_dumped_textures)
        fprintf(stderr, "[texpack] dumped %u textures (%u files) into textures/dump/%s\n", g_dumped_textures,
                g_dumped_files, disc_id());
}

std::string texpack_status() {
    std::lock_guard<std::mutex> lk(g_mu);
    char buf[256];
    int n = 0;
    if (g_dump) n += snprintf(buf + n, sizeof(buf) - n, "Dumped this session: %u textures (%u files)%s.\n",
                              g_dumped_textures, g_dumped_files, g_pending_dumps ? ", writing" : "");
    if (g_load) {
        if (g_index_state == kIndexed)
            n += snprintf(buf + n, sizeof(buf) - n, "Custom textures found: %zu; loaded: %u (%zu MB)%s.\n", g_index.size(),
                          g_loaded, g_loaded_bytes >> 20, g_failed ? (", " + std::to_string(g_failed) + " unreadable").c_str() : "");
        else
            n += snprintf(buf + n, sizeof(buf) - n, "%s\n", g_index_state == kScanning ? "Reading the texture folder..." : "Custom textures: not read yet.");
    }
    return std::string(buf, (size_t)std::max(0, std::min(n, (int)sizeof(buf) - 1)));
}

}  // namespace gx
