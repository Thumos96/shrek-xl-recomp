// Host OS services: POSIX and Windows implementations of platform.h.
#include "platform.h"
#include <atomic>
#include <cctype>
#include <chrono>
#include <csignal>
#include <ctime>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

// ===========================================================================
#ifdef _WIN32
// ===========================================================================
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dbghelp.h>
#include <intrin.h>
#include <io.h>
#include <process.h>

void* plat_reserve(size_t size, void* at) {
    // At `at` or nowhere: a reservation the generated code was compiled for must be there.
    return VirtualAlloc(at, size, MEM_RESERVE, PAGE_NOACCESS);
}

bool plat_commit(void* base, size_t size) {
    return VirtualAlloc(base, size, MEM_COMMIT, PAGE_READWRITE) != nullptr;
}

// ---- diagnostics ----
static bool g_sym_ready;
static CONTEXT* g_fault_ctx;   // set by the fault filter below
static void describe_address(const void* addr, char* out, size_t n);

static void print_frame(HANDLE proc, unsigned i, DWORD64 addr) {
    // SymFromAddr wants a SYMBOL_INFO with room for the name after it.
    alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + MAX_SYM_NAME];
    auto* sym = reinterpret_cast<SYMBOL_INFO*>(buf);
    memset(sym, 0, sizeof(SYMBOL_INFO));
    sym->SizeOfStruct = sizeof(SYMBOL_INFO);
    sym->MaxNameLen = MAX_SYM_NAME;
    DWORD64 disp = 0;
    const char* name = SymFromAddr(proc, addr, &disp, sym) ? sym->Name : "?";
    char where[MAX_PATH + 32];
    describe_address((const void*)(uintptr_t)addr, where, sizeof(where));

    IMAGEHLP_LINE64 line{};
    line.SizeOfStruct = sizeof(line);
    DWORD lineDisp = 0;
    if (SymGetLineFromAddr64(proc, addr, &lineDisp, &line))
        fprintf(stderr, "  %2u %p %s [%s] (%s:%lu)\n", i, (void*)(uintptr_t)addr, name, where, line.FileName,
                line.LineNumber);
    else
        fprintf(stderr, "  %2u %p %s [%s]\n", i, (void*)(uintptr_t)addr, name, where);
}

void plat_backtrace_print() {
    HANDLE proc = GetCurrentProcess();
    if (!g_sym_ready) {
        SymSetOptions(SYMOPT_DEFERRED_LOADS | SYMOPT_UNDNAME | SYMOPT_LOAD_LINES);
        SymInitialize(proc, nullptr, TRUE);
        g_sym_ready = true;
    }
    // In the fault handler: the stack that faulted, walked from its own registers.
    if (g_fault_ctx) {
        CONTEXT ctx = *g_fault_ctx;
        STACKFRAME64 sf{};
        DWORD machine = 0;
#if defined(_M_X64)
        machine = IMAGE_FILE_MACHINE_AMD64;
        sf.AddrPC.Offset = ctx.Rip;
        sf.AddrFrame.Offset = ctx.Rbp;
        sf.AddrStack.Offset = ctx.Rsp;
#elif defined(_M_ARM64)
        machine = IMAGE_FILE_MACHINE_ARM64;
        sf.AddrPC.Offset = ctx.Pc;
        sf.AddrFrame.Offset = ctx.Fp;
        sf.AddrStack.Offset = ctx.Sp;
#endif
        if (machine) {
            sf.AddrPC.Mode = sf.AddrFrame.Mode = sf.AddrStack.Mode = AddrModeFlat;
            fprintf(stderr, "  the faulting thread's stack:\n");
            for (unsigned i = 0; i < 64; i++) {
                if (!StackWalk64(machine, proc, GetCurrentThread(), &sf, &ctx, nullptr, SymFunctionTableAccess64,
                                 SymGetModuleBase64, nullptr) ||
                    !sf.AddrPC.Offset)
                    break;
                print_frame(proc, i, sf.AddrPC.Offset);
            }
            fflush(stderr);
            return;
        }
    }
    void* frames[64];
    USHORT n = CaptureStackBackTrace(1, 64, frames, nullptr);
    for (USHORT i = 0; i < n; i++) print_frame(proc, i, (DWORD64)(uintptr_t)frames[i]);
    fflush(stderr);
}

void plat_watchdog(int seconds, int exit_code) {
    std::thread([seconds, exit_code] {
        std::this_thread::sleep_for(std::chrono::seconds(seconds));
        _exit(exit_code);
    }).detach();
}

void plat_exit_now(int code) {
    plat_tee_flush(1000);  // what was just printed, into the log file
    _exit(code);
}
void plat_relaunch(char** argv) { fflush(nullptr); _execv(argv[0], argv); }

static void (*g_on_interrupt)();
static void (*g_on_fault)(const void*, int);

static BOOL WINAPI console_ctrl_handler(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT) {
        if (g_on_interrupt) g_on_interrupt();
        return TRUE;
    }
    return FALSE;
}

static const char* exception_name(DWORD code) {
    switch (code) {
    case EXCEPTION_ACCESS_VIOLATION: return "access violation";
    case EXCEPTION_IN_PAGE_ERROR: return "in-page error";
    case EXCEPTION_ILLEGAL_INSTRUCTION: return "illegal instruction";
    case EXCEPTION_PRIV_INSTRUCTION: return "privileged instruction";
    case EXCEPTION_STACK_OVERFLOW: return "stack overflow";
    case EXCEPTION_INT_DIVIDE_BY_ZERO: return "integer divide by zero";
    case EXCEPTION_DATATYPE_MISALIGNMENT: return "misaligned data";
    case EXCEPTION_BREAKPOINT: return "breakpoint";
    case 0xC0000409: return "stack buffer overrun / fast fail";
    case 0xE06D7363: return "C++ exception";
    default: return "exception";
    }
}

// Where `addr` is: the module (executable or DLL) it falls in and the offset into it, the
// part of a crash report that says whose code failed (the game's, the runtime's or, say, a
// graphics driver's).
static void describe_address(const void* addr, char* out, size_t n) {
    HMODULE mod = nullptr;
    char path[MAX_PATH] = "";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)addr, &mod) &&
        GetModuleFileNameA(mod, path, sizeof(path))) {
        const char* base = strrchr(path, '\\');
        snprintf(out, n, "%s+0x%llX", base ? base + 1 : path,
                 (unsigned long long)((uintptr_t)addr - (uintptr_t)mod));
    } else {
        snprintf(out, n, "no module");
    }
}

static LONG WINAPI unhandled_filter(EXCEPTION_POINTERS* ep) {
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    const void* addr = nullptr;
    if ((code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_IN_PAGE_ERROR) &&
        ep->ExceptionRecord->NumberParameters >= 2)
        addr = (const void*)ep->ExceptionRecord->ExceptionInformation[1];
    char where[MAX_PATH + 32];
    describe_address(ep->ExceptionRecord->ExceptionAddress, where, sizeof(where));
    fprintf(stderr, "\nCRASH: %s (0x%08lX) at %p (%s) on thread %lu", exception_name(code), (unsigned long)code,
            ep->ExceptionRecord->ExceptionAddress, where, (unsigned long)GetCurrentThreadId());
    if (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2) {
        const ULONG_PTR op = ep->ExceptionRecord->ExceptionInformation[0];
        fprintf(stderr, ", %s %p", op == 0 ? "reading" : op == 1 ? "writing" : "executing", addr);
    }
    fprintf(stderr, "\n");
    g_fault_ctx = ep->ContextRecord;
    if (g_on_fault) g_on_fault(addr, (int)code);
    return EXCEPTION_EXECUTE_HANDLER;
}

// abort() (a failed assert, a fatal error) and std::terminate (an exception nobody caught)
// end the process without passing the filter above; say so, with where, before they do.
static void on_abort_signal(int) {
    fprintf(stderr, "\nCRASH: abort() on thread %lu\n", (unsigned long)GetCurrentThreadId());
    plat_backtrace_print();
    plat_tee_flush(1000);
    // Returning would let the CRT go on to Windows Error Reporting; the report is written, so
    // end here, with abort's own exit code.
    _exit(3);
}

static void on_terminate() {
    fprintf(stderr, "\nCRASH: std::terminate (an exception was not caught) on thread %lu\n",
            (unsigned long)GetCurrentThreadId());
    plat_backtrace_print();
    plat_tee_flush(1000);
    _exit(3);
}

void plat_install_crash_handlers(void (*on_interrupt)(), void (*on_fault)(const void*, int)) {
    g_on_interrupt = on_interrupt;
    g_on_fault = on_fault;
    SetConsoleCtrlHandler(console_ctrl_handler, TRUE);
    SetUnhandledExceptionFilter(unhandled_filter);
    signal(SIGABRT, on_abort_signal);
    std::set_terminate(on_terminate);
    // Don't pop the "program stopped working" dialog in a non-interactive run.
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
}

// ---- output copied to a file (Debug > Save logs) ----
// stdout and stderr are pointed at a pipe, and a thread copies what comes through to the
// console they had and to the file. Every fprintf(stderr) in the runtime, the game's hooks
// and SDL's own messages reach the file that way, unchanged.
// The pipe's reading end is opened for overlapped I/O: on a synchronous handle Windows runs
// one call at a time, so the PeekNamedPipe in plat_tee_flush would wait behind the copying
// thread's ReadFile, which waits for output that never comes once the process is ending.
static HANDLE g_tee_read, g_tee_console, g_tee_file;
static volatile LONG g_tee_busy;  // the thread has read a chunk and not yet written it out

static DWORD WINAPI tee_thread(void*) {
    char buf[4096];
    OVERLAPPED ov{};
    ov.hEvent = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    for (;;) {
        DWORD n = 0, w = 0;
        if (!ReadFile(g_tee_read, buf, sizeof(buf), nullptr, &ov) && GetLastError() != ERROR_IO_PENDING) break;
        if (!GetOverlappedResult(g_tee_read, &ov, &n, TRUE) || !n) break;
        InterlockedExchange(&g_tee_busy, 1);
        if (g_tee_console && g_tee_console != INVALID_HANDLE_VALUE) WriteFile(g_tee_console, buf, n, &w, nullptr);
        WriteFile(g_tee_file, buf, n, &w, nullptr);
        InterlockedExchange(&g_tee_busy, 0);
    }
    return 0;
}

bool plat_tee_output(const char* path) {
    if (g_tee_file) return true;
    HANDLE file = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    char name[96];
    snprintf(name, sizeof(name), "\\\\.\\pipe\\gcn-log-%lu-%llu", (unsigned long)GetCurrentProcessId(),
             (unsigned long long)GetTickCount64());
    HANDLE rd = CreateNamedPipeA(name, PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                 PIPE_TYPE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 0, 1 << 16, 0, nullptr);
    HANDLE wr = rd != INVALID_HANDLE_VALUE
                    ? CreateFileA(name, GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)
                    : INVALID_HANDLE_VALUE;
    if (wr == INVALID_HANDLE_VALUE) {
        if (rd != INVALID_HANDLE_VALUE) CloseHandle(rd);
        CloseHandle(file);
        return false;
    }
    fflush(stdout);
    fflush(stderr);
    // The console's own handle, duplicated before fd 2 is pointed at the pipe.
    const int console_fd = _dup(2);
    g_tee_console = console_fd >= 0 ? (HANDLE)_get_osfhandle(console_fd) : nullptr;
    g_tee_read = rd;
    g_tee_file = file;
    const int pipe_fd = _open_osfhandle((intptr_t)wr, 0);
    if (pipe_fd < 0) return false;
    _dup2(pipe_fd, 1);
    _dup2(pipe_fd, 2);
    SetStdHandle(STD_OUTPUT_HANDLE, (HANDLE)_get_osfhandle(1));
    SetStdHandle(STD_ERROR_HANDLE, (HANDLE)_get_osfhandle(2));
    // Unbuffered, so that nothing printed before a crash is left in a buffer.
    setvbuf(stdout, nullptr, _IONBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);
    CloseHandle(CreateThread(nullptr, 0, tee_thread, nullptr, 0, nullptr));
    return true;
}

void plat_tee_flush(int max_ms) {
    if (!g_tee_read) return;
    // Until the pipe has stayed empty for two looks in a row: the copying thread has then
    // written out what it last read.
    int empty = 0;
    for (int ms = 0; ms < max_ms && empty < 2; ms += 10) {
        DWORD avail = 0;
        if (!PeekNamedPipe(g_tee_read, nullptr, 0, nullptr, &avail, nullptr)) break;
        empty = avail || g_tee_busy ? 0 : empty + 1;
        Sleep(10);
    }
}

// ---- threads ----
struct ThreadStart { void* (*fn)(void*); void* arg; };

static DWORD WINAPI thread_trampoline(void* p) {
    ThreadStart ts = *(ThreadStart*)p;
    delete (ThreadStart*)p;
    ts.fn(ts.arg);
    return 0;
}

bool plat_thread_start(void* (*fn)(void*), void* arg, size_t stack_size) {
    auto* ts = new ThreadStart{fn, arg};
    // STACK_SIZE_PARAM_IS_A_RESERVATION keeps the large stack reserved rather than
    // committed, so each guest thread costs address space and not RAM.
    HANDLE h = CreateThread(nullptr, stack_size, thread_trampoline, ts,
                            STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (!h) { delete ts; return false; }
    CloseHandle(h);
    return true;
}

void plat_thread_exit() {
    ExitThread(0);
    for (;;) {}  // not reached; keeps [[noreturn]] honest under MSVC
}

// ---- time ----
long plat_utc_offset_seconds() {
    time_t t = time(nullptr);
    struct tm lt;
    if (localtime_s(&lt, &t) != 0) return 0;
    // Re-read the local wall clock as if it were UTC: the difference is the offset,
    // with whatever DST was in effect already folded in by localtime_s.
    time_t as_utc = _mkgmtime(&lt);
    if (as_utc == (time_t)-1) return 0;
    return (long)(as_utc - t);
}

// ---- files ----
bool plat_readable(const char* path) { return path && *path && _access(path, 4) == 0; }

bool plat_replace_file(const char* from, const char* to) {
    return MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING) != 0;
}

// Positional reads on a handle opened for overlapped I/O: each read carries its own
// offset, so concurrent DVD reads from guest threads and the audio callback are safe.
struct PlatFile { HANDLE h; };

PlatFile* plat_open_read(const char* path) {
    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_FLAG_OVERLAPPED, nullptr);
    if (h == INVALID_HANDLE_VALUE) return nullptr;
    return new PlatFile{h};
}

bool plat_read_at(PlatFile* f, uint64_t offset, void* dst, uint32_t len) {
    if (!f) return false;
    // One event per thread rather than per read: the game streams assets off the disc
    // continuously, so this is a hot path. Each thread waits only on its own I/O.
    static thread_local HANDLE t_event = nullptr;
    if (!t_event) {
        t_event = CreateEventA(nullptr, TRUE, FALSE, nullptr);
        if (!t_event) return false;
    }
    uint8_t* out = (uint8_t*)dst;
    uint32_t done = 0;
    while (done < len) {
        OVERLAPPED ov{};
        ov.hEvent = t_event;
        uint64_t off = offset + done;
        ov.Offset = (DWORD)(off & 0xFFFFFFFFu);
        ov.OffsetHigh = (DWORD)(off >> 32);
        DWORD got = 0;
        BOOL ok = ReadFile(f->h, out + done, len - done, &got, &ov);
        if (!ok && GetLastError() == ERROR_IO_PENDING)
            ok = GetOverlappedResult(f->h, &ov, &got, TRUE);
        if (!ok || got == 0) return false;
        done += got;
    }
    return true;
}

// ===========================================================================
std::string plat_host_info() {
    char out[256];
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
    OSVERSIONINFOW vi{};
    vi.dwOSVersionInfoSize = sizeof(vi);
    if (auto fn = (RtlGetVersionFn)(void*)GetProcAddress(GetModuleHandleA("ntdll.dll"), "RtlGetVersion")) fn(&vi);
    char cpu[64] = "";
#if defined(_M_X64) || defined(_M_IX86)
    int r[4];
    __cpuid(r, (int)0x80000000);
    if ((unsigned)r[0] >= 0x80000004u)
        for (int i = 0; i < 3; i++) __cpuid((int*)(cpu + 16 * i), (int)(0x80000002u + i));
    cpu[48] = 0;
#endif
    for (size_t n = strlen(cpu); n && cpu[n - 1] == ' '; n--) cpu[n - 1] = 0;  // the brand string is padded
    const char* c = cpu;
    while (*c == ' ') c++;
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    GlobalMemoryStatusEx(&ms);
    snprintf(out, sizeof(out), "Windows %lu.%lu build %lu; CPU %s, %u threads; %.1f GB RAM",
             (unsigned long)vi.dwMajorVersion, (unsigned long)vi.dwMinorVersion, (unsigned long)vi.dwBuildNumber,
             *c ? c : "?", std::thread::hardware_concurrency(), ms.ullTotalPhys / 1073741824.0);
    return out;
}

#else  // POSIX
// ===========================================================================
#include <csignal>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/utsname.h>
#ifndef __APPLE__
#include <sys/syscall.h>
#endif
#ifdef __ANDROID__
// bionic has no execinfo.h; unwind by hand and symbolize with dladdr.
#include <android/set_abort_message.h>
#include <dlfcn.h>
#include <unwind.h>
#else
#include <execinfo.h>
#endif

void* plat_reserve(size_t size, void* at) {
    int flags = MAP_PRIVATE | MAP_ANON | MAP_NORESERVE;
#ifdef MAP_FIXED_NOREPLACE
    if (at) flags |= MAP_FIXED_NOREPLACE;
#endif
    void* p = mmap(at, size, PROT_NONE, flags, -1, 0);
    if (p == MAP_FAILED) return nullptr;
    if (at && p != at) {   // a kernel without MAP_FIXED_NOREPLACE takes the address as a hint
        munmap(p, size);
        return nullptr;
    }
    return p;
}

bool plat_commit(void* base, size_t size) {
    return mprotect(base, size, PROT_READ | PROT_WRITE) == 0;
}

#ifdef __ANDROID__
namespace {
struct BacktraceState { void** frames; int count; int max; };

_Unwind_Reason_Code bt_frame(struct _Unwind_Context* ctx, void* arg) {
    auto* st = static_cast<BacktraceState*>(arg);
    uintptr_t pc = _Unwind_GetIP(ctx);
    if (pc) {
        if (st->count >= st->max) return _URC_END_OF_STACK;
        st->frames[st->count++] = reinterpret_cast<void*>(pc);
    }
    return _URC_NO_REASON;
}
}  // namespace

void plat_backtrace_print() {
    void* frames[64];
    BacktraceState st{frames, 0, 64};
    _Unwind_Backtrace(bt_frame, &st);
    for (int i = 0; i < st.count; i++) {
        Dl_info info{};
        if (dladdr(frames[i], &info) && info.dli_sname)
            fprintf(stderr, "  %2d %p %s\n", i, frames[i], info.dli_sname);
        else
            fprintf(stderr, "  %2d %p\n", i, frames[i]);
    }
    fflush(stderr);
}
#else
void plat_backtrace_print() {
    void* bt[64];
    int n = backtrace(bt, 64);
    backtrace_symbols_fd(bt, n, 2);
}
#endif

void plat_watchdog(int seconds, int exit_code) {
    static int s_code;
    s_code = exit_code;
    signal(SIGALRM, [](int) { _exit(s_code); });
    alarm((unsigned)seconds);
}

void plat_exit_now(int code) {
    plat_tee_flush(1000);  // what was just printed, into the log file
    _exit(code);
}
void plat_relaunch(char** argv) { fflush(nullptr); execv("/proc/self/exe", argv); execvp(argv[0], argv); }

static void (*g_on_interrupt)();
static void (*g_on_fault)(const void*, int);

static void sig_interrupt(int) { if (g_on_interrupt) g_on_interrupt(); }
static void sig_fault(int sig, siginfo_t* si, void*) {
    fprintf(stderr, "\nCRASH: signal %d (%s) at %p\n", sig, strsignal(sig), si ? si->si_addr : nullptr);
    if (g_on_fault) g_on_fault(si ? si->si_addr : nullptr, sig);
}

void plat_install_crash_handlers(void (*on_interrupt)(), void (*on_fault)(const void*, int)) {
    g_on_interrupt = on_interrupt;
    g_on_fault = on_fault;
    signal(SIGINT, sig_interrupt);
    signal(SIGTERM, sig_interrupt);
    struct sigaction sa = {};
    sa.sa_sigaction = sig_fault;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGBUS, &sa, nullptr);
    sigaction(SIGILL, &sa, nullptr);
    sigaction(SIGFPE, &sa, nullptr);
    sigaction(SIGABRT, &sa, nullptr);
}

// ---- output copied to a file (Debug > Save logs) ----
// As on Windows: fds 1 and 2 go to a pipe, and a thread copies what comes through to the
// terminal they had and to the file.
static int g_tee_read = -1, g_tee_console = -1, g_tee_file = -1;
static std::atomic<bool> g_tee_busy{false};  // the thread has read a chunk and not yet written it out

static void* tee_thread(void*) {
    char buf[4096];
    for (;;) {
        const ssize_t n = read(g_tee_read, buf, sizeof(buf));
        if (n <= 0) break;
        g_tee_busy = true;
        if (g_tee_console >= 0) (void)!write(g_tee_console, buf, (size_t)n);
        (void)!write(g_tee_file, buf, (size_t)n);
        g_tee_busy = false;
    }
    return nullptr;
}

bool plat_tee_output(const char* path) {
    if (g_tee_file >= 0) return true;
    const int file = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (file < 0) return false;
    int p[2];
    if (pipe(p) != 0) {
        close(file);
        return false;
    }
    fflush(stdout);
    fflush(stderr);
    g_tee_console = dup(2);
    g_tee_read = p[0];
    g_tee_file = file;
    dup2(p[1], 1);
    dup2(p[1], 2);
    close(p[1]);
    setvbuf(stdout, nullptr, _IONBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);
    pthread_t th;
    if (pthread_create(&th, nullptr, tee_thread, nullptr) == 0) pthread_detach(th);
    return true;
}

void plat_tee_flush(int max_ms) {
    if (g_tee_read < 0) return;
    int empty = 0;
    for (int ms = 0; ms < max_ms && empty < 2; ms += 10) {
        int avail = 0;
        if (ioctl(g_tee_read, FIONREAD, &avail) != 0) break;
        empty = avail || g_tee_busy ? 0 : empty + 1;
        usleep(10000);
    }
}

std::string plat_host_info() {
    std::string os = "?";
    struct utsname u {};
    if (uname(&u) == 0) os = std::string(u.sysname) + " " + u.release + " " + u.machine;
    std::string cpu = "?";
    if (FILE* f = fopen("/proc/cpuinfo", "r")) {
        char line[256];
        while (fgets(line, sizeof(line), f))
            if (!strncmp(line, "model name", 10)) {
                const char* v = strchr(line, ':');
                if (v) {
                    cpu = v + 1;
                    while (!cpu.empty() && (cpu.front() == ' ')) cpu.erase(0, 1);
                    while (!cpu.empty() && (cpu.back() == '
' || cpu.back() == ' ')) cpu.pop_back();
                }
                break;
            }
        fclose(f);
    }
    char out[384];
    snprintf(out, sizeof(out), "%s; CPU %s, %u threads", os.c_str(), cpu.c_str(), std::thread::hardware_concurrency());
    return out;
}

bool plat_thread_start(void* (*fn)(void*), void* arg, size_t stack_size) {
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, stack_size);
    pthread_t th;
    int rc = pthread_create(&th, &attr, fn, arg);
    pthread_attr_destroy(&attr);
    if (rc != 0) fprintf(stderr, "pthread_create: %s (a %zu MB stack)\n", strerror(rc), stack_size >> 20);
    return rc == 0;
}

void plat_thread_exit() {
    pthread_exit(nullptr);
    for (;;) {}  // not reached
}

long plat_utc_offset_seconds() {
    time_t t = time(nullptr);
    struct tm lt;
    localtime_r(&t, &lt);
    return (long)lt.tm_gmtoff;
}

bool plat_readable(const char* path) { return path && *path && access(path, R_OK) == 0; }

bool plat_replace_file(const char* from, const char* to) { return rename(from, to) == 0; }

struct PlatFile { int fd; };

PlatFile* plat_open_read(const char* path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return nullptr;
    return new PlatFile{fd};
}

bool plat_read_at(PlatFile* f, uint64_t offset, void* dst, uint32_t len) {
    if (!f) return false;
    uint8_t* out = (uint8_t*)dst;
    uint32_t done = 0;
    while (done < len) {
        ssize_t r = pread(f->fd, out + done, len - done, (off_t)(offset + done));
        if (r <= 0) {
            if (r < 0) fprintf(stderr, "read of %u bytes at %llu failed: %s\n", len, (unsigned long long)offset, strerror(errno));
            return false;
        }
        done += (uint32_t)r;
    }
    return true;
}

#endif

// ===========================================================================
// Shared
// ===========================================================================
static long current_tid() {
#if defined(_WIN32)
    return (long)GetCurrentThreadId();
#elif defined(__APPLE__)
    uint64_t id = 0;
    pthread_threadid_np(nullptr, &id);
    return (long)id;
#else
    return (long)syscall(SYS_gettid);
#endif
}

static void set_thread_name(const char* name) {
#if defined(_WIN32)
    wchar_t w[64];
    if (MultiByteToWideChar(CP_UTF8, 0, name, -1, w, 64)) SetThreadDescription(GetCurrentThread(), w);
#elif defined(__APPLE__)
    pthread_setname_np(name);
#else
    char n[16];  // Linux keeps 15 characters
    snprintf(n, sizeof(n), "%s", name);
    pthread_setname_np(pthread_self(), n);
#endif
}

static std::mutex g_roles_mutex;
static std::vector<std::pair<ThreadRole, long>> g_roles;
static std::vector<PlatThread> g_named;
static void (*g_role_listener)(ThreadRole, long);

void plat_thread_role(ThreadRole role, const char* name) {
    set_thread_name(name);
    const long tid = current_tid();
#if defined(__linux__)
    // The render workers (the vertex transform) yield to the rest when cores are short. A
    // headset gives an app three cores, and in its heaviest scenes the five busy threads
    // wanted more than that: the guest, which sets the pace, spent 90-190 ms of each
    // second runnable and waiting while the transform held its core. The transform has
    // the slack -- a frame's is done while the guest is already on the next -- so it takes
    // the lower priority. GCN_WORKER_NICE sets how much lower (5, a third of the share
    // when contended; 0 leaves it).
    if (role == ThreadRole::RenderWorker) {
        const char* e = getenv("GCN_WORKER_NICE");
        const int nice = e ? atoi(e) : 5;
        if (nice) setpriority(PRIO_PROCESS, (id_t)tid, nice);
    }
#endif
    void (*fn)(ThreadRole, long);
    {
        std::lock_guard<std::mutex> lk(g_roles_mutex);
        g_roles.emplace_back(role, tid);
        g_named.push_back({name, tid});
        fn = g_role_listener;
    }
    if (fn) fn(role, tid);
}

std::vector<PlatThread> plat_threads() {
    std::lock_guard<std::mutex> lk(g_roles_mutex);
    return g_named;
}

bool plat_thread_sched(long tid, uint64_t* run_ns, uint64_t* wait_ns, int* cpu) {
#if defined(__linux__)
    char path[64];
    snprintf(path, sizeof(path), "/proc/self/task/%ld/schedstat", tid);
    FILE* f = fopen(path, "r");
    if (!f) return false;
    unsigned long long run = 0, wait = 0;
    const bool ok = fscanf(f, "%llu %llu", &run, &wait) == 2;
    fclose(f);
    if (!ok) return false;
    *run_ns = run;
    *wait_ns = wait;
    // The core is the 39th field of stat, counted after the parenthesised name, which
    // may itself hold spaces.
    *cpu = -1;
    snprintf(path, sizeof(path), "/proc/self/task/%ld/stat", tid);
    if ((f = fopen(path, "r"))) {
        char buf[1024];
        const size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        buf[n] = 0;
        if (const char* q = strrchr(buf, ')')) {
            int field = 2;
            for (q++; *q && field < 39; q++)
                if (*q == ' ') field++;
            if (field == 39) *cpu = atoi(q);
        }
    }
    return true;
#else
    (void)tid; (void)run_ns; (void)wait_ns; (void)cpu;
    return false;
#endif
}

void plat_set_thread_role_listener(void (*fn)(ThreadRole, long)) {
    std::vector<std::pair<ThreadRole, long>> known;
    {
        std::lock_guard<std::mutex> lk(g_roles_mutex);
        g_role_listener = fn;
        known = g_roles;
    }
    if (fn)
        for (const auto& r : known) fn(r.first, r.second);
}

void plat_make_dirs(const std::string& path) {
    if (path.empty()) return;
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
}

std::string plat_find_file(const char* dir, const char* suffix) {
    std::error_code ec;
    std::filesystem::directory_iterator it(dir, ec), end;
    if (ec) return {};
    const size_t slen = strlen(suffix);
    for (; it != end; it.increment(ec)) {
        if (ec) break;
        if (!it->is_regular_file(ec)) continue;
        std::string name = it->path().filename().string();
        if (name.size() <= slen) continue;
        std::string tail = name.substr(name.size() - slen);
        bool match = true;
        for (size_t i = 0; i < slen; i++)
            match &= (char)tolower((unsigned char)tail[i]) == (char)tolower((unsigned char)suffix[i]);
        if (match) return it->path().string();
    }
    return {};
}

// Hand a fatal message to the platform's own crash record.
//
// stderr is not enough on Android. The app's stdout and stderr are piped into logcat,
// and logcat is a 256 KiB ring: with `log_frames 1` in vr.txt the theater path alone
// writes a line per display frame and laps the buffer in well under a minute, so by the
// time a crash is noticed the message explaining it has been overwritten. That is not
// hypothetical -- it is how the crash of 2026-10-06 lost its diagnostic entirely.
//
// The abort message goes somewhere else: the tombstone, and the `crash` log buffer,
// neither of which the app's own logging can flush. It survives.
void plat_record_fatal(const char* msg) {
#ifdef __ANDROID__
    android_set_abort_message(msg);
#else
    (void)msg;  // desktop stderr is a terminal or a file, not a ring that laps
#endif
}
