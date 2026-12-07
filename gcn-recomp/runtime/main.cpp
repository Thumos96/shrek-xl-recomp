// Entry point and SDL frontend: window, input, audio. The main thread executes GX
// batches produced by the guest thread.
#include "runtime.h"
#include "platform.h"
#include "hw/rvz.h"
#include "input_script.h"
#include "input_log.h"
#include "log_file.h"
#include "input_map.h"
#include "pad_bindings.h"
#include "gx/render_gl.h"
#include "gx/gl.h"
#include "gx/texpack.h"
#include "hw/pad.h"
#include "vr_game.h"
#include "telemetry.h"
#include "record.h"
#include "menu.h"
#include "latency.h"
#ifdef GCN_OPENXR
#include "xr_desktop.h"
#endif
#ifdef _WIN32
// Console app: keep our own main() rather than SDL2main's WinMain shim.
#define SDL_MAIN_HANDLED
#endif
#include <SDL.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
extern "C" __declspec(dllimport) unsigned long __stdcall GetConsoleProcessList(unsigned long* ids, unsigned long count);
#endif

// Started by a double-click, the executable has a console window of its own, which closes
// the moment it exits: a message printed just before would flash past unread. Wait for
// Enter there; from a terminal (the console shared with the shell) return at once.
static void wait_if_own_console() {
#ifdef _WIN32
    unsigned long ids[2];
    if (GetConsoleProcessList(ids, 2) == 1) {
        fprintf(stderr, "\nPress Enter to close this window.");
        (void)getchar();
    }
#endif
}

// The disc a build needs, described for someone who has only the executable: the game,
// its region (the disc ID's fourth letter) and the ID itself.
static std::string wanted_disc() {
    const char* region = nullptr;
    switch (GCN_DISC_ID[3]) {
    case 'E': region = "USA"; break;
    case 'P': region = "Europe"; break;
    case 'J': region = "Japan"; break;
    case 'K': region = "Korea"; break;
    default: break;
    }
    return std::string(GCN_GAME_TITLE) + " (" + (region ? std::string(region) + " version, " : std::string()) +
           "disc ID " GCN_DISC_ID ")";
}

static void image_help(const std::string& problem, const char* exe) {
    std::error_code ec;
    std::filesystem::path dir = std::filesystem::absolute(GCN_IMAGE_DIR, ec);
    const std::string exe_name = std::filesystem::path(exe ? exe : "the game").filename().string();
    fprintf(stderr,
            "\n%s\n\n"
            "This needs your own copy of %s,\n"
            "as an .iso, .ciso or .rvz disc image. Put it in this folder:\n\n"
            "    %s\n\n"
            "and start %s again.\n",
            problem.c_str(), wanted_disc().c_str(), dir.make_preferred().string().c_str(), exe_name.c_str());
}

// What is wrong with `path` as an image of the disc this build was made from (its disc ID,
// from the game project's gcn_add_game), or "" when nothing is.
static std::string image_problem(const char* path) {
    if (!path || !*path || !plat_readable(path)) return "No game image found.";
    PlatFile* f = plat_open_read(path);
    uint8_t hdr[0x60] = {};
    if (!f || !plat_read_at(f, 0, hdr, sizeof(hdr))) return std::string("Cannot read ") + path + ".";
    uint64_t id_at = 0;
    if (!memcmp(hdr, "CISO", 4)) id_at = 0x8000;  // the first block follows the 32 KB header
    else if (!memcmp(hdr, "RVZ\x01", 4) || !memcmp(hdr, "WIA\x01", 4)) {
        // Dolphin's: header 2 follows the 0x48-byte header 1, with the disc's first bytes at 0x10.
        const std::string why = rvz_unsupported(hdr);
        if (!why.empty())
            return std::string(path) + " cannot be read: " + why + ".\n"
                   "Convert it to .iso in Dolphin: right-click the game, Convert File..., format ISO.";
        id_at = 0x58;
    }
    char id[7] = {};
    if (!plat_read_at(f, id_at, id, 6)) return std::string("Cannot read ") + path + ".";
    if (memcmp(id, GCN_DISC_ID, 6) != 0) {
        for (char& ch : id) if (ch && (ch < 32 || ch > 126)) ch = '?';
        return std::string(path) + " is not the right disc: its disc ID is " + id + ".";
    }
    return std::string();
}

// Whether `path` is an image of the disc this build was made from, checked before anything
// starts so that a missing or wrong image gets instructions rather than a fatal error.
static bool image_usable(const char* path, const char* exe) {
    const std::string problem = image_problem(path);
    if (problem.empty()) return true;
    image_help(problem, exe);
    return false;
}

// The same for the first-boot screen, which shows the player what is wrong: the "Cannot
// read" of a path that is not there yet reads better as a request.
static std::string first_boot_check(const char* path) {
    if (!plat_readable(path)) return std::string("There is no file at that path.");
    return image_problem(path);
}

uint32_t boot_load(const char* iso_path);
void debug_dump_threads();
void debug_sampler_start();
bool write_png(const char* path, const uint8_t* rgba, int w, int h);

// ---------------------------------------------------------------------------
// --eye renders through the stereo path into an offscreen target and shows that in the
// window instead of the flat frame: the eye sits where the game's camera is, looking
// straight ahead with a 90 degree field, so a VR change can be looked at here before it
// goes anywhere near a headset. --first-person puts the eye wherever the game project's
// eye hook says (render_set_first_person), on the player's vehicle for a racing game.
// --dump-dir/--dump-every write the eye's frames as PNGs.
// ---------------------------------------------------------------------------
static bool g_eye_mode = false;
static GLuint g_eye_fbo, g_eye_tex, g_eye_depth;
static const int kEyeW = 960, kEyeH = 720;
// The game's VR settings (eye_init), for the eye's planes and the HUD frame's placement.
static VrConfig g_eye_cfg;

static void eye_init() {
    glGenTextures(1, &g_eye_tex);
    glBindTexture(GL_TEXTURE_2D, g_eye_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, kEyeW, kEyeH, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glGenRenderbuffers(1, &g_eye_depth);
    glBindRenderbuffer(GL_RENDERBUFFER, g_eye_depth);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, kEyeW, kEyeH);
    glGenFramebuffers(1, &g_eye_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, g_eye_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_eye_tex, 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, g_eye_depth);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) fatal("eye fbo incomplete");
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    // The game's VR settings as a headset would have them -- its defaults, then ./vr.txt --
    // so the preview shows what the game's hooks do: its world pitch, its depth layers and
    // what its eye filter leaves out.
    const VrConfig& c = g_eye_cfg = vr::load_config(".");
    gx::render_set_world_pitch(c.world_pitch_deg * 3.14159265f / 180.0f);
    gx::render_set_depth_layers(c.background_band, c.foreground_band, c.foreground_scale, c.hud_band, c.hud_band_scale);
    gx::render_set_hud_push(c.hud_push_below, c.hud_push_to);
    gx::render_set_view_space_world(c.view_space_world);
    gx::render_set_eye_filter(vr::game_hooks().eye_filter);
    gx::render_set_vr_morph(1.0f, nullptr);
}

// Column-major, as glUniformMatrix4fv takes them. The view is the identity: the eye is
// wherever the renderer's world transform puts it.
static void eye_matrices(float* proj, float* view, float* hud) {
    const float fov = 1.0f;   // tan(45 deg): a 90 degree vertical field
    const float aspect = (float)kEyeW / (float)kEyeH;
    const float u = g_eye_cfg.units_per_metre;
    const float n = g_eye_cfg.near_m * u, f = g_eye_cfg.far_m * u;
    memset(proj, 0, 16 * sizeof(float));
    proj[0] = 1.0f / (fov * aspect);
    proj[5] = 1.0f / fov;
    proj[10] = -(f + n) / (f - n);
    proj[11] = -1.0f;
    proj[14] = -(2.0f * f * n) / (f - n);
    memset(view, 0, 16 * sizeof(float));
    view[0] = view[5] = view[10] = view[15] = 1.0f;
    gx::render_hud_frame(g_eye_cfg.hud_distance_m * u, fov, g_eye_cfg.hud_scale, g_eye_cfg.hud_height_m * u,
                         g_eye_cfg.hud_pitch_deg * 3.14159265f / 180.0f, hud);
}

static void eye_dump(uint32_t n) {
    std::vector<uint8_t> px((size_t)kEyeW * kEyeH * 4), fl(px.size());
    glBindFramebuffer(GL_READ_FRAMEBUFFER, g_eye_fbo);
    glReadPixels(0, 0, kEyeW, kEyeH, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    const size_t stride = (size_t)kEyeW * 4;
    for (int y = 0; y < kEyeH; y++) memcpy(&fl[y * stride], &px[(size_t)(kEyeH - 1 - y) * stride], stride);
    for (size_t i = 3; i < fl.size(); i += 4) fl[i] = 255;
    char path[512];
    snprintf(path, sizeof(path), "%s/eye_%05u.png", gx::g_dump_dir, n);
    write_png(path, fl.data(), kEyeW, kEyeH);
}

// Stringify, to quote the required GL version in a message without a format argument.
#define GCN_STR_(x) #x
#define GCN_STR(x) GCN_STR_(x)

// ---- Debug > Save logs (log_file.h) ----
static std::string g_log_settings;   // the settings file, quoted in the log's header
static bool g_gl_ready;              // a GL context is current: the graphics card can be named

// The graphics card and driver, as OpenGL names them: printed at every start, and into a log
// started later.
static void print_gpu() {
    const char* vendor = (const char*)glGetString(GL_VENDOR);
    const char* renderer = (const char*)glGetString(GL_RENDERER);
    const char* version = (const char*)glGetString(GL_VERSION);
    fprintf(stderr, "[gpu] %s / %s / OpenGL %s\n", vendor ? vendor : "?", renderer ? renderer : "?",
            version ? version : "?");
}

// Starts the log (when the settings or GCN_SAVE_LOGS ask, or the option is turned on in the
// menu) with a header: what, when, on what host and with which settings. The disc image is
// named without its folder.
void save_logs_begin() {
    if (!log_file_path().empty() || !log_file_start("logs", 20)) return;
    char when[64];
    const time_t now = time(nullptr);
    strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", localtime(&now));
    const long off = plat_utc_offset_seconds();
    fprintf(stderr, "=== %s log, started %s (UTC%c%02ld:%02ld) ===\n", GCN_APP_LABEL, when, off < 0 ? '-' : '+',
            labs(off) / 3600, labs(off) % 3600 / 60);
    fprintf(stderr, "[log] game: %s, disc ID %s\n", GCN_GAME_TITLE, GCN_DISC_ID);
    fprintf(stderr, "[log] host: %s\n", plat_host_info().c_str());
    if (g_gl_ready) print_gpu();
    if (FILE* f = fopen(g_log_settings.c_str(), "r")) {
        fprintf(stderr, "[log] %s:\n", g_log_settings.c_str());
        char line[512];
        while (fgets(line, sizeof(line), f)) {
            if (line[0] == '#' || line[0] == '\n' || !strncmp(line, "image=", 6)) continue;
            const size_t n = strlen(line);
            fprintf(stderr, "    %s%s", line, n && line[n - 1] == '\n' ? "" : "\n");
        }
        fclose(f);
    }
}

static void on_interrupt() {
    // GCN_RAM_DUMP=<path>: the guest RAM at the interrupt, for reading the game's state offline.
    if (const char* path = getenv("GCN_RAM_DUMP")) {
        FILE* f = fopen(path, "wb");
        if (!f) perror("GCN_RAM_DUMP");
        else { fwrite(g_mem, 1, RAM_SIZE, f); fclose(f); fprintf(stderr, "RAM written to %s\n", path); }
    }
    plat_watchdog(2, 2);  // never hang in here (stdio locks may be held by other threads)
    exi_card_sync();
    input_log_end();
    input_map_shutdown();  // a wheel left pushing is a wheel pushing at nobody
    debug_dump_threads();
    plat_exit_now(1);
}

static void on_fault(const void* fault_addr, int code) {
    if (const char* path = getenv("GCN_RAM_DUMP")) {
        if (FILE* f = fopen(path, "wb")) { fwrite(g_mem, 1, RAM_SIZE, f); fclose(f); fprintf(stderr, "RAM written to %s\n", path); }
    }
    uintptr_t a = (uintptr_t)fault_addr;
    if (a >= (uintptr_t)g_mem && a < (uintptr_t)g_mem + 0x40000000)
        fprintf(stderr, "\nFAULT: guest memory access at (addr & 0x3FFFFFFF) = %08lX\n", (unsigned long)(a - (uintptr_t)g_mem));
    else
        fprintf(stderr, "\nFAULT: host address %p (code %d)\n", fault_addr, code);
    plat_watchdog(2, 2);
    exi_card_sync();
    input_log_end();
    input_map_shutdown();
    plat_backtrace_print();
    debug_dump_threads();
    plat_exit_now(1);
}

bool audio_open();

// ---------------------------------------------------------------------------
// Input: keyboard + first game controller -> GC pad 1, through the bindings of the options
// menu's Controls tab (pad_bindings.h), and controls.txt (input_map.h)
// ---------------------------------------------------------------------------
static SDL_GameController* g_ctrl;

// The keyboard, the first game controller and controls.txt, merged into `p`: buttons are
// added, and a stick or trigger is taken over only while it is pushed, so that they can
// share the pad with a headset's controllers (xr_desktop.cpp).
static void merge_desktop_pad(PadState& p) {
    bindings::apply(p, g_ctrl);
    input_map_apply(p);
    // The pad's rumble motor on the gamepad, renewed while it runs.
    static bool rumbling = false;
    const bool motor = pad_motor(0);
    if (g_ctrl && (motor || rumbling)) SDL_GameControllerRumble(g_ctrl, motor ? 0x6000 : 0, motor ? 0xA000 : 0, motor ? 200 : 0);
    rumbling = motor;
}

// The game window, for whether it has the keyboard's focus.
static SDL_Window* g_win;

// The shader thread's context (gx::render_set_shader_context): one that shares the
// renderer's objects, made with its context current and then made current on that thread,
// against the same window, which it never draws to.
static void* shader_context_create() {
    SDL_GLContext cur = SDL_GL_GetCurrentContext();
    SDL_GL_SetAttribute(SDL_GL_SHARE_WITH_CURRENT_CONTEXT, 1);
    SDL_GLContext c = SDL_GL_CreateContext(g_win);
    SDL_GL_SetAttribute(SDL_GL_SHARE_WITH_CURRENT_CONTEXT, 0);
    SDL_GL_MakeCurrent(g_win, cur);
    return c;
}
static bool shader_context_bind(void* c) { return SDL_GL_MakeCurrent(g_win, (SDL_GLContext)c) == 0; }

// The keyboard and controllers count only while the window has focus, as in any other
// game: a pad left in the hand while another window is used would otherwise go on
// playing. GCN_BACKGROUND_INPUT=1 keeps them live, for a wheel or pedals that should not
// stop when another window is clicked. (A headset frontend merges the pad itself and is
// not affected.) The pad stays connected either way.
static bool input_has_focus() {
    static const bool background = getenv("GCN_BACKGROUND_INPUT") && atoi(getenv("GCN_BACKGROUND_INPUT"));
    return background || !g_win || (SDL_GetWindowFlags(g_win) & SDL_WINDOW_INPUT_FOCUS);
}

static void update_pad() {
    PadState p;
    p.connected = true;
    // The options menu takes the keyboard and leaves the game a pad with nothing pressed.
    const bool menu_open = menu::is_open();
    if (input_has_focus() && !menu_open) merge_desktop_pad(p);
    else if (g_ctrl) SDL_GameControllerRumble(g_ctrl, 0, 0, 0);
    // Buttons held as the menu closes -- the controller's Back+Start that closed it, a press
    // that was the menu's -- reach the game only once let go: a Start still held would
    // pause it.
    static bool was_open = false;
    static uint16_t held_at_close = 0;
    if (was_open && !menu_open) held_at_close = p.buttons;
    held_at_close &= p.buttons;
    p.buttons &= (uint16_t)~held_at_close;
    was_open = menu_open;
    input_script_apply(p);
    lat::press_sample(p.buttons);
    lat::sample_tick();
    pad_set_state(0, p);
}

static void open_controller(int device_index) {
    g_ctrl = SDL_GameControllerOpen(device_index);
    bindings::set_controller(g_ctrl);
    if (g_ctrl) fprintf(stderr, "[input] controller: %s\n", SDL_GameControllerName(g_ctrl));
}

// The window's events. False once the user has asked to quit.
static bool pump_events() {
    SDL_Event e;
    bool running = true;
    while (SDL_PollEvent(&e)) {
        if (menu::event(e)) continue;   // the options menu's keys, and its input while open
        if (e.type == SDL_CONTROLLERBUTTONDOWN || (e.type == SDL_KEYDOWN && !e.key.repeat)) lat::press_event();
        input_map_event(e);
        if (e.type == SDL_QUIT) running = false;
        // A device controls.txt binds is the file's alone.
        else if (e.type == SDL_CONTROLLERDEVICEADDED && !g_ctrl && !input_map_binds_index(e.cdevice.which)) {
            open_controller(e.cdevice.which);
        }
        // The game's controller unplugged: another one plugged in takes over, and if there
        // is none, the next to arrive does (the same one plugged back in). Until 2026-11-23
        // the closed one was kept, so a pad plugged back in was not opened again.
        else if (e.type == SDL_CONTROLLERDEVICEREMOVED && g_ctrl &&
                 e.cdevice.which == SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(g_ctrl))) {
            fprintf(stderr, "[input] controller removed: %s\n", SDL_GameControllerName(g_ctrl));
            SDL_GameControllerClose(g_ctrl);
            g_ctrl = nullptr;
            bindings::set_controller(nullptr);
            for (int i = 0; i < SDL_NumJoysticks() && !g_ctrl; i++)
                if (SDL_IsGameController(i) && !input_map_binds_index(i) &&
                    SDL_JoystickGetDeviceInstanceID(i) != e.cdevice.which)
                    open_controller(i);
        }
        else if (e.type == SDL_KEYDOWN && e.key.keysym.scancode == SDL_SCANCODE_ESCAPE) running = false;
        // F9: a mark in the input log, for finding a moment of the run in it afterwards.
        else if (e.type == SDL_KEYDOWN && !e.key.repeat && e.key.keysym.scancode == SDL_SCANCODE_F9) input_log_mark();
    }
    return running;
}

// GCN_LATENCY (latency.h): when the GPU finished each frame, from a timestamp query read
// back a few frames later and put on the CPU's clock, and a check of a 128x72 copy of the
// picture, read back as late through a pixel buffer, by which the first frame a press
// changed is found. Neither waits for the GPU unless eight frames are outstanding.
#ifndef GCN_GL_ES
struct LatencyGl {
    static constexpr int kN = 8, kW = 128, kH = 72;
    GLuint q[kN] = {}, pbo[kN] = {}, fbo = 0, rb = 0;
    uint32_t frame[kN] = {};
    uint32_t head = 0, tail = 0;
    int64_t gpu_to_cpu_us = 0;
    void init() {
        glGenQueries(kN, q);
        glGenBuffers(kN, pbo);
        for (int i = 0; i < kN; i++) {
            glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo[i]);
            glBufferData(GL_PIXEL_PACK_BUFFER, kW * kH * 4, nullptr, GL_STREAM_READ);
        }
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        glGenRenderbuffers(1, &rb);
        glBindRenderbuffer(GL_RENDERBUFFER, rb);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, kW, kH);
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        GLint64 g = 0;
        glGetInteger64v(GL_TIMESTAMP, &g);
        gpu_to_cpu_us = (int64_t)lat::now_us() - g / 1000;
    }
    // After the frame's rendering into the window, before the menu goes over it.
    void after_render(uint32_t n, int dw, int dh) {
        if (!fbo) init();
        if (head - tail == kN) collect(true);
        const int i = head % kN;
        glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo);
        const GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);   // a blit is scissored
        glDisable(GL_SCISSOR_TEST);
        glBlitFramebuffer(0, 0, dw, dh, 0, 0, kW, kH, GL_COLOR_BUFFER_BIT, GL_LINEAR);
        if (scissor) glEnable(GL_SCISSOR_TEST);
        static bool said;
        if (!said) {
            said = true;
            if (const GLenum err = glGetError()) fprintf(stderr, "[latency] the picture's readback failed: GL error %04x\n", err);
        }
        glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo[i]);
        glReadPixels(0, 0, kW, kH, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        glQueryCounter(q[i], GL_TIMESTAMP);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        frame[i] = n;
        head++;
    }
    void collect(bool wait) {
        while (tail != head) {
            const int i = tail % kN;
            if (!wait) {
                GLint avail = 0;
                glGetQueryObjectiv(q[i], GL_QUERY_RESULT_AVAILABLE, &avail);
                if (!avail) break;
            }
            wait = false;
            GLuint64 t = 0;
            glGetQueryObjectui64v(q[i], GL_QUERY_RESULT, &t);
            lat::frame(frame[i], lat::GpuDone, (uint64_t)((int64_t)(t / 1000) + gpu_to_cpu_us));
            glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo[i]);
            const uint8_t* p = (const uint8_t*)glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, kW * kH * 4, GL_MAP_READ_BIT);
            uint64_t h = 1469598103934665603ull;
            if (p) for (int k = 0; k < kW * kH * 4; k++) h = (h ^ p[k]) * 1099511628211ull;
            glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
            glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
            lat::frame_hash(frame[i], h);
            tail++;
        }
    }
};
#endif

// ---------------------------------------------------------------------------
int main(int argc, char** argv) {
    // The game resetting the console starts it again in this process, in the same window
    // (set_restart_in_process). GCN_RESTART=relaunch starts a fresh process instead, as a
    // power cycle would -- except in a replay, which would only replay itself from the
    // start again.
    set_restart_in_process(true);
    static char** s_argv = argv;
    set_reset_handler([](uint32_t, uint32_t) {
        if (input_replay_active()) return;
        plat_relaunch(s_argv);
    });
    // settings.ini in the working directory, beside controls.txt and saves/;
    // GCN_SETTINGS=<file> another, for this run.
    const char* settings_path = getenv("GCN_SETTINGS") ? getenv("GCN_SETTINGS") : "settings.ini";
    // Default: the image the player chose on the first-boot screen (menu.h), else the one the
    // build was configured with, else the first image in the game project's image folder,
    // else in ./rom.
    std::string iso_default = menu::saved_image(settings_path);
    if (!plat_readable(iso_default.c_str())) iso_default = GCN_DEFAULT_ISO;
    for (const char* dir : {GCN_IMAGE_DIR, "rom"})
        for (const char* ext : {".iso", ".ciso", ".rvz", ".wia"})
            if (!plat_readable(iso_default.c_str())) iso_default = plat_find_file(dir, ext);
    const char* iso = iso_default.c_str();
    bool headless = false, hidden = false, first_person = false, fast = false, vr = false;
    int input_log = -1;   // -1: as Debug > Save input logs and GCN_SAVE_INPUT_LOGS say
    bool iso_given = false;
    std::string input_log_dir, replay_dir;
    // --record=<file>[ --record-size=WxH]: a movie of the window with the game's audio (record.h).
    const char* record_to = nullptr;
    int record_w = 2560, record_h = 1440;
    const char* controls = "controls.txt";
    bool test_ffb = false;
    // --telemetry[=host:port]: the game's motion to a motion platform (telemetry.h).
    const char* telemetry_to = getenv("GCN_TELEMETRY");
    int scale = 2;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--log-all")) for (auto& e : g_log_enabled) e = true;
        else if (!strncmp(argv[i], "--log=", 6)) {
            if (!log_enable_list(argv[i] + 6)) { fprintf(stderr, "--log: unknown category in %s (cpu,os,hw,dvd,gx,vi,si,exi,dsp,ai,thr)\n", argv[i] + 6); return 1; }
        }
        else if (!strcmp(argv[i], "--eye")) g_eye_mode = true;
        else if (!strcmp(argv[i], "--vr")) vr = true;
        else if (!strcmp(argv[i], "--list-controls")) return input_map_probe();
        else if (!strcmp(argv[i], "--test-ffb")) test_ffb = true;
        else if (!strncmp(argv[i], "--controls=", 11)) controls = argv[i] + 11;
        else if (!strcmp(argv[i], "--telemetry")) telemetry_to = "";
        else if (!strncmp(argv[i], "--telemetry=", 12)) telemetry_to = argv[i] + 12;
        else if (!strcmp(argv[i], "--first-person")) first_person = true;
        else if (!strcmp(argv[i], "--no-input-log")) input_log = 0;
        else if (!strncmp(argv[i], "--input-log=", 12)) { input_log_dir = argv[i] + 12; input_log = 1; }
        else if (!strncmp(argv[i], "--replay=", 9)) replay_dir = argv[i] + 9;
        else if (!strcmp(argv[i], "--sample")) debug_sampler_start();
        else if (!strcmp(argv[i], "--no-music")) { void audio_mute_music(bool); audio_mute_music(true); }
        else if (!strncmp(argv[i], "--record=", 9)) record_to = argv[i] + 9;
        else if (!strncmp(argv[i], "--record-size=", 14)) sscanf(argv[i] + 14, "%dx%d", &record_w, &record_h);
        else if (!strcmp(argv[i], "--headless")) headless = true;
        else if (!strcmp(argv[i], "--hidden")) hidden = true;
        else if (!strcmp(argv[i], "--fast")) fast = true;
        else if (!strcmp(argv[i], "--cull-swap")) gx::g_cull_swap = true;
        else if (!strncmp(argv[i], "--scale=", 8)) scale = atoi(argv[i] + 8);
        else if (!strncmp(argv[i], "--dump-dir=", 11)) gx::g_dump_dir = argv[i] + 11;
        else if (!strncmp(argv[i], "--dump-every=", 13)) gx::g_dump_every = atoi(argv[i] + 13);
        else if (argv[i][0] != '-') {
            iso = argv[i];
            iso_given = true;
        }
    }
    if (test_ffb) return input_map_test_ffb(controls);
    plat_install_crash_handlers(on_interrupt, on_fault);
    // Debug > Save logs (off by default); GCN_SAVE_LOGS=1 or 0 overrides it for the run. Started
    // before the disc is checked, so that a log of a failed start says why.
    g_log_settings = settings_path;
    {
        const char* e = getenv("GCN_SAVE_LOGS");
        if (e && *e ? atoi(e) != 0 : menu::saved_logs(settings_path)) save_logs_begin();
    }
    if (record_to && !record::start(record_to, record_w, record_h, 60)) return 1;
    if (telemetry_to && !telemetry::configure(telemetry_to)) {
        fprintf(stderr, "--telemetry: could not set up the telemetry socket\n");
        return 1;
    }
#ifndef GCN_OPENXR
    if (vr) {
        fprintf(stderr, "--vr: this build has no OpenXR frontend (GCN_OPENXR is off, or this platform has none).\n");
        return 1;
    }
#endif

    // The first launch (no settings file yet), or no disc where one is looked for and none
    // named: the first-boot screen (menu::first_boot) in the window, before the game starts,
    // where the player picks the disc and a preset. Not in a run with no one at it -- a
    // replay, --hidden, --headless, --vr, a recording. GCN_FIRST_BOOT=1 shows it anyway (not
    // headless), =0 never.
    bool first_boot = !iso_given && (!plat_readable(settings_path) || !image_problem(iso).empty());
    if (headless || hidden || vr || record_to || !replay_dir.empty()) first_boot = false;
    if (const char* e = getenv("GCN_FIRST_BOOT")) first_boot = atoi(e) != 0 && !headless;
    if (!first_boot && !image_usable(iso, argv[0])) {
        wait_if_own_console();
        return 1;
    }
    mem_init();
    timing_init();
    if (fast) clock_set_scale(0);  // run as fast as the host allows; the game sees 60 Hz regardless
    input_script_init();

    // A run can record what the guest read from the controller, so that a route to
    // wherever something went wrong can be played back with --replay=<dir>. See
    // input_log.h. Whether it does is the options menu's Debug > Save input logs (off by
    // default); GCN_SAVE_INPUT_LOGS=1 or 0 overrides that for the run, and --no-input-log and
    // --input-log=<dir> (which names the directory) override both. The memory card is
    // snapshotted into the log, and a replay runs on a scratch copy of that snapshot
    // rather than the real card; a replay plays whether or not the run logs.
    std::string replay_card;
    if (!replay_dir.empty()) {
        if (!input_replay_load(replay_dir, replay_card)) return 1;
        if (!replay_card.empty()) g_memcard_path = replay_card.c_str();
        // A log started at a restart in the process (input_log_restart): the run boots from
        // the RAM the restart began with, which the log holds, and its clock starts where
        // the recording's was.
        const std::string ram = replay_dir + "/restart_ram.bin";
        if (plat_readable(ram.c_str())) {
            restart_ram_use(ram);
            fprintf(stderr, "[input] the replay starts from %s\n", ram.c_str());
        }
        uint64_t count, ticks;
        if (input_replay_restart_point(count, ticks)) clock_set_point(count, ticks);
    }
    if (input_log < 0) {
        const char* e = getenv("GCN_SAVE_INPUT_LOGS");
        input_log = e && *e ? atoi(e) != 0 : menu::saved_input_logs(settings_path);
    }
    input_log_configure(input_log != 0, "saves/inputs", replay_card.empty() ? "saves/memcard_a.raw" : replay_card);
    if (input_log) {
        if (input_log_dir.empty()) {
            char stamp[64];
            time_t now = time(nullptr);
            strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", localtime(&now));
            input_log_dir = std::string("saves/inputs/") + stamp;
        }
        input_log_start(input_log_dir, replay_card.empty() ? "saves/memcard_a.raw" : replay_card);
    }

    if (headless) {
        uint32_t entry = boot_load(iso);
        threads_start_boot(entry);
        for (;;) {
            PadState p;
            p.connected = true;
            input_script_apply(p);
            pad_set_state(0, p);
            auto b = gx::take_batch(5);  // discard
            (void)b;
        }
    }

#ifdef _WIN32
    SDL_SetMainReady();
#endif
    // Joysticks are read without the window's focus: in --vr the headset has it, and a
    // wheel or pedals have no reason to stop when another window is clicked.
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER | SDL_INIT_HAPTIC) != 0) fatal("SDL_Init: %s", SDL_GetError());
    input_map_load(controls);
    // The Controls tab's bindings, here rather than in menu::init: --vr reads the pad without
    // the menu.
    menu::load_controls(settings_path);
    const bool gl_debug = getenv("GCN_GL_DEBUG") != nullptr;
#ifdef GCN_GL_ES
    // The <name>_gles test build (CMakeLists.txt): the desktop driver's ES context.
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, gl_debug ? SDL_GL_CONTEXT_DEBUG_FLAG : 0);
#else
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, SDL_GL_CONTEXT_FORWARD_COMPATIBLE_FLAG |
                                                  (gl_debug ? SDL_GL_CONTEXT_DEBUG_FLAG : 0));
#endif
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_Window* win = SDL_CreateWindow(GCN_APP_LABEL, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                       1280, 960, SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI |
                                       (hidden ? SDL_WINDOW_HIDDEN : 0));
    if (!win) fatal("SDL_CreateWindow: %s", SDL_GetError());
    g_win = win;
    // Ask for the newest core profile first: the renderer needs only GCN_GL_MAJOR.MINOR, but an
    // OpenXR runtime may want more of the context it shares (Meta's wants 4.0), and drivers
    // hand back exactly the version asked for.
    SDL_GLContext ctx = nullptr;
#ifdef GCN_GL_ES
    static const int kTry[][2] = {{GCN_GL_MAJOR, GCN_GL_MINOR}};
#else
    // 3.3 last, the renderer's own minimum: a driver with no 4.x core profile (an older
    // Intel or Mesa one) still runs it, without the optional features (render_gl.cpp).
    static const int kTry[][2] = {{4, 6}, {4, 5}, {4, 3}, {4, 1}, {4, 0}, {3, 3}};
#endif
    for (const auto& v : kTry) {
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, v[0]);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, v[1]);
        if ((ctx = SDL_GL_CreateContext(win))) break;
    }
    if (!ctx) {
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, GCN_GL_MAJOR);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, GCN_GL_MINOR);
        ctx = SDL_GL_CreateContext(win);
    }
    static const char* kGLHelp =
        "  The renderer needs an OpenGL " GCN_STR(GCN_GL_MAJOR) "." GCN_STR(GCN_GL_MINOR)
        " core profile. If this host only\n"
        "  offers legacy OpenGL (\"GDI Generic\" 1.1, typical for a VM with no GL driver),\n"
        "  install a GL implementation that provides it -- see docs/dev/graphics.md.";
    if (!ctx) fatal("SDL_GL_CreateContext: %s\n%s", SDL_GetError(), kGLHelp);
    SDL_GL_SetSwapInterval(0);
    // A legacy driver still "loads": it resolves the GL 1.1 exports and leaves every
    // 2.0+ entry point null, so check the version before handing off to the renderer.
    int glver = gl_load_with(SDL_GL_GetProcAddress);
    if (glver < GCN_GL_VERSION_MIN) {
        fatal("OpenGL %d.%d is too old (got \"%s\" / \"%s\")\n%s",
              glver / 10, glver % 10, glGetString(GL_VERSION) ? (const char*)glGetString(GL_VERSION) : "?",
              glGetString(GL_RENDERER) ? (const char*)glGetString(GL_RENDERER) : "?", kGLHelp);
    }
    g_gl_ready = true;
    print_gpu();
    if (gl_debug) gl_debug_enable(SDL_GL_GetProcAddress);
    // Beside the memory card: both are state this machine accumulates for this game.
    plat_make_dirs("saves");
    gx::render_set_shader_cache("saves/shaders.bin");
#ifdef GCN_OPENXR
    // --vr: the headset takes over from here, the window staying up as a mirror.
    if (vr) {
        const int rc = xr_desktop_main({win, pump_events, merge_desktop_pad}, iso);
        record::finish();
        exi_card_sync();
        input_log_end();
        input_map_shutdown();
        threads_request_quit();
        plat_exit_now(rc);
    }
#endif
    // The options menu's shader settings (Graphics tab), which render_init starts with. The
    // cache is built once the menu is up, with its progress in the window (compile_shaders).
    {
        const menu::ShaderSettings ss = menu::shader_settings(settings_path);
        gx::render_set_shader_mode(ss.mode);
        gx::render_set_shader_precompile(ss.at_start);
        gx::render_set_shader_all_msaa(ss.all_msaa);
        gx::render_set_shader_cache_deferred(true);
    }
    gx::render_set_shader_context(shader_context_create, shader_context_bind);
    gx::render_init(scale);
    menu::init(win, ctx, settings_path, scale);
    if (first_boot) {
        std::string chosen = iso;
        if (!menu::first_boot(chosen, {GCN_GAME_TITLE, wanted_disc(), first_boot_check})) {
            exi_card_sync();
            input_log_end();
            menu::shutdown();
            plat_exit_now(0);
        }
        iso_default = chosen;
        iso = iso_default.c_str();
        if (!image_usable(iso, argv[0])) return 1;
    }
    gx::render_set_progress_hook(menu::shader_progress);
    if (!menu::compile_shaders()) {
        exi_card_sync();
        input_log_end();
        menu::shutdown();
        plat_exit_now(0);
    }
    host_profile_start();   // GCN_PROFILE (diagnostics.md, "Measuring the guest")
    if (g_eye_mode) eye_init();
    if (first_person) gx::render_set_first_person(true);
    if (gx::g_dump_dir) plat_make_dirs(gx::g_dump_dir);

    audio_open();

    if (!log_file_path().empty())
        fprintf(stderr, "[log] booting %s\n", std::filesystem::path(iso).filename().string().c_str());
    uint32_t entry = boot_load(iso);
    threads_start_boot(entry);

    bool running = true;
    uint32_t frames = 0;
    const float theater_stereo_m = getenv("GCN_THEATER_STEREO") ? (float)atof(getenv("GCN_THEATER_STEREO")) : 0.0f;
    auto t0 = std::chrono::steady_clock::now();
    while (running) {
        running = pump_events();
        update_pad();
        int dw, dh;
        SDL_GL_GetDrawableSize(win, &dw, &dh);
        gx::render_set_window_size(dw, dh);
        // The pad is set once a turn of this loop, and a press waits for it on average half a
        // turn: with nothing to draw, a turn is this wait, so it is short. Until 2026-11-24 it
        // was 4 ms (docs/diagnostics.md, "Input latency"). GCN_RENDER_WAIT_MS=<n> sets it.
        static const int wait_ms = getenv("GCN_RENDER_WAIT_MS") ? std::max(0, atoi(getenv("GCN_RENDER_WAIT_MS"))) : 1;
        auto b = gx::take_batch(wait_ms);
        if (!b) {
            // Nothing from GX: a frame the CPU drew itself, if there is one (a movie).
            if (!g_eye_mode && gx::render_present_cpu_xfb()) {
                glBindFramebuffer(GL_FRAMEBUFFER, 0);
                menu::draw();
                SDL_GL_SwapWindow(win);
            }
            continue;
        }
        // GCN_STEREOLOG=1: what the game's stereo hook (vr_game.h) would have a headset
        // show, whenever the answer changes, numbered as the frame dumps are.
        static const bool stereolog = getenv("GCN_STEREOLOG") != nullptr;
        if (stereolog && vr::game_hooks().wants_stereo) {
            static int last = -1;
            const int want = vr::game_hooks().wants_stereo(*b) ? 1 : 0;
            if (want != last) {
                last = want;
                fprintf(stderr, "[stereo] frame %u: %s\n", gx::present_count(), want ? "stereo" : "theater");
            }
        }
        bool presented;
        const uint32_t lat_n = b->lat_frame;
        lat::frame(lat_n, lat::Taken);
        if (g_eye_mode) {
            float P[16], V[16], H[16];
            eye_matrices(P, V, H);
            gx::render_set_vr_eye(P, V, H);
            presented = gx::render_execute_eye(*b, g_eye_fbo, kEyeW, kEyeH, true);
            static uint32_t eye_frames = 0;
            eye_frames++;
            if (gx::g_dump_dir && gx::g_dump_every && eye_frames % gx::g_dump_every == 0) eye_dump(eye_frames);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, g_eye_fbo);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
            glBlitFramebuffer(0, 0, kEyeW, kEyeH, 0, 0, dw, dh, GL_COLOR_BUFFER_BIT, GL_LINEAR);
        } else if (theater_stereo_m > 0.0f &&
                   (!vr::game_hooks().wants_panel_pair || vr::game_hooks().wants_panel_pair(*b))) {
            // GCN_THEATER_STEREO=<metres>: the flat frame as the stereo pair a headset
            // would hang on its panel, the eyes that far apart; the window shows the right
            // eye's, and the frame dumps come in pairs (_l, _r). The panel is the headset
            // frontend's, 3.2 m wide (kQuadW there), in the game's units. A frame the game
            // wants flat (wants_panel_pair) is drawn flat, as the headset does.
            static const float u = [] {
                VrConfig d;
                if (vr::game_hooks().config_defaults) vr::game_hooks().config_defaults(d);
                gx::render_set_panel_band(d.panel_band);
                return d.units_per_metre;
            }();
            presented = gx::render_execute_stereo_pair(*b, 0, 0, theater_stereo_m * u, 3.2f * u);
        } else {
            const auto t_frame = std::chrono::steady_clock::now();
            // GCN_GPUTIME=1: the GPU's time for each frame's rendering (a GL timer query
            // around render_execute, read back a few frames later so as not to wait for it),
            // averaged every two seconds. Desktop GL only (GL ES has the query in
            // EXT_disjoint_timer_query).
#ifndef GCN_GL_ES
            static const bool gputime = getenv("GCN_GPUTIME") != nullptr;
            static GLuint gq[8];
            static uint32_t gq_head = 0, gq_tail = 0, gq_n = 0;
            static double gq_ms = 0.0;
            static auto gq_t0 = std::chrono::steady_clock::now();
            if (gputime) {
                if (!gq[0]) glGenQueries(8, gq);
                while (gq_tail != gq_head) {
                    GLint avail = 0;
                    glGetQueryObjectiv(gq[gq_tail % 8], GL_QUERY_RESULT_AVAILABLE, &avail);
                    if (!avail && gq_head - gq_tail < 8) break;
                    GLuint64 ns = 0;
                    glGetQueryObjectui64v(gq[gq_tail % 8], GL_QUERY_RESULT, &ns);
                    gq_ms += ns / 1e6;
                    gq_n++;
                    gq_tail++;
                }
                if (std::chrono::duration<double>(t_frame - gq_t0).count() >= 2.0 && gq_n) {
                    fprintf(stderr, "[gpu] %u frames, %.3f ms a frame\n", gq_n, gq_ms / gq_n);
                    gq_ms = 0.0;
                    gq_n = 0;
                    gq_t0 = t_frame;
                }
                glBeginQuery(GL_TIME_ELAPSED, gq[gq_head % 8]);
            }
#endif
            presented = gx::render_execute(*b);
#ifndef GCN_GL_ES
            if (gputime) {
                glEndQuery(GL_TIME_ELAPSED);
                gq_head++;
            }
            static LatencyGl latgl;
            if (lat::on()) {
                latgl.collect(false);
                if (presented) {
                    lat::frame(lat_n, lat::Rendered);
                    latgl.after_render(lat_n, dw, dh);
                }
            }
#endif
            // A frame the renderer took more than 50 ms over gets a [stall] line saying why.
            gx::render_report_frame("flat", std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_frame).count());
        }
        if (presented) {
            // macOS (GL on Metal) only presents correctly with the window framebuffer bound.
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            if (record::active()) {
                int rw, rh;
                SDL_GL_GetDrawableSize(win, &rw, &rh);
                record::frame(0, rw, rh);
            }
            menu::draw();
            lat::frame(lat_n, lat::Swap0);
            SDL_GL_SwapWindow(win);
            lat::frame(lat_n, lat::Swap1);
            if (lat_n > 16) lat::flush(lat_n - 16);
            frames++;
            // GCN_CRASH_AT=<frame>[,abort]: crash on purpose at that presented frame, with a
            // write to address 0 or with abort(), to check the crash report and the log.
            // Counted apart from `frames`, which the title's fps resets every two seconds.
            static const char* crash_at = getenv("GCN_CRASH_AT");
            static uint32_t crash_count = 0;
            if (crash_at && ++crash_count == (uint32_t)atoi(crash_at)) {
                fprintf(stderr, "[test] GCN_CRASH_AT: crashing at frame %u\n", crash_count);
                if (strstr(crash_at, "abort")) abort();
                *(volatile int*)(uintptr_t)0 = 0;
            }
            auto now = std::chrono::steady_clock::now();
            double secs = std::chrono::duration<double>(now - t0).count();
            if (secs >= 2.0) {
                char title[128];
                snprintf(title, sizeof(title), GCN_APP_LABEL " - %.1f fps", frames / secs);
                SDL_SetWindowTitle(win, title);
                frames = 0;
                t0 = now;
            }
        }
    }
    record::finish();
    host_profile_dump();
    exi_card_sync();
    input_log_end();
    gx::texpack_finish();   // the texture dumps still being written
    input_map_shutdown();
    threads_request_quit();
    plat_exit_now(0);
}
