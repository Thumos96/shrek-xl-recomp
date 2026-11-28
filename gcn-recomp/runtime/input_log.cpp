// Input logging and replay. See input_log.h.
#include "input_log.h"
#include "runtime.h"
#include "platform.h"
#include "game_options.h"
#include <cstdio>
#include <filesystem>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <vector>

uint32_t gx_frames_submitted();

namespace {

struct Entry {
    uint32_t key;  // poll sequence number (v2) or presented frame (v1)
    uint8_t chan;
    PadState s;
};

uint32_t g_poll_seq;  // pad polls so far, all channels

// ---- recording ----
FILE* g_out;
PadState g_last[4];
bool g_have_last[4];
std::mutex g_mutex;
// The directory and card the log was started with, for the one a restart starts
// (input_log_restart); empty while nothing has been logged.
std::string g_log_dir, g_log_card;
// A log started at a restart: the clock there (# restart), which its replay starts at.
bool g_replay_has_point;
uint64_t g_replay_point_count, g_replay_point_ticks;

bool copy_file(const std::string& from, const std::string& to) {
    FILE* in = fopen(from.c_str(), "rb");
    if (!in) return false;
    FILE* out = fopen(to.c_str(), "wb");
    if (!out) { fclose(in); return false; }
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) fwrite(buf, 1, n, out);
    fclose(in);
    fclose(out);
    return true;
}

bool same(const PadState& a, const PadState& b) {
    return a.connected == b.connected && a.buttons == b.buttons && a.stick_x == b.stick_x &&
           a.stick_y == b.stick_y && a.cstick_x == b.cstick_x && a.cstick_y == b.cstick_y &&
           a.trig_l == b.trig_l && a.trig_r == b.trig_r;
}

// ---- replay ----
std::vector<Entry> g_replay;     // sorted by key, as logged
size_t g_replay_pos;             // first entry not yet applied
PadState g_replay_state[4];
bool g_replay_loaded;
std::string g_replay_dir;        // the log being replayed (input_replay_chain)
bool g_replay_by_frame;          // a v1 log
uint32_t g_replay_last_key;      // the last change, or the end marker when the log has one

uint32_t replay_key() { return g_replay_by_frame ? gx_frames_submitted() : g_poll_seq; }

// The clock's jumps, in the order recorded (see input_log_jump). Only the guest thread
// takes them, but clock_update_limit asks for the next one from any thread that
// schedules an event, so the next count is kept in an atomic.
// A jump and a pose record also carry the polls of the pad lines either side of them in the
// log (lo, hi): the log is written as things happen, so the recording made that jump, or
// that read, between those two polls. A replay that makes it outside them has parted from
// its recording -- the guest executed something else -- and says so (parted, below).
struct Jump { uint64_t at, edges; uint32_t lo, hi; };
std::vector<Jump> g_jumps;
size_t g_jump_pos;
std::atomic<uint64_t> g_next_jump_at{UINT64_MAX};

// ---- poses (input_pose) ----
// A kind's reads are counted from 1; a record is the state from that read on. The same
// channel serves recording and replay, since every read is counted whichever it is.
struct PoseRecord { uint32_t read; bool valid; std::vector<float> v; uint32_t lo, hi; };
struct PoseChannel {
    std::string kind;
    uint32_t reads = 0;                // reads made so far, this run
    std::vector<PoseRecord> replay;    // the log's records, in order
    size_t pos = 0;                    // first replay record not yet applied
    bool have = false;                 // a state is in force (replayed or recorded)
    bool valid = false;
    std::vector<float> v;              // the state in force
};
std::vector<PoseChannel> g_poses;

// ---- logged options (input_option_*) ----
struct OptionRecord { uint32_t poll; std::string key; bool value; };
std::vector<OptionRecord> g_opt_replay;   // the log's, in order
size_t g_opt_pos;                         // first not yet applied
std::vector<std::pair<std::string, bool>> g_opt_pending;   // asked for, for the next poll
std::vector<std::pair<std::string, bool>> g_opt_state;     // in force, for a restart's new log

// ---- logged settings (input_setting) ----
struct SettingRecord { uint32_t poll; std::string key; double value; };
std::vector<SettingRecord> g_set_replay;  // the log's, in order
size_t g_set_pos;                         // first not yet applied
std::vector<std::pair<std::string, double>> g_set_state;   // in force, for a new log's start

void setting_record(const std::string& key, double v) {
    bool found = false;
    for (auto& s : g_set_state)
        if (s.first == key) { s.second = v; found = true; }
    if (!found) g_set_state.emplace_back(key, v);
    if (g_out) {
        fprintf(g_out, "setting %u %s %.17g\n", g_poll_seq, key.c_str(), v);
        fflush(g_out);
    }
}
// A replayed setting put in force: through its setter, which asks input_setting for the value.
void setting_apply(const std::string& key, double v) {
    if (key == "vi_scale") vi_set_rate_scale(v);
    else if (key == "rush") vi_set_rush(v != 0);
    else if (key == "cpu_scale") clock_set_cpu_scale(v);
}
// Whether the environment sets this setting for the run, which a replay leaves to it.
bool setting_overridden(const std::string& key) {
    if (key == "vi_scale") return getenv("GCN_VI_SCALE") || getenv("GCN_VI_SCALE_AT");
    if (key == "rush") return getenv("GCN_VI_RUSH") || getenv("GCN_VI_RUSH_AT");
    if (key == "cpu_scale") return getenv("GCN_CPU_SCALE") != nullptr;
    return false;
}
// The value the replay has in force for `key` now: its last record at or before the poll.
bool setting_replayed(const std::string& key, double& v) {
    bool have = false;
    for (size_t i = 0; i < g_set_pos && i < g_set_replay.size(); i++)
        if (g_set_replay[i].key == key) { v = g_set_replay[i].value; have = true; }
    return have;
}

void option_record(const std::string& key, bool v) {
    bool found = false;
    for (auto& s : g_opt_state)
        if (s.first == key) { s.second = v; found = true; }
    if (!found) g_opt_state.emplace_back(key, v);
    if (g_out) {
        fprintf(g_out, "option %u %s %d\n", g_poll_seq, key.c_str(), v ? 1 : 0);
        fflush(g_out);
    }
}

void option_apply(const std::string& key, bool v) {
    if (menu::Toggle* t = menu::find_toggle(key.c_str()))
        if (t->apply) t->apply(v);
    option_record(key, v);
}

// The first time the replay makes a jump or a pose read outside the polls the recording
// made it between: where the replay parted from its recording. Said once; the replay goes on.
void parted(const char* what, uint32_t lo, uint32_t hi) {
    static bool said;
    if (said || g_replay_by_frame) return;
    if (g_poll_seq >= lo && g_poll_seq <= hi) return;
    said = true;
    fprintf(stderr, "[input] the replay has parted from its recording: %s at poll %u (frame %u), recorded between polls %u and %u\n",
            what, g_poll_seq, gx_frames_submitted(), lo, hi);
}

PoseChannel& pose_channel(const char* kind) {
    for (auto& c : g_poses) if (c.kind == kind) return c;
    g_poses.emplace_back();
    g_poses.back().kind = kind;
    return g_poses.back();
}

void record(int chan, const PadState& s) {
    if (!g_out) return;
    if (g_have_last[chan] && same(g_last[chan], s)) return;
    g_last[chan] = s;
    g_have_last[chan] = true;
    fprintf(g_out, "%u %u %d %d %04X %02X %02X %02X %02X %02X %02X\n", g_poll_seq, gx_frames_submitted(), chan,
            s.connected ? 1 : 0, s.buttons, s.stick_x, s.stick_y, s.cstick_x, s.cstick_y, s.trig_l, s.trig_r);
    // Flushed per line: the point of the log is to survive whatever happens next.
    fflush(g_out);
}

// Save input logs (input_log_configure). On unless a frontend says otherwise.
std::atomic<bool> g_enabled{true};
bool g_configured;
std::string g_parent, g_default_card;

}  // namespace

void input_log_configure(bool enabled, const std::string& parent, const std::string& memcard_path) {
    g_enabled = enabled;
    g_configured = true;
    g_parent = parent;
    g_default_card = memcard_path;
}

void input_log_set_enabled(bool enabled) {
    if (g_enabled.exchange(enabled) == enabled) return;
    if (enabled) {
        fprintf(stderr, "[input] input logs on: the next launch or restart starts one\n");
        return;
    }
    std::lock_guard<std::mutex> lk(g_mutex);
    if (!g_out) return;
    fprintf(g_out, "# end %u %u\n", g_poll_seq, gx_frames_submitted());
    fclose(g_out);
    g_out = nullptr;
    fprintf(stderr, "[input] input logs off: the log ends here, at poll %u\n", g_poll_seq);
}

bool input_log_enabled() { return g_enabled; }

bool input_log_start(const std::string& dir, const std::string& memcard_path) {
    plat_make_dirs(dir);
    g_log_dir = dir;
    g_log_card = memcard_path;
    const std::string path = dir + "/inputs.txt";
    g_out = fopen(path.c_str(), "wb");
    if (!g_out) {
        fprintf(stderr, "[input] cannot write %s; not logging input\n", path.c_str());
        return false;
    }
    char stamp[64] = "";
    time_t now = time(nullptr);
    strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H:%M:%S", localtime(&now));
    rtc_set_base(now);
    fprintf(g_out, "# gcn-recomp input log v4\n# game %s  started %s\n# epoch %lld\n", GCN_DISC_ID, stamp, (long long)now);
    fprintf(g_out, "# poll frame chan connected buttons stick_x stick_y cstick_x cstick_y trig_l trig_r\n");
    fprintf(g_out, "# (hex; each line is that channel's state from that pad poll on)\n");
    fprintf(g_out, "# jump <back-edge count> <edges>: the clock caught up with the host there (decimal)\n");
    fprintf(g_out, "# pose <kind> <read> <valid> <values...>: what the game's Nth read of that pose saw, from there on\n");
    fprintf(g_out, "# option <poll> <key> <0|1>: a switch that changes the game, in force from that pad poll on\n");
    fprintf(g_out, "# setting <poll> <key> <value>: the refresh rate (vi_scale), late frames at once (rush) or the CPU speed (cpu_scale) from that pad poll on\n");
    for (const auto& s : g_set_state) fprintf(g_out, "setting 0 %s %.17g\n", s.first.c_str(), s.second);
    fflush(g_out);
    exi_card_sync();   // the card on disk as the run has it
    if (plat_readable(memcard_path.c_str())) {
        if (!copy_file(memcard_path, dir + "/memcard_a.raw"))
            fprintf(stderr, "[input] could not snapshot %s into the log\n", memcard_path.c_str());
    }
    fprintf(stderr, "[input] logging to %s\n", path.c_str());
    return true;
}


void input_log_end() {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (!g_out) return;
    fprintf(g_out, "# end %u %u\n", g_poll_seq, gx_frames_submitted());
    // Closed: a restart in this process carries on without a log (a replay starts from a
    // cold boot, which the restarted game is not).
    fclose(g_out);
    g_out = nullptr;
}

std::string input_log_restart() {
    if (!g_enabled || (g_log_dir.empty() && !g_configured)) return std::string();
    // Beside the last one, named by the time as a new run's is; where the run started none
    // (Save input logs turned on since), in the frontend's folder for them.
    const size_t slash = g_log_dir.find_last_of("/\\");
    const std::string parent = g_log_dir.empty() ? g_parent
                               : slash == std::string::npos ? std::string(".") : g_log_dir.substr(0, slash);
    if (g_log_dir.empty()) g_log_card = g_default_card;
    char stamp[64];
    time_t now = time(nullptr);
    strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", localtime(&now));
    std::string dir = parent + "/" + stamp;
    for (int k = 2; plat_readable((dir + "/inputs.txt").c_str()); k++) dir = parent + "/" + stamp + "-" + std::to_string(k);
    if (!input_log_start(dir, g_log_card)) return std::string();
    std::lock_guard<std::mutex> lk(g_mutex);
    // Counted from here, as a process replaying it from the restart's RAM counts them.
    g_poll_seq = 0;
    for (bool& h : g_have_last) h = false;
    for (auto& c : g_poses) { c.reads = 0; c.have = false; }
    uint64_t count, ticks;
    clock_get_point(count, ticks);
    // The frame count runs on through the restart too, where a replay's starts at zero: it is
    // given for lining the two up (frame N of the replay is frame N + this of the run).
    fprintf(g_out, "# restart %llu %llu: started at a restart in the process, at frame %u; replay it from its restart_ram.bin\n",
            (unsigned long long)count, (unsigned long long)ticks, gx_frames_submitted());
    // The logged options as they stand, which the new log's replay starts with.
    const auto state = g_opt_state;
    for (const auto& s : state) option_record(s.first, s.second);
    fflush(g_out);
    return dir;
}

void input_log_mark() {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (!g_out) return;
    fprintf(g_out, "# mark %u %u\n", g_poll_seq, gx_frames_submitted());
    fflush(g_out);
    fprintf(stderr, "[input] mark at poll %u, frame %u\n", g_poll_seq, gx_frames_submitted());
}

bool input_replay_restart_point(uint64_t& count, uint64_t& ticks) {
    count = g_replay_point_count;
    ticks = g_replay_point_ticks;
    return g_replay_has_point;
}

// The log in `dir` read into the replay's tables, replacing what they held; its card snapshot
// copied for the run when `card` (a chained log goes on with the card the run has).
static bool replay_read(const std::string& dir, bool card, std::string& memcard_out) {
    const std::string path = dir + "/inputs.txt";
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) {
        fprintf(stderr, "[input] no %s to replay\n", path.c_str());
        return false;
    }
    g_replay.clear();
    g_replay_pos = 0;
    g_jumps.clear();
    g_jump_pos = 0;
    g_opt_replay.clear();
    g_opt_pos = 0;
    g_set_replay.clear();
    g_set_pos = 0;
    for (auto& c : g_poses) { c.replay.clear(); c.pos = 0; }
    g_replay_has_point = false;
    // A line of the eyes' poses holds 22 floats, over 300 characters. With room for 256 those
    // lines were cut, every record failed input_pose's size check, and a replay gave the game
    // the live head instead of the recorded one. A line too long for this is refused outright.
    char line[2048];
    int version = 1;
    uint32_t end_key = 0;
    // The poll of the last pad line read, and the jumps and pose records since it, which
    // take the next pad line's poll as the end of their bracket (Jump).
    uint32_t last_key = 0;
    std::vector<size_t> open_jumps;
    std::vector<std::pair<std::string, size_t>> open_poses;
    while (fgets(line, sizeof(line), f)) {
        if (!strchr(line, '\n') && !feof(f)) {
            fprintf(stderr, "[input] a line of %s is longer than %zu characters; not replaying it\n", path.c_str(),
                    sizeof(line) - 2);
            fclose(f);
            return false;
        }
        if (line[0] == '#') {
            long long epoch;
            unsigned end_poll, end_frame;
            if (sscanf(line, "# gcn-recomp input log v%d", &version) == 1) continue;
            if (sscanf(line, "# epoch %lld", &epoch) == 1) rtc_set_base((time_t)epoch);
            unsigned long long pc, pt;
            if (sscanf(line, "# restart %llu %llu", &pc, &pt) == 2) {
                g_replay_has_point = true;
                g_replay_point_count = pc;
                g_replay_point_ticks = pt;
            }
            if (sscanf(line, "# end %u %u", &end_poll, &end_frame) == 2) end_key = version >= 2 ? end_poll : end_frame;
            continue;
        }
        if (line[0] == '\n') continue;
        unsigned long long jat, jedges;
        if (sscanf(line, "jump %llu %llu", &jat, &jedges) == 2) {
            g_jumps.push_back(Jump{(uint64_t)jat, (uint64_t)jedges, last_key, UINT32_MAX});
            open_jumps.push_back(g_jumps.size() - 1);
            continue;
        }
        unsigned opoll;
        char okey[64];
        int oval;
        if (sscanf(line, "option %u %63s %d", &opoll, okey, &oval) == 3) {
            // A switch since renamed or turned round (menu::add_toggle_alias) replays as the
            // switch it is now, with the value that does what the recording's did.
            std::string k = okey;
            bool v = oval != 0;
            menu::resolve_toggle_alias(k, v);
            g_opt_replay.push_back(OptionRecord{opoll, k, v});
            continue;
        }
        unsigned spoll;
        char skey[64];
        double sval;
        if (sscanf(line, "setting %u %63s %lf", &spoll, skey, &sval) == 3) {
            g_set_replay.push_back(SettingRecord{spoll, skey, sval});
            continue;
        }
        char kind[32];
        unsigned read, valid;
        int used = 0;
        if (sscanf(line, "pose %31s %u %u%n", kind, &read, &valid, &used) == 3) {
            PoseRecord r;
            r.read = read;
            r.valid = valid != 0;
            r.lo = last_key;
            r.hi = UINT32_MAX;
            for (const char* p = line + used; r.valid;) {
                char* end;
                const float f = strtof(p, &end);
                if (end == p) break;
                r.v.push_back(f);
                p = end;
            }
            PoseChannel& ch = pose_channel(kind);
            ch.replay.push_back(r);
            open_poses.emplace_back(ch.kind, ch.replay.size() - 1);
            continue;
        }
        unsigned key, frame, chan, conn, buttons, sx, sy, cx, cy, l, r;
        if (version >= 2) {
            if (sscanf(line, "%u %u %u %u %x %x %x %x %x %x %x", &key, &frame, &chan, &conn, &buttons, &sx, &sy, &cx, &cy, &l, &r) != 11) continue;
        } else {
            if (sscanf(line, "%u %u %u %x %x %x %x %x %x %x", &key, &chan, &conn, &buttons, &sx, &sy, &cx, &cy, &l, &r) != 10) continue;
        }
        if (chan > 3) continue;
        Entry e;
        e.key = key;
        e.chan = (uint8_t)chan;
        e.s.connected = conn != 0;
        e.s.buttons = (uint16_t)buttons;
        e.s.stick_x = (uint8_t)sx; e.s.stick_y = (uint8_t)sy;
        e.s.cstick_x = (uint8_t)cx; e.s.cstick_y = (uint8_t)cy;
        e.s.trig_l = (uint8_t)l; e.s.trig_r = (uint8_t)r;
        g_replay.push_back(e);
        last_key = key;
        for (size_t j : open_jumps) g_jumps[j].hi = key;
        for (auto& p : open_poses) pose_channel(p.first.c_str()).replay[p.second].hi = key;
        open_jumps.clear();
        open_poses.clear();
    }
    fclose(f);
    if (g_replay.empty()) {
        fprintf(stderr, "[input] %s holds no input\n", path.c_str());
        return false;
    }
    g_replay_last_key = std::max(g_replay.back().key, end_key);
    g_replay_by_frame = version < 2;
    std::stable_sort(g_jumps.begin(), g_jumps.end(), [](const Jump& a, const Jump& b) { return a.at < b.at; });
    g_next_jump_at = g_jumps.empty() ? UINT64_MAX : g_jumps[0].at;
    for (auto& s : g_replay_state) { s = PadState(); s.connected = true; }
    g_replay_loaded = true;
    g_replay_dir = dir;
    memcard_out.clear();
    const std::string snap = dir + "/memcard_a.raw";
    if (card && plat_readable(snap.c_str())) {
        memcard_out = dir + "/memcard_replay.raw";
        if (!copy_file(snap, memcard_out)) {
            fprintf(stderr, "[input] could not copy the card snapshot; replaying with the live card\n");
            memcard_out.clear();
        }
    }
    size_t poses = 0;
    for (const auto& c : g_poses) poses += c.replay.size();
    fprintf(stderr, "[input] replaying %zu changes over %u %s, %zu clock jumps and %zu pose changes from %s%s%s\n", g_replay.size(),
            g_replay_last_key, g_replay_by_frame ? "frames" : "polls", g_jumps.size(), poses, path.c_str(),
            memcard_out.empty() ? "" : " (with its card snapshot)",
            g_replay_by_frame ? " (v1 log: keyed by frame, so only approximate)" : "");
    return true;
}

// The replay's settings from its start (poll 0), put in force before the guest runs, or at a
// chained restart; those the environment sets are left to it.
static void replay_settings_start() {
    std::vector<std::pair<std::string, double>> start;
    while (g_set_pos < g_set_replay.size() && g_set_replay[g_set_pos].poll == 0) {
        start.emplace_back(g_set_replay[g_set_pos].key, g_set_replay[g_set_pos].value);
        g_set_pos++;
    }
    for (const auto& kv : start)
        if (!setting_overridden(kv.first)) setting_apply(kv.first, kv.second);
}

bool input_replay_load(const std::string& dir, std::string& memcard_out) {
    if (!replay_read(dir, true, memcard_out)) return false;
    replay_settings_start();
    return true;
}

bool input_replay_chain() {
    if (!g_replay_loaded || g_replay_by_frame || g_replay_dir.empty()) return false;
    uint64_t count, ticks;
    clock_get_point(count, ticks);
    // The logs beside this one, after it by name (they are named by their start time).
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path cur = fs::path(g_replay_dir).lexically_normal();
    const fs::path parent = cur.parent_path().empty() ? fs::path(".") : cur.parent_path();
    const std::string name = cur.filename().string();
    std::vector<fs::path> next;
    for (const auto& e : fs::directory_iterator(parent, ec))
        if (e.is_directory(ec) && e.path().filename().string() > name) next.push_back(e.path());
    std::sort(next.begin(), next.end());
    for (const fs::path& d : next) {
        FILE* f = fopen((d / "inputs.txt").string().c_str(), "rb");
        if (!f) continue;
        char line[256];
        bool match = false;
        for (int i = 0; i < 16 && fgets(line, sizeof(line), f); i++) {
            unsigned long long pc, pt;
            if (sscanf(line, "# restart %llu %llu", &pc, &pt) == 2) {
                match = pc == count && pt == ticks;
                break;
            }
        }
        fclose(f);
        if (!match) continue;
        std::lock_guard<std::mutex> lk(g_mutex);
        std::string card;
        if (!replay_read(d.string(), false, card)) return false;
        // Counted from the restart, as the recording counted them.
        g_poll_seq = 0;
        for (bool& h : g_have_last) h = false;
        for (auto& c : g_poses) { c.reads = 0; c.have = false; }
        fprintf(stderr, "[input] the replay goes on through the restart with %s\n", d.string().c_str());
        g_mutex.unlock();
        replay_settings_start();
        g_mutex.lock();
        return true;
    }
    return false;
}

void input_log_jump(uint64_t at, uint64_t edges) {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (!g_out) return;
    fprintf(g_out, "jump %llu %llu\n", (unsigned long long)at, (unsigned long long)edges);
    fflush(g_out);
}

uint64_t input_replay_next_jump_at() { return g_next_jump_at.load(); }

uint64_t input_replay_take_jump(uint64_t count) {
    if (g_jump_pos >= g_jumps.size() || g_jumps[g_jump_pos].at > count) return 0;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        parted("a clock jump", g_jumps[g_jump_pos].lo, g_jumps[g_jump_pos].hi);
    }
    const uint64_t edges = g_jumps[g_jump_pos++].edges;
    g_next_jump_at = g_jump_pos < g_jumps.size() ? g_jumps[g_jump_pos].at : UINT64_MAX;
    return edges;
}

bool input_replay_active() {
    std::lock_guard<std::mutex> lk(g_mutex);
    return g_replay_loaded && replay_key() <= g_replay_last_key;
}

bool input_pose(const char* kind, bool* valid, float* v, int n) {
    std::lock_guard<std::mutex> lk(g_mutex);
    PoseChannel& ch = pose_channel(kind);
    ch.reads++;
    bool replayed = false;
    if (g_replay_loaded && replay_key() <= g_replay_last_key) {
        while (ch.pos < ch.replay.size() && ch.replay[ch.pos].read <= ch.reads) {
            const PoseRecord& r = ch.replay[ch.pos++];
            if (r.read == ch.reads) parted(ch.kind == "eyes" ? "a read of the eyes" : "a read of a hand", r.lo, r.hi);
            ch.have = true;
            ch.valid = r.valid;
            ch.v = r.v;
        }
        // An invalid record carries no values, and is replayed as invalid: the pose was
        // lost then. Requiring n values of every record once let each such stretch through
        // to the live pose -- a harness's stand-in eyes, valid and level -- and a session
        // whose headset lost tracking now and then parted from its recording at the first
        // loss that the game's hooks acted on.
        if (ch.have && (!ch.valid || (int)ch.v.size() == n)) {
            *valid = ch.valid;
            if (ch.valid)
                for (int i = 0; i < n; i++) v[i] = ch.v[i];
            replayed = true;
        }
    }
    if (g_out) {
        bool changed = !ch.have || ch.valid != *valid || (int)ch.v.size() != n;
        for (int i = 0; !changed && *valid && i < n; i++) changed = ch.v[i] != v[i];
        if (changed) {
            ch.have = true;
            ch.valid = *valid;
            ch.v.assign(v, v + n);
            fprintf(g_out, "pose %s %u %d", kind, ch.reads, *valid ? 1 : 0);
            if (*valid) for (int i = 0; i < n; i++) fprintf(g_out, " %.9g", v[i]);
            fputc('\n', g_out);
            fflush(g_out);
        }
    }
    return replayed;
}

bool input_option_start(const char* key, bool want, bool def) {
    std::lock_guard<std::mutex> lk(g_mutex);
    bool v = want;
    if (g_replay_loaded) {
        // Its record at poll 0, else the default: a log from before the option held it there.
        v = def;
        for (const OptionRecord& r : g_opt_replay)
            if (r.poll == 0 && r.key == key) v = r.value;
    }
    option_record(key, v);
    return v;
}

bool input_option_change(const char* key, bool value) {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (g_replay_loaded && replay_key() <= g_replay_last_key) return false;
    for (auto& p : g_opt_pending)
        if (p.first == key) { p.second = value; return true; }
    g_opt_pending.emplace_back(key, value);
    return true;
}

double input_setting(const char* key, double value) {
    std::lock_guard<std::mutex> lk(g_mutex);
    double v = value;
    if (g_replay_loaded && replay_key() <= g_replay_last_key && !setting_overridden(key) && setting_replayed(key, v)) {
        // the replay's value stands
    } else {
        v = value;
    }
    bool same = false;
    for (const auto& s : g_set_state)
        if (s.first == key && s.second == v) same = true;
    if (!same) setting_record(key, v);
    return v;
}

bool input_option_replayed() {
    std::lock_guard<std::mutex> lk(g_mutex);
    return g_replay_loaded && replay_key() <= g_replay_last_key;
}

bool input_pad_poll(int chan, PadState& s) {
    if (chan < 0 || chan > 3) return false;
    std::lock_guard<std::mutex> lk(g_mutex);
    bool replayed = false;
    // The logged options first, so that a change is in force from the poll it is recorded
    // at: the replay's while it lasts, otherwise those asked for since the last poll.
    if (g_replay_loaded && replay_key() <= g_replay_last_key) {
        g_opt_pending.clear();
        while (g_opt_pos < g_opt_replay.size() && g_opt_replay[g_opt_pos].poll <= g_poll_seq) {
            const OptionRecord& r = g_opt_replay[g_opt_pos++];
            // A start value input_option_start has already set (where there is no menu, as in
            // the benchmark, nothing has, and it is set here).
            bool started = false;
            for (const auto& st : g_opt_state) started |= st.first == r.key;
            if (r.poll > 0 || !started) option_apply(r.key, r.value);
        }
    } else {
        for (const auto& p : g_opt_pending) option_apply(p.first, p.second);
        g_opt_pending.clear();
    }
    if (g_replay_loaded && replay_key() <= g_replay_last_key) {
        while (g_set_pos < g_set_replay.size() && g_set_replay[g_set_pos].poll <= g_poll_seq) {
            const SettingRecord& r = g_set_replay[g_set_pos++];
            if (!setting_overridden(r.key)) {
                g_mutex.unlock();
                setting_apply(r.key, r.value);
                g_mutex.lock();
            }
        }
    }
    if (g_replay_loaded) {
        const uint32_t key = replay_key();
        while (g_replay_pos < g_replay.size() && g_replay[g_replay_pos].key <= key) {
            const Entry& e = g_replay[g_replay_pos++];
            g_replay_state[e.chan] = e.s;
        }
        if (key > g_replay_last_key) {
            static bool said;
            if (!said) {
                said = true;
                fprintf(stderr, "[input] replay finished at poll %u (frame %u); live input from here\n", g_poll_seq, gx_frames_submitted());
            }
        } else {
            s = g_replay_state[chan];
            replayed = true;
        }
    }
    record(chan, s);
    g_poll_seq++;
    return replayed;
}
