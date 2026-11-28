// A sampling profiler of the host code, for devices where perf will not run: a Quest's
// SELinux policy refuses perf_event_open to the shell, so simpleperf cannot record there.
//
// GCN_PROFILE=<file> arms a profiling timer (ITIMER_PROF, 1 kHz of CPU time across the
// process). Its signal lands on whichever thread was running, and the handler records
// that thread's program counter. host_profile_dump() writes one line per distinct
// location, most frequent first:
//
//   <count> <thread id> <module>+0x<offset>
//
// The offsets are into the module as loaded, which is what llvm-addr2line takes:
//   llvm-addr2line -f -C -e <the unstripped binary> 0x<offset> ...
// tools/profile_report.py does that and sums by function.
//
// Linux and Android; Windows below, by a sampling thread. Elsewhere both do nothing.
#include "runtime.h"
#include <cstdio>
#include <cstdlib>

#if defined(__linux__) && (defined(__aarch64__) || defined(__x86_64__))
#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>
#include <dlfcn.h>
#include <map>
#include <signal.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <ucontext.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {
constexpr size_t kMaxSamples = 1u << 22;  // over an hour at 1 kHz
struct Sample { uintptr_t pc; uint32_t tid; };
Sample* g_samples;
std::atomic<size_t> g_count{0};

void on_prof(int, siginfo_t*, void* ctx) {
    const size_t i = g_count.fetch_add(1, std::memory_order_relaxed);
    if (i >= kMaxSamples) return;
    const ucontext_t* uc = (const ucontext_t*)ctx;
#if defined(__aarch64__)
    g_samples[i].pc = (uintptr_t)uc->uc_mcontext.pc;
#else
    g_samples[i].pc = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
#endif
    g_samples[i].tid = (uint32_t)syscall(SYS_gettid);
}
}  // namespace

void host_profile_start() {
    if (!getenv("GCN_PROFILE") || g_samples) return;
    g_samples = (Sample*)calloc(kMaxSamples, sizeof(Sample));
    struct sigaction sa{};
    sa.sa_sigaction = on_prof;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGPROF, &sa, nullptr);
    // GCN_PROFILE_DELAY=<seconds> starts sampling that long after boot, so a profile can
    // be of one stretch of a replayed route rather than everything before it too.
    // ITIMER_PROF counts CPU time, so the delay is taken as wall time by a thread instead.
    const int delay = getenv("GCN_PROFILE_DELAY") ? atoi(getenv("GCN_PROFILE_DELAY")) : 0;
    auto arm = [] {
        itimerval tv{};
        tv.it_interval.tv_usec = 1000;
        tv.it_value.tv_usec = 1000;
        setitimer(ITIMER_PROF, &tv, nullptr);
    };
    if (delay > 0) {
        std::thread([delay, arm] {
            std::this_thread::sleep_for(std::chrono::seconds(delay));
            arm();
        }).detach();
    } else {
        arm();
    }
    fprintf(stderr, "profiling to %s%s\n", getenv("GCN_PROFILE"), delay > 0 ? " after a delay" : "");
}

void host_profile_dump() {
    const char* path = getenv("GCN_PROFILE");
    if (!path || !g_samples) return;
    itimerval off{};
    setitimer(ITIMER_PROF, &off, nullptr);
    const size_t n = std::min(g_count.load(), kMaxSamples);
    std::map<std::pair<uintptr_t, uint32_t>, uint32_t> hist;
    for (size_t i = 0; i < n; i++) hist[{g_samples[i].pc, g_samples[i].tid}]++;
    std::vector<std::pair<uint32_t, std::pair<uintptr_t, uint32_t>>> rows;
    for (const auto& [k, v] : hist) rows.push_back({v, k});
    std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    FILE* f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "# %zu samples\n", n);
    for (const auto& [count, k] : rows) {
        Dl_info info{};
        if (dladdr((void*)k.first, &info) && info.dli_fname) {
            const char* name = info.dli_fname;
            for (const char* s = name; *s; s++) if (*s == '/') name = s + 1;
            fprintf(f, "%u %u %s+0x%lx\n", count, k.second, name,
                    (unsigned long)(k.first - (uintptr_t)info.dli_fbase));
        } else {
            fprintf(f, "%u %u ?+0x%lx\n", count, k.second, (unsigned long)k.first);
        }
    }
    fclose(f);
    fprintf(stderr, "profile: %zu samples written to %s\n", n, path);
}

#elif defined(_WIN32)
// Windows: no profiling signal, so a thread of its own samples the others, about once a
// millisecond: it suspends each thread of the process in turn, reads its instruction
// pointer and resumes it. Nothing is allocated while a thread is suspended (it might hold
// the heap's lock). The dump names each sample through DbgHelp, so it wants the build's
// PDB beside the executable (/Zi and /DEBUG; build-prof.cmd in a game project), and sums
// by function itself:
//
//   <count> <percent> <thread id> <function>
//
// GCN_PROFILE_DELAY=<seconds> as above; GCN_PROFILE_SECONDS=<seconds> stops and writes the
// profile that long after sampling starts, for a run that will be killed rather than closed.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <dbghelp.h>
#include <tlhelp32.h>
#include <algorithm>
#include <atomic>
#include <map>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
constexpr size_t kMaxSamples = 1u << 22;
struct Sample { uintptr_t pc; uint32_t tid; };
Sample* g_samples;
std::atomic<size_t> g_count{0};
std::atomic<bool> g_run{false};

void sampler() {
    const DWORD self = GetCurrentThreadId(), pid = GetCurrentProcessId();
    std::vector<std::pair<DWORD, HANDLE>> threads;
    DWORD last_scan = 0;
    while (g_run.load()) {
        // The thread list is refreshed every 100 ms: threads come and go (a restart).
        if (GetTickCount() - last_scan > 100) {
            last_scan = GetTickCount();
            for (auto& t : threads) CloseHandle(t.second);
            threads.clear();
            HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
            THREADENTRY32 te{sizeof(te)};
            if (snap != INVALID_HANDLE_VALUE && Thread32First(snap, &te)) {
                do {
                    if (te.th32OwnerProcessID != pid || te.th32ThreadID == self) continue;
                    if (HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, te.th32ThreadID))
                        threads.push_back({te.th32ThreadID, h});
                } while (Thread32Next(snap, &te));
            }
            if (snap != INVALID_HANDLE_VALUE) CloseHandle(snap);
        }
        for (auto& [tid, h] : threads) {
            if (SuspendThread(h) == (DWORD)-1) continue;
            CONTEXT ctx{};
            ctx.ContextFlags = CONTEXT_CONTROL;
            const bool ok = GetThreadContext(h, &ctx);
#if defined(_M_X64)
            // GCN_PROFILE_CALLER=1: a sample outside the executable is taken as the return
            // address on top of the thread's stack -- its caller, for a leaf routine that
            // pushes nothing, such as the C runtime's memcpy for small sizes, which otherwise
            // shows only as an offset into the runtime. Read while the thread is suspended.
            static const bool caller = getenv("GCN_PROFILE_CALLER") != nullptr;
            static const uintptr_t exe_lo = (uintptr_t)GetModuleHandleW(nullptr);
            static const uintptr_t exe_hi = [] {
                const auto* dos = (const IMAGE_DOS_HEADER*)exe_lo;
                const auto* nt = (const IMAGE_NT_HEADERS*)(exe_lo + dos->e_lfanew);
                return exe_lo + nt->OptionalHeader.SizeOfImage;
            }();
            if (ok && caller && (ctx.Rip < exe_lo || ctx.Rip >= exe_hi)) memcpy(&ctx.Rip, (const void*)ctx.Rsp, sizeof(ctx.Rip));
#endif
            ResumeThread(h);
            if (!ok) continue;
            const size_t i = g_count.fetch_add(1, std::memory_order_relaxed);
            if (i >= kMaxSamples) { g_run = false; break; }
#if defined(_M_X64)
            g_samples[i] = {(uintptr_t)ctx.Rip, (uint32_t)tid};
#elif defined(_M_ARM64)
            g_samples[i] = {(uintptr_t)ctx.Pc, (uint32_t)tid};
#endif
        }
        Sleep(1);
    }
    for (auto& t : threads) CloseHandle(t.second);
}
std::thread g_sampler;
}  // namespace

void host_profile_start() {
    if (!getenv("GCN_PROFILE") || g_samples) return;
    g_samples = (Sample*)calloc(kMaxSamples, sizeof(Sample));
    const int delay = getenv("GCN_PROFILE_DELAY") ? atoi(getenv("GCN_PROFILE_DELAY")) : 0;
    const int seconds = getenv("GCN_PROFILE_SECONDS") ? atoi(getenv("GCN_PROFILE_SECONDS")) : 0;
    std::thread([delay, seconds] {
        if (delay > 0) Sleep((DWORD)delay * 1000);
        g_run = true;
        g_sampler = std::thread(sampler);
        if (seconds > 0) {
            Sleep((DWORD)seconds * 1000);
            host_profile_dump();
        }
    }).detach();
    fprintf(stderr, "profiling to %s%s\n", getenv("GCN_PROFILE"), delay > 0 ? " after a delay" : "");
}

void host_profile_dump() {
    const char* path = getenv("GCN_PROFILE");
    static std::atomic<bool> done{false};
    if (!path || !g_samples || done.exchange(true)) return;
    g_run = false;
    if (g_sampler.joinable()) g_sampler.join();
    const size_t n = std::min(g_count.load(), kMaxSamples);
    HANDLE proc = GetCurrentProcess();
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
    SymInitialize(proc, nullptr, TRUE);
    std::map<uintptr_t, std::string> names;   // by instruction pointer
    auto name_of = [&](uintptr_t pc) -> const std::string& {
        auto it = names.find(pc);
        if (it != names.end()) return it->second;
        char buf[sizeof(SYMBOL_INFO) + 256] = {};
        SYMBOL_INFO* si = (SYMBOL_INFO*)buf;
        si->SizeOfStruct = sizeof(SYMBOL_INFO);
        si->MaxNameLen = 255;
        DWORD64 disp = 0;
        std::string s;
        // GCN_PROFILE_LINES=1: by source line rather than function -- for samples DbgHelp
        // puts in a neighbour's name (code the linker left without a symbol of its own).
        static const bool lines = getenv("GCN_PROFILE_LINES") != nullptr;
        IMAGEHLP_LINE64 ln{};
        ln.SizeOfStruct = sizeof(ln);
        DWORD ldisp = 0;
        if (lines && SymGetLineFromAddr64(proc, pc, &ldisp, &ln)) {
            const char* f = ln.FileName;
            for (const char* q = f; *q; q++) if (*q == '\\' || *q == '/') f = q + 1;
            char tmp[300];
            snprintf(tmp, sizeof tmp, "%s:%lu", f, (unsigned long)ln.LineNumber);
            s = tmp;
        } else if (getenv("GCN_PROFILE_ADDR")) {
            // The address as an offset into its module, for a disassembler.
            char tmp[320];
            IMAGEHLP_MODULE64 mi{};
            mi.SizeOfStruct = sizeof(mi);
            const char* mod = SymGetModuleInfo64(proc, pc, &mi) ? mi.ModuleName : "?";
            snprintf(tmp, sizeof tmp, "rva:%llx:%s", (unsigned long long)(pc - SymGetModuleBase64(proc, pc)), mod);
            s = tmp;
        } else if (SymFromAddr(proc, pc, &disp, si)) s = si->Name;
        else {
            char tmp[32];
            snprintf(tmp, sizeof tmp, "?0x%llx", (unsigned long long)pc);
            s = tmp;
        }
        return names.emplace(pc, s).first->second;
    };
    std::map<std::pair<std::string, uint32_t>, uint32_t> by_fn;
    std::map<uint32_t, uint32_t> by_thread;
    for (size_t i = 0; i < n; i++) {
        by_fn[{name_of(g_samples[i].pc), g_samples[i].tid}]++;
        by_thread[g_samples[i].tid]++;
    }
    std::vector<std::pair<uint32_t, std::pair<std::string, uint32_t>>> rows;
    for (const auto& [k, v] : by_fn) rows.push_back({v, k});
    std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    FILE* f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "# %zu samples\n# per thread:", n);
    for (const auto& [tid, c] : by_thread) fprintf(f, " %u:%u", tid, c);
    fprintf(f, "\n");
    for (const auto& [count, k] : rows)
        fprintf(f, "%u %.2f %u %s\n", count, 100.0 * count / (n ? n : 1), k.second, k.first.c_str());
    fclose(f);
    SymCleanup(proc);
    fprintf(stderr, "profile: %zu samples written to %s\n", n, path);
}

#else
void host_profile_start() {}
void host_profile_dump() {}
#endif
