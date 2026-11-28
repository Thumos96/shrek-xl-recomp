// Resolves the GL entry points through whatever the host uses to look them up. Kept
// free of SDL so the EGL-only Android frontend can link it too.
#include "gl.h"
#include <cstring>

static GLLoadProc g_proc = nullptr;
static void* gl_stats_proc(const char* name);

void* gl_proc(const char* name) {
    if (void* f = gl_stats_proc(name)) return f;
    return g_proc ? g_proc(name) : nullptr;
}

int gl_load_with(GLLoadProc proc) {
#if defined(__APPLE__) && !defined(GCN_GL_ES)
    (void)proc;
    return 41;  // linked directly against the system framework, which is 4.1
#else
    g_proc = proc;
    int v;
#ifdef GCN_GL_ES
    v = gladLoadGLES2((GLADloadfunc)proc);
    // Below ES 3.2 the base-vertex draw is an extension, under its own suffixed name with
    // the same signature: ANGLE on Metal (GL ES 3.0) has both of these.
    if (v && !glDrawElementsBaseVertex) {
        GLint n = 0;
        glGetIntegerv(GL_NUM_EXTENSIONS, &n);
        for (GLint i = 0; i < n && !glDrawElementsBaseVertex; i++) {
            const char* e = (const char*)glGetStringi(GL_EXTENSIONS, (GLuint)i);
            if (e && !strcmp(e, "GL_OES_draw_elements_base_vertex"))
                glad_glDrawElementsBaseVertex = (PFNGLDRAWELEMENTSBASEVERTEXPROC)proc("glDrawElementsBaseVertexOES");
            else if (e && !strcmp(e, "GL_EXT_draw_elements_base_vertex"))
                glad_glDrawElementsBaseVertex = (PFNGLDRAWELEMENTSBASEVERTEXPROC)proc("glDrawElementsBaseVertexEXT");
        }
    }
#else
    v = gladLoadGL((GLADloadfunc)proc);
#endif
    if (!v) return 0;
    gl_stats_install();
    return GLAD_VERSION_MAJOR(v) * 10 + GLAD_VERSION_MINOR(v);
#endif
}

#if !defined(__APPLE__) && !defined(GCN_GL_ES)
#include <cstdio>
#include <map>
#include <string>

namespace {
using DebugProc = void(GLAD_API_PTR*)(GLenum, GLenum, GLuint, GLenum, GLsizei, const GLchar*, const void*);
constexpr GLenum kDebugOutput = 0x92E0, kDebugOutputSync = 0x8242;
constexpr GLenum kTypeError = 0x824C, kSevHigh = 0x9146, kSevMedium = 0x9147;

void GLAD_API_PTR on_debug(GLenum, GLenum type, GLuint id, GLenum severity, GLsizei, const GLchar* msg, const void*) {
    if (type != kTypeError && severity != kSevHigh && severity != kSevMedium) return;
    static std::map<GLuint, unsigned> seen;
    const unsigned n = ++seen[id];
    if (n == 1 || n == 10 || n == 100 || n == 1000 || n % 10000 == 0)
        fprintf(stderr, "[gl] %s%s (x%u)\n", type == kTypeError ? "error: " : "", msg, n);
}
}  // namespace

bool gl_debug_enable(GLLoadProc proc) {
    auto cb = (void(GLAD_API_PTR*)(DebugProc, const void*))proc("glDebugMessageCallback");
    if (!cb) return false;
    glEnable(kDebugOutput);
    glEnable(kDebugOutputSync);  // the message arrives inside the call that caused it
    cb(on_debug, nullptr);
    fprintf(stderr, "[gl] debug output on\n");
    return true;
}
#else
bool gl_debug_enable(GLLoadProc) { return false; }
#endif

// GCN_GLSTATS: every GL call counted by entry point. glad reaches each entry point through a
// pointer (glad_glUniform1i and so on), so the counter swaps each pointer for a thunk that
// counts and calls the driver's: nothing at the call sites changes, and without the variable
// nothing is swapped. GCN_GLSTATS=2 also times each call, the CPU time this thread spends in
// the driver for it (the driver's own threads are not seen). Calls from every thread are
// counted, but what is reported is what falls between gl_stats_begin and gl_stats_end, which
// the renderer puts around each pass.
#if !defined(__APPLE__) || defined(GCN_GL_ES)
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {
constexpr int kMaxHooks = 160;
const char* g_names[kMaxHooks];
std::atomic<uint64_t> g_calls[kMaxHooks];
std::atomic<uint64_t> g_ns[kMaxHooks];
int g_mode = 0;  // 0 off, 1 counted, 2 counted and timed
int g_nhooks = 0;
// Draws with no other call since the draw before them on the same thread: what merging
// draws could take out at most.
bool g_is_draw[kMaxHooks];
std::atomic<uint64_t> g_b2b;
thread_local int t_last = -1;

struct Scope {
    int id;
    std::chrono::steady_clock::time_point t0;
    explicit Scope(int i) : id(i) {
        g_calls[i].fetch_add(1, std::memory_order_relaxed);
        if (g_is_draw[i] && t_last >= 0 && g_is_draw[t_last]) g_b2b.fetch_add(1, std::memory_order_relaxed);
        t_last = i;
        if (g_mode == 2) t0 = std::chrono::steady_clock::now();
    }
    ~Scope() {
        if (g_mode == 2)
            g_ns[id].fetch_add((uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count(),
                               std::memory_order_relaxed);
    }
};

template <int Id, typename P> struct Thunk;
template <int Id, typename R, typename... A> struct Thunk<Id, R(GLAD_API_PTR*)(A...)> {
    static inline R(GLAD_API_PTR* orig)(A...) = nullptr;
    static R GLAD_API_PTR call(A... a) {
        Scope s(Id);
        return orig(a...);
    }
};
template <int Id, typename P> void hook(P& slot, const char* name) {
    static_assert(Id < kMaxHooks, "raise kMaxHooks");
    if (!slot) return;
    Thunk<Id, P>::orig = slot;
    slot = &Thunk<Id, P>::call;
    g_names[Id] = name;
    g_nhooks = std::max(g_nhooks, Id + 1);
}

// Extension entry points the renderer resolves through gl_proc, counted the same way: the
// counted thunk is what gl_proc hands out for them.
using UnitsFn = void(GLAD_API_PTR*)(GLuint, GLsizei, const GLuint*);
using StorageFn = void(GLAD_API_PTR*)(GLenum, GLsizeiptr, const void*, GLbitfield);
UnitsFn x_glBindTextures, x_glBindSamplers;
StorageFn x_glBufferStorage, x_glBufferStorageEXT;

struct Snapshot { uint64_t calls[kMaxHooks], ns[kMaxHooks], b2b; };
Snapshot g_at_begin, g_sum;
uint32_t g_passes = 0;
}  // namespace

#define GCN_GLSTATS_HOOK(fn) hook<__COUNTER__ - kBase>(glad_##fn, #fn)
#define GCN_GLSTATS_HOOK_EXT(fn, type)              \
    x_##fn = (type)(g_proc ? g_proc(#fn) : nullptr); \
    hook<__COUNTER__ - kBase>(x_##fn, #fn)

static void* gl_stats_proc(const char* name) {
    if (!g_mode) return nullptr;
    if (!strcmp(name, "glBindTextures")) return (void*)x_glBindTextures;
    if (!strcmp(name, "glBindSamplers")) return (void*)x_glBindSamplers;
    if (!strcmp(name, "glBufferStorage")) return (void*)x_glBufferStorage;
    if (!strcmp(name, "glBufferStorageEXT")) return (void*)x_glBufferStorageEXT;
    return nullptr;
}

void gl_stats_install() {
    const char* e = getenv("GCN_GLSTATS");
    if (!e || !*e || *e == '0' || g_mode) return;
    g_mode = atoi(e) == 2 ? 2 : 1;
    constexpr int kBase = __COUNTER__ + 1;
    GCN_GLSTATS_HOOK(glActiveTexture); GCN_GLSTATS_HOOK(glAttachShader); GCN_GLSTATS_HOOK(glBeginQuery);
    GCN_GLSTATS_HOOK(glBindAttribLocation); GCN_GLSTATS_HOOK(glBindBuffer); GCN_GLSTATS_HOOK(glBindBufferBase);
    GCN_GLSTATS_HOOK(glBindBufferRange); GCN_GLSTATS_HOOK(glBindFramebuffer); GCN_GLSTATS_HOOK(glBindRenderbuffer);
    GCN_GLSTATS_HOOK(glBindSampler); GCN_GLSTATS_HOOK(glBindTexture); GCN_GLSTATS_HOOK(glBindVertexArray);
    GCN_GLSTATS_HOOK(glBlendEquation); GCN_GLSTATS_HOOK(glBlendEquationSeparate); GCN_GLSTATS_HOOK(glBlendFunc);
    GCN_GLSTATS_HOOK(glBlendFuncSeparate); GCN_GLSTATS_HOOK(glBlitFramebuffer); GCN_GLSTATS_HOOK(glBufferData);
    GCN_GLSTATS_HOOK(glBufferSubData); GCN_GLSTATS_HOOK(glCheckFramebufferStatus); GCN_GLSTATS_HOOK(glClear);
    GCN_GLSTATS_HOOK(glClearColor); GCN_GLSTATS_HOOK(glColorMask); GCN_GLSTATS_HOOK(glCompileShader);
    GCN_GLSTATS_HOOK(glCopyTexSubImage2D); GCN_GLSTATS_HOOK(glCreateProgram); GCN_GLSTATS_HOOK(glCreateShader);
    GCN_GLSTATS_HOOK(glCullFace); GCN_GLSTATS_HOOK(glDeleteFramebuffers); GCN_GLSTATS_HOOK(glDeleteProgram);
    GCN_GLSTATS_HOOK(glDeleteShader); GCN_GLSTATS_HOOK(glDeleteTextures); GCN_GLSTATS_HOOK(glDepthFunc);
    GCN_GLSTATS_HOOK(glDepthMask); GCN_GLSTATS_HOOK(glDisable); GCN_GLSTATS_HOOK(glDrawArrays);
    GCN_GLSTATS_HOOK(glDrawElements); GCN_GLSTATS_HOOK(glDrawElementsBaseVertex); GCN_GLSTATS_HOOK(glEnable);
    GCN_GLSTATS_HOOK(glEnableVertexAttribArray); GCN_GLSTATS_HOOK(glEndQuery); GCN_GLSTATS_HOOK(glFinish);
    GCN_GLSTATS_HOOK(glFlush); GCN_GLSTATS_HOOK(glFramebufferRenderbuffer); GCN_GLSTATS_HOOK(glFramebufferTexture2D);
    GCN_GLSTATS_HOOK(glGenBuffers); GCN_GLSTATS_HOOK(glGenFramebuffers); GCN_GLSTATS_HOOK(glGenQueries);
    GCN_GLSTATS_HOOK(glGenRenderbuffers); GCN_GLSTATS_HOOK(glGenSamplers); GCN_GLSTATS_HOOK(glGenTextures);
    GCN_GLSTATS_HOOK(glGenVertexArrays); GCN_GLSTATS_HOOK(glGetError); GCN_GLSTATS_HOOK(glGetIntegerv);
    GCN_GLSTATS_HOOK(glGetProgramiv); GCN_GLSTATS_HOOK(glGetShaderiv);
    GCN_GLSTATS_HOOK(glGetUniformLocation); GCN_GLSTATS_HOOK(glGetUniformBlockIndex); GCN_GLSTATS_HOOK(glLinkProgram);
    GCN_GLSTATS_HOOK(glMapBufferRange); GCN_GLSTATS_HOOK(glPixelStorei); GCN_GLSTATS_HOOK(glReadPixels);
    GCN_GLSTATS_HOOK(glRenderbufferStorage); GCN_GLSTATS_HOOK(glSamplerParameterf); GCN_GLSTATS_HOOK(glSamplerParameteri);
    GCN_GLSTATS_HOOK(glScissor); GCN_GLSTATS_HOOK(glShaderSource); GCN_GLSTATS_HOOK(glTexImage2D);
    GCN_GLSTATS_HOOK(glTexParameteri); GCN_GLSTATS_HOOK(glTexSubImage2D); GCN_GLSTATS_HOOK(glUniform1f);
    GCN_GLSTATS_HOOK(glUniform1fv); GCN_GLSTATS_HOOK(glUniform1i); GCN_GLSTATS_HOOK(glUniform1iv);
    GCN_GLSTATS_HOOK(glUniform2f); GCN_GLSTATS_HOOK(glUniform2fv); GCN_GLSTATS_HOOK(glUniform2iv);
    GCN_GLSTATS_HOOK(glUniform3f); GCN_GLSTATS_HOOK(glUniform3fv); GCN_GLSTATS_HOOK(glUniform3iv);
    GCN_GLSTATS_HOOK(glUniform4f); GCN_GLSTATS_HOOK(glUniform4fv); GCN_GLSTATS_HOOK(glUniform4i);
    GCN_GLSTATS_HOOK(glUniform4iv); GCN_GLSTATS_HOOK(glUniform4uiv); GCN_GLSTATS_HOOK(glUniformBlockBinding);
    GCN_GLSTATS_HOOK(glUniformMatrix4fv); GCN_GLSTATS_HOOK(glUnmapBuffer); GCN_GLSTATS_HOOK(glUseProgram);
    GCN_GLSTATS_HOOK(glVertexAttrib4f); GCN_GLSTATS_HOOK(glVertexAttribPointer); GCN_GLSTATS_HOOK(glViewport);
    GCN_GLSTATS_HOOK(glFlushMappedBufferRange); GCN_GLSTATS_HOOK(glFenceSync); GCN_GLSTATS_HOOK(glClientWaitSync);
    GCN_GLSTATS_HOOK(glDeleteSync); GCN_GLSTATS_HOOK(glCopyBufferSubData);
    GCN_GLSTATS_HOOK_EXT(glBindTextures, UnitsFn);
    GCN_GLSTATS_HOOK_EXT(glBindSamplers, UnitsFn);
    GCN_GLSTATS_HOOK_EXT(glBufferStorage, StorageFn);
    GCN_GLSTATS_HOOK_EXT(glBufferStorageEXT, StorageFn);
    for (int i = 0; i < g_nhooks; i++)
        g_is_draw[i] = g_names[i] && (!strcmp(g_names[i], "glDrawElements") || !strcmp(g_names[i], "glDrawElementsBaseVertex") ||
                                      !strcmp(g_names[i], "glDrawArrays"));
#ifdef GCN_GL_ES
    GCN_GLSTATS_HOOK(glClearDepthf); GCN_GLSTATS_HOOK(glInvalidateFramebuffer); GCN_GLSTATS_HOOK(glTexStorage2D);
#else
    GCN_GLSTATS_HOOK(glLogicOp); GCN_GLSTATS_HOOK(glClearDepth); GCN_GLSTATS_HOOK(glGetQueryObjectiv);
#endif
    fprintf(stderr, "[glstats] counting %d GL entry points%s\n", g_nhooks, g_mode == 2 ? ", timed" : "");
}

bool gl_stats_on() { return g_mode != 0; }

void gl_stats_begin() {
    if (!g_mode) return;
    for (int i = 0; i < g_nhooks; i++) {
        g_at_begin.calls[i] = g_calls[i].load(std::memory_order_relaxed);
        g_at_begin.ns[i] = g_ns[i].load(std::memory_order_relaxed);
    }
    g_at_begin.b2b = g_b2b.load(std::memory_order_relaxed);
}

void gl_stats_end(const char* what, uint32_t frame) {
    if (!g_mode) return;
    for (int i = 0; i < g_nhooks; i++) {
        g_sum.calls[i] += g_calls[i].load(std::memory_order_relaxed) - g_at_begin.calls[i];
        g_sum.ns[i] += g_ns[i].load(std::memory_order_relaxed) - g_at_begin.ns[i];
    }
    g_sum.b2b += g_b2b.load(std::memory_order_relaxed) - g_at_begin.b2b;
    if (++g_passes < 64) return;
    uint64_t total = 0, total_ns = 0;
    std::vector<int> order;
    for (int i = 0; i < g_nhooks; i++) {
        total += g_sum.calls[i];
        total_ns += g_sum.ns[i];
        if (g_sum.calls[i]) order.push_back(i);
    }
    std::sort(order.begin(), order.end(), [](int a, int b) { return g_sum.calls[a] > g_sum.calls[b]; });
    const double n = g_passes;
    fprintf(stderr, "[glstats] f%u %s: %.0f calls a pass", frame, what, total / n);
    if (g_mode == 2) fprintf(stderr, ", %.3f ms in them", total_ns / n / 1e6);
    fprintf(stderr, ", %.0f draws straight after a draw (average of %u):", g_sum.b2b / n, g_passes);
    for (int i : order) {
        if (g_mode == 2) fprintf(stderr, " %s %.0f/%.0fus", g_names[i] + 2, g_sum.calls[i] / n, g_sum.ns[i] / n / 1e3);
        else fprintf(stderr, " %s %.0f", g_names[i] + 2, g_sum.calls[i] / n);
    }
    fprintf(stderr, "\n");
    g_sum = {};
    g_passes = 0;
}
#else
static void* gl_stats_proc(const char*) { return nullptr; }
void gl_stats_install() {}
bool gl_stats_on() { return false; }
void gl_stats_begin() {}
void gl_stats_end(const char*, uint32_t) {}
#endif
