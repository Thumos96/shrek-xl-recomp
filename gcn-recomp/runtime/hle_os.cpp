// HLE replacements for a few SDK OS functions (debug output, and the reset).
#include "runtime.h"
#include "input_log.h"
#include "platform.h"
#include <cstdlib>

std::string guest_str(uint32_t addr, size_t max) {
    std::string s;
    if (!addr) return "(null)";
    for (size_t i = 0; i < max; i++) {
        char ch = (char)mem_r8(addr + (uint32_t)i);
        if (!ch) break;
        s.push_back(ch);
    }
    return s;
}

// printf-style formatting with PowerPC EABI varargs: integer args in r[first_gpr..10],
// floating args in f[first_fpr..8], overflow on the stack.
std::string guest_format(CPU* c, uint32_t fmt_addr, int first_gpr, int first_fpr) {
    std::string fmt = guest_str(fmt_addr), out;
    int gi = first_gpr, fi = first_fpr;
    uint32_t stack = c->r[1] + 8;
    auto next_int = [&]() -> uint32_t {
        if (gi <= 10) return c->r[gi++];
        uint32_t v = mem_r32(stack); stack += 4; return v;
    };
    auto next_i64 = [&]() -> uint64_t {
        if (!(gi & 1)) gi++;  // 64-bit args occupy an aligned pair starting at an odd register (r3,r5,r7,r9)
        if (gi <= 9) { uint64_t v = ((uint64_t)c->r[gi] << 32) | c->r[gi + 1]; gi += 2; return v; }
        stack = (stack + 7) & ~7u;
        uint64_t v = ((uint64_t)mem_r32(stack) << 32) | mem_r32(stack + 4); stack += 8; return v;
    };
    auto next_dbl = [&]() -> double {
        if (fi <= 8) return c->f[fi++].d;
        stack = (stack + 7) & ~7u;
        uint64_t u = ((uint64_t)mem_r32(stack) << 32) | mem_r32(stack + 4); stack += 8;
        double d; memcpy(&d, &u, 8); return d;
    };
    for (size_t i = 0; i < fmt.size(); i++) {
        if (fmt[i] != '%') { out.push_back(fmt[i]); continue; }
        size_t j = i + 1;
        std::string spec = "%";
        while (j < fmt.size() && strchr("-+ #0123456789.*", fmt[j])) {
            if (fmt[j] == '*') spec += std::to_string((int32_t)next_int());
            else spec.push_back(fmt[j]);
            j++;
        }
        int lng = 0;
        while (j < fmt.size() && strchr("hlLqjzt", fmt[j])) { if (fmt[j] == 'l' || fmt[j] == 'L' || fmt[j] == 'q') lng++; j++; }
        if (j >= fmt.size()) break;
        char conv = fmt[j];
        char buf[512];
        switch (conv) {
        case 'd': case 'i':
            if (lng >= 2) snprintf(buf, sizeof(buf), (spec + "lld").c_str(), (long long)next_i64());
            else snprintf(buf, sizeof(buf), (spec + "d").c_str(), (int32_t)next_int());
            out += buf; break;
        case 'u': case 'x': case 'X': case 'o':
            if (lng >= 2) snprintf(buf, sizeof(buf), (spec + "ll" + conv).c_str(), (unsigned long long)next_i64());
            else snprintf(buf, sizeof(buf), (spec + conv).c_str(), next_int());
            out += buf; break;
        case 'c': snprintf(buf, sizeof(buf), (spec + "c").c_str(), (int)next_int()); out += buf; break;
        case 'p': snprintf(buf, sizeof(buf), "0x%08x", next_int()); out += buf; break;
        case 's': snprintf(buf, sizeof(buf), (spec + "s").c_str(), guest_str(next_int()).c_str()); out += buf; break;
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G':
            snprintf(buf, sizeof(buf), (spec + conv).c_str(), next_dbl()); out += buf; break;
        case '%': out.push_back('%'); break;
        default: out += spec; out.push_back(conv); break;
        }
        i = j;
    }
    return out;
}

extern "C" void hle_OSReport(CPU* c) {
    std::string s = guest_format(c, c->r[3], 4, 1);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    LOG(LOG_OS, "%s", s.c_str());
}

// Walks the guest's stack, innermost first, into `out`. PowerPC EABI: a frame's first word
// is the back chain to its caller's frame, and a function's return address is saved at
// offset 4 of the frame below it -- which is why each step needs both. The innermost return
// address is still in lr, since the callee's prologue has not run.
static void guest_backtrace(CPU* c, std::string& out, int max_frames) {
    char line[256];
    auto frame = [&](uint32_t pc) {
        uint32_t start = 0;
        const char* name = func_containing(pc, &start);
        snprintf(line, sizeof(line), "    %08X  %s+0x%X\n", pc, name, pc - start);
        out += line;
    };
    frame(c->lr);
    uint32_t sp = c->r[1];
    for (int i = 0; i < max_frames; i++) {
        // Stack grows down, so the back chain must climb; anything else is a wild pointer
        // and following it would walk off into guest RAM printing noise.
        if (sp < 0x80000000u || sp >= 0x81800000u) break;
        uint32_t next = mem_r32(sp);
        if (next <= sp || next >= 0x81800000u) break;
        uint32_t lr = mem_r32(next + 4);
        if (lr < 0x80003000u || lr >= 0x81800000u) break;
        frame(lr);
        sp = next;
    }
}

// The game's own OSPanic: (file, line, format, ...). Its real body prints through the SDK's
// vprintf -- not the OSReport path above, the only one the runtime logs -- and then falls
// into PPCHalt, an infinite loop with interrupts disabled. In a recomp that is faithful and
// useless: the process sits there spinning on the interrupt poll, producing no frames and
// saying nothing, and looks exactly like the port having deadlocked. One such panic cost a
// long session of profiling to identify as the game stopping on purpose.
//
// So the body is replaced by this: say what the game was going to say, with the guest's own
// backtrace, and stop. Stopping rather than spinning is the point -- the game is over either
// way, and a process that dies explaining itself beats one that freezes. fatal() puts the
// first line somewhere the app's own logging cannot lap it (see plat_record_fatal).
extern "C" void hle_OSPanic(CPU* c) {
    // Both of these are arbitrary guest text -- the message usually ends in a newline, and
    // neither pointer is trustworthy on the path that gets here. Flattened, so that the one
    // line fatal() records stays one line and one log entry.
    auto flatten = [](std::string s) {
        for (char& ch : s)
            if (ch == '\n' || ch == '\r' || ch == '\t') ch = ' ';
        while (!s.empty() && s.back() == ' ') s.pop_back();
        return s;
    };
    const std::string file = flatten(guest_str(c->r[3], 256));
    const uint32_t line = c->r[4];
    const std::string msg = flatten(guest_format(c, c->r[5], 6, 1));
    std::string report = "guest panic: " + file + ":" + std::to_string(line) + ": " + msg +
                         "\nguest backtrace (innermost first):\n";
    guest_backtrace(c, report, 16);
    // The heaps too: the panic this was written for is an allocation failing, and the
    // question that follows is whether the heap was exhausted or merely fragmented.
    heap_report(report);
    fprintf(stderr, "%s", report.c_str());
    // And once more where a log ring cannot lap it. On a headset the only reader is adb
    // after the fact, by which time a session's worth of logging has usually pushed the
    // backtrace out; fatal() preserves its one line in the crash record but has nowhere to
    // put sixteen more. Best effort -- a panic that cannot write a file still has to report.
    const std::string path = (g_save_dir ? std::string(g_save_dir) : std::string(".")) + "/panic.txt";
    if (FILE* f = fopen(path.c_str(), "wb")) {
        fwrite(report.data(), 1, report.size(), f);
        fclose(f);
        fprintf(stderr, "panic report written to %s\n", path.c_str());
    }
    fatal("guest panic: %s:%u: %s", file.c_str(), line, msg.c_str());
}

// ---------------------------------------------------------------------------
// OSResetSystem. On the console this runs the SDK's reset callbacks and then either
// reboots the game from the disc (a restart: __OSReboot clears the exception and interrupt
// tables and loads the apploader) or resets the hardware. Neither is emulated, and a game
// left to carry on after its own reboot has begun dies on the next interrupt, through the
// table it has just cleared. So the call ends the run here, and the game starts again,
// in this process (restart_in_process) or in a new one the frontend starts (guest_reset).
// The memory card needs nothing: it is written out at the end of each card command.
static ResetHandler g_reset_handler;
void set_reset_handler(ResetHandler fn) { g_reset_handler = fn; }

// Main RAM across a restart (set_restart_keeps_ram in runtime.h): a file in the save
// directory, written by the run that restarts and consumed by the next one's boot. The
// header names the disc, so another game's leftover is never loaded.
static bool g_restart_keeps_ram = getenv("GCN_RESTART_KEEPS_RAM") && atoi(getenv("GCN_RESTART_KEEPS_RAM"));
void set_restart_keeps_ram(bool on) { g_restart_keeps_ram = on; }
static const char kRestartMagic[8] = {'G', 'C', 'N', 'R', 'A', 'M', '0', '1'};
static std::string restart_ram_path() {
    return (g_save_dir ? std::string(g_save_dir) : std::string(".")) + "/restart_ram.bin";
}

// Set by the SDK's restart path (__OSReboot) before it loads the apploader, and read back
// by OSGetResetCode, which reports 0x80000000 -- "this boot is a restart" -- while it is
// set. The HLE replaces OSResetSystem before that path runs, so it is set here, in the
// RAM the next run starts with; without it a game that checks finds a cold boot.
constexpr uint32_t kSdkRebootFlag = 0x800030E2;

// The rest of what __OSReboot leaves for the next boot. OSSetSaveRegion's range, which it
// copies to 0x812FDFF0 (start) and 0x812FDFEC (end): OSInit clears the whole arena at
// boot except that range, so without it the state a game handed over is wiped before the
// game reads it. Where the SDK keeps the range differs from game to game (two small-data
// variables), so the game says (set_restart_save_region). It also zeroes 0x817FFFF8-FF.
static uint32_t g_save_region_start_var, g_save_region_end_var;
void set_restart_save_region(uint32_t start_var, uint32_t end_var) {
    g_save_region_start_var = start_var;
    g_save_region_end_var = end_var;
}

// What __OSReboot leaves in RAM for the next boot.
static void restart_ram_prepare() {
    mem_w8(kSdkRebootFlag, 1);
    if (g_save_region_start_var) {
        mem_w32(0x812FDFF0, mem_r32(g_save_region_start_var));
        mem_w32(0x812FDFEC, mem_r32(g_save_region_end_var));
    }
    mem_w32(0x817FFFF8, 0);
    mem_w32(0x817FFFFC, 0);
}

// RAM as it is now, with a header naming the disc, to `path`.
static bool restart_ram_write(const std::string& path) {
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) { fprintf(stderr, "[reset] cannot write %s\n", path.c_str()); return false; }
    char hdr[16] = {};
    memcpy(hdr, kRestartMagic, 8);
    memcpy(hdr + 8, GCN_DISC_ID, 6);
    bool ok = fwrite(hdr, 1, sizeof(hdr), f) == sizeof(hdr) && fwrite(g_mem, 1, RAM_SIZE, f) == RAM_SIZE;
    ok = fclose(f) == 0 && ok;
    if (!ok) { remove(path.c_str()); fprintf(stderr, "[reset] writing %s failed\n", path.c_str()); }
    return ok;
}

// The same, written out for the next process.
static void restart_ram_keep() {
    restart_ram_prepare();
    const std::string path = restart_ram_path();
    if (restart_ram_write(path)) fprintf(stderr, "[reset] main RAM kept for the restart (%s)\n", path.c_str());
    else fprintf(stderr, "[reset] the restart starts with empty RAM\n");
}

static std::string g_restart_ram_use;
void restart_ram_use(const std::string& path) { g_restart_ram_use = path; }

void restart_ram_restore() {
    if (!g_restart_keeps_ram) return;
    const bool given = !g_restart_ram_use.empty();
    const std::string path = given ? g_restart_ram_use : restart_ram_path();
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return;
    char hdr[16];
    bool ok = fread(hdr, 1, sizeof(hdr), f) == sizeof(hdr) && !memcmp(hdr, kRestartMagic, 8) && !memcmp(hdr + 8, GCN_DISC_ID, 6);
    if (ok) ok = fread(g_mem, 1, RAM_SIZE, f) == RAM_SIZE;
    fclose(f);
    if (!given) remove(path.c_str());  // one restart's worth: a later cold start begins empty
    if (ok) fprintf(stderr, "[reset] restarted with main RAM as the game left it\n");
    else fprintf(stderr, "[reset] %s is not this game's RAM; ignored\n", path.c_str());
}

// ---------------------------------------------------------------------------
// A restart in this process (set_restart_in_process in runtime.h). The process is the
// console: the window, the GL context, the audio device and the input stay, and what the
// guest can see goes back to how a new process finds it -- every device's registers, the
// pending events, the threads, the MMU, the bound modules, and RAM (cleared, or as the
// game left it with set_restart_keeps_ram) -- before the disc is booted again. Runs on the
// guest thread that called OSResetSystem, which then exits.
static bool g_restart_in_process = [] {
    const char* e = getenv("GCN_RESTART");
    return e && !strcmp(e, "process");
}();
static bool g_restart_mode_forced = getenv("GCN_RESTART") != nullptr;
void set_restart_in_process(bool on) {
    if (!g_restart_mode_forced) g_restart_in_process = on;
}

uint32_t boot_disc();
void fifo_restart(); void cpu_restart(); void pi_restart(); void vi_restart(); void si_restart();
void exi_restart(); void ai_restart(); void dsp_restart(); void di_restart(); void mmu_restart();
void modules_restart(); void rels_restart();
[[noreturn]] void threads_restart(uint32_t entry);

[[noreturn]] static void restart_in_process(uint32_t kind) {
    // The front end first: until it has finished the old run's commands it reads guest RAM.
    fifo_restart();
    if (kind == 0 && g_restart_keeps_ram) {
        restart_ram_prepare();
        // GCN_RESTART_RAM_SAVE=1: also write it to <save dir>/restart_ram_last.bin, which,
        // copied to restart_ram.bin, starts a later run at this restart (a level the game
        // loads this way, say) without playing to it.
        static const bool save = getenv("GCN_RESTART_RAM_SAVE") && atoi(getenv("GCN_RESTART_RAM_SAVE"));
        if (save) {
            const std::string path = (g_save_dir ? std::string(g_save_dir) : std::string(".")) + "/restart_ram_last.bin";
            if (restart_ram_write(path)) fprintf(stderr, "[reset] this restart's RAM written to %s\n", path.c_str());
        }
        // The input log goes on in a new directory from here, with this RAM in it, so that
        // what is played after the restart can be replayed from it (input_log_restart).
        const std::string log = input_log_restart();
        if (!log.empty() && !restart_ram_write(log + "/restart_ram.bin"))
            fprintf(stderr, "[input] the log in %s has no RAM to replay from\n", log.c_str());
    } else {
        memset(g_mem, 0, RAM_SIZE);
    }
    memset(g_aram, 0, ARAM_SIZE);
    memset(g_mem + LC_BASE, 0, LC_SIZE);
    cpu_restart();
    pi_restart();
    vi_restart();
    si_restart();
    exi_restart();
    ai_restart();
    dsp_restart();
    di_restart();
    mmu_restart();
    modules_restart();
    rels_restart();
    const uint32_t entry = boot_disc();
    fprintf(stderr, "[reset] restarting in this process%s\n",
            kind == 0 && g_restart_keeps_ram ? ", with main RAM as the game left it" : "");
    threads_restart(entry);
}

void guest_reset(uint32_t kind, uint32_t code) {
    static const char* const kinds[] = {"restart", "hot reset", "shutdown"};
    fprintf(stderr, "[reset] the game reset the console (%s, code %u)\n", kind < 3 ? kinds[kind] : "unknown", code);
    exi_card_sync();
    input_log_end();
    // A replay ends at the reset (it was recorded from a cold boot, and so was everything
    // after), unless the session's next log began at this restart: then it goes on with that.
    const bool chained = g_restart_in_process && kind == 0 && g_restart_keeps_ram && input_replay_chain();
    const bool replay = input_replay_active() && !chained;
    if (g_restart_in_process && kind != 2 && !replay) restart_in_process(kind);
    if (kind == 0 && g_restart_keeps_ram && g_reset_handler && !replay) restart_ram_keep();
    fflush(nullptr);
    if (g_reset_handler && kind != 2) g_reset_handler(kind, code);
    plat_exit_now(0);
}

extern "C" void hle_OSResetSystem(CPU* c) { guest_reset(c->r[3], c->r[4]); }
