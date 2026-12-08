// The desktop's options menu (menu.h).
#define SDL_MAIN_HANDLED
#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commdlg.h>
#endif
#include <SDL.h>
#ifdef _WIN32
// For the file dialog's owner window only. Elsewhere it brings in X11's headers, whose
// `None` macro breaks pad_bindings.h's enum.
#include <SDL_syswm.h>
#endif
#include "menu.h"
#include "runtime.h"
#include "input_log.h"
#include "log_file.h"
#include "pad_bindings.h"
#include "gx/render.h"
#include "gx/render_gl.h"
#include "gx/gl.h"
#include "gx/texpack.h"
#include <imgui.h>
#include <imgui_impl_opengl3.h>
#include <imgui_impl_sdl2.h>
#include <cstdio>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

// The surround decoder (audio.cpp) and the device that plays it (audio_sdl.cpp).
void audio_set_surround(bool on);
void save_logs_begin();   // main.cpp: Debug > Save logs turned on during the run
bool audio_reopen();
// png.cpp. Declared out here: declared inside a function in the namespace below, it names
// menu::(anonymous)::write_png, which MSVC let link to this one and Clang/GCC do not.
bool write_png(const char* path, const uint8_t* rgba, int w, int h);

namespace menu {
namespace {

enum WindowMode { kWindowed, kBorderless, kFullscreen };
const char* const kWindowModeNames[] = {"windowed", "borderless", "fullscreen"};

struct Settings {
    int window_mode = kWindowed;
    int scale = 0;   // internal resolution, a multiple of 640x480; 0 = as the frontend chose
    bool vsync = false;
    bool show_fps = false;
    int aspect = 0;         // kAspects
    int cpu = 0;            // emulated CPU speed: an index into kCpuScales
    int refresh_hz = 60;    // the VI's retrace rate, 60 (the console's 59.94) to 360
    bool unlimited = false; // the retrace rate taken far past any display's (kUnlimitedHz)
    bool ppl = false;       // per-pixel lighting
    int aa = 0;             // anti-aliasing: 0 off, 1 FXAA
    int lighting = 0;       // kLighting: the game's shading, or flat lighting
    bool rush = false;      // late frames shown at once (vi_set_rush)
    int shaders = 1;        // kShaderModes: shader compilation (gx::render_set_shader_mode)
    bool shaders_at_start = true;   // the cache's programs built before the game starts
    bool shaders_all_msaa = false;  // and warmed at every MSAA level, not only the one set
    int aniso = 0;          // anisotropic filtering: an index into kAnisoLevels
    int msaa = 0;           // MSAA on the EFB: an index into kMsaaLevels
    // Texture packs (gx::texpack_set): dump the game's textures, load custom ones, and
    // read all of a pack at the start rather than each texture when it is first drawn.
    bool dump_textures = false;
    bool load_textures = false;
    bool prefetch_textures = false;
    int surround = 0;       // kSurroundNames: the output as it is, or through the decoder
    // Debug: input logs and their snapshots written (input_log_configure). Read before the
    // start by the frontend (saved_input_logs); a change applies at once.
    bool input_logs = false;
    // Debug: what the game prints, and a crash report, written to logs/ (log_file.h). Read
    // before the start (saved_logs); turned on, it starts at once, and turned off, it ends
    // with the run.
    bool save_logs = false;
};
void apply_texpack(const Settings& s) { gx::texpack_set(s.dump_textures, s.load_textures, s.prefetch_textures); }
// Surround: the game's stereo as it is, or decoded to 5.1 by the Pro Logic II style decoder
// (audio.cpp), which a stereo device hears mixed back down. As settings.ini spells it.
const char* const kSurroundNames[] = {"off", "pro_logic_ii"};
void apply_surround(const Settings& s, bool reopen) {
    audio_set_surround(s.surround == 1);
    if (reopen) audio_reopen();
}
// Anisotropic filtering (gx::render_set_anisotropy), and as settings.ini spells it.
const int kAnisoLevels[] = {1, 2, 4, 8, 16};
const char* const kAnisoNames[] = {"off", "2x", "4x", "8x", "16x"};
const int kNumAniso = 5;
// MSAA on the EFB (gx::render_set_msaa), and as settings.ini spells it.
const int kMsaaLevels[] = {1, 2, 4, 8};
const char* const kMsaaNames[] = {"off", "2x", "4x", "8x"};
const int kNumMsaa = 4;
// Settings added after a settings.ini may have been saved. A file without one takes the
// value of the preset it matches in everything else (load_newer_keys), so that a file saved
// under a preset still reads as that preset rather than Custom. A game's switches count as
// well: every one is saved, so a file that lacks one is older than it.
const char* const kNewerKeys[] = {"graphics.anisotropic_filtering", "graphics.msaa"};
// Shader compilation (gx::render_set_shader_mode), as settings.ini spells it.
const char* const kShaderModes[] = {"synchronous", "hybrid", "exclusive"};
// Lighting. Flat lighting turns shading off (gx::set_shading) and counts every light at the
// middle of its range (gx::set_flat_light_level), between a surface's lit and unlit side.
enum Lighting { kShaded, kFlat };
const char* const kLightingNames[] = {"shaded", "flat"};
void apply_lighting(int l) {
    gx::set_shading(l == kShaded);
    gx::set_flat_light_level(l == kFlat ? 0.5f : 1.0f);
}
const double kCpuScales[] = {1.0, 1.5, 2.0, 3.0, 4.0, 8.0};
const int kNumCpuScales = 6;
// The refresh rate (vi_set_rate_scale). 60 is the console's 59.94. Unlimited is a rate no
// frame keeps up with, so that with late frames shown at once (vi_set_rush) every frame is
// shown when it is done: the game runs as fast as the PC does.
const int kMinHz = 60, kMaxHz = 360;
const double kUnlimitedHz = 1000.0;
// The picture's shape. The wide ones are the renderer's widescreen (gx::set_widescreen):
// more of the world at the sides, the HUD kept 4:3 in the middle. The last stretches the
// 4:3 picture to whatever shape the window is.
struct Aspect {
    const char* key;    // in settings.ini
    double ratio;       // 0: stretched to the window
};
const Aspect kAspects[] = {{"4:3", 4.0 / 3.0}, {"16:9", 16.0 / 9.0}, {"16:10", 16.0 / 10.0}, {"21:9", 21.0 / 9.0}, {"stretch", 0.0}};
const int kNumAspects = 5;
const int kStretch = 4;

SDL_Window* g_win;
std::string g_path;
Settings g_set;
void apply_refresh() {
    const double hz = g_set.unlimited ? kUnlimitedHz : g_set.refresh_hz <= kMinHz ? 59.94 : (double)g_set.refresh_hz;
    vi_set_rate_scale(hz / 59.94);
}
bool g_open, g_ready;
int g_applied_scale;
// The FPS counter: presented frames over the last half second.
Uint64 g_fps_t0;
int g_fps_frames;
float g_fps;

// settings.ini: "[section]" lines and "key=value" lines, kept as "section.key".
std::map<std::string, std::string> load_ini(const std::string& path) {
    std::map<std::string, std::string> out;
    FILE* f = fopen(path.c_str(), "r");
    if (!f) return out;
    char line[512];
    std::string section;
    while (fgets(line, sizeof(line), f)) {
        std::string s = line;
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
        size_t b = s.find_first_not_of(" \t");
        if (b == std::string::npos || s[b] == '#' || s[b] == ';') continue;
        s = s.substr(b);
        if (s[0] == '[') {
            section = s.substr(1, s.find(']') - 1);
            continue;
        }
        size_t eq = s.find('=');
        if (eq == std::string::npos) continue;
        std::string k = s.substr(0, eq), v = s.substr(eq + 1);
        while (!k.empty() && k.back() == ' ') k.pop_back();
        while (!v.empty() && v.front() == ' ') v.erase(0, 1);
        out[section + "." + k] = v;
    }
    fclose(f);
    return out;
}

// The settings as settings.ini spells them ("section.key", in the file's order): what is
// saved, and what a preset is compared with. The game's switches and the disc's path are
// added by save.
std::vector<std::pair<std::string, std::string>> collect(const Settings& s) {
    std::vector<std::pair<std::string, std::string>> v;
    char cpu[16];
    snprintf(cpu, sizeof(cpu), "%.1f", kCpuScales[s.cpu]);
    v.emplace_back("display.window_mode", kWindowModeNames[s.window_mode]);
    if (s.scale) v.emplace_back("display.resolution", std::to_string(s.scale));
    v.emplace_back("display.vsync", s.vsync ? "1" : "0");
    v.emplace_back("display.show_fps", s.show_fps ? "1" : "0");
    v.emplace_back("display.aspect", kAspects[s.aspect].key);
    v.emplace_back("graphics.per_pixel_lighting", s.ppl ? "1" : "0");
    v.emplace_back("graphics.anti_aliasing", s.aa == 1 ? "fxaa" : "off");
    v.emplace_back("graphics.msaa", kMsaaNames[s.msaa]);
    v.emplace_back("graphics.lighting", kLightingNames[s.lighting]);
    v.emplace_back("graphics.shader_compilation", kShaderModes[s.shaders]);
    v.emplace_back("graphics.compile_shaders_at_start", s.shaders_at_start ? "1" : "0");
    v.emplace_back("graphics.prepare_all_msaa_levels", s.shaders_all_msaa ? "1" : "0");
    v.emplace_back("graphics.anisotropic_filtering", kAnisoNames[s.aniso]);
    v.emplace_back("graphics.dump_textures", s.dump_textures ? "1" : "0");
    v.emplace_back("graphics.load_custom_textures", s.load_textures ? "1" : "0");
    v.emplace_back("graphics.prefetch_custom_textures", s.prefetch_textures ? "1" : "0");
    v.emplace_back("emulation.cpu_speed", cpu);
    v.emplace_back("emulation.refresh_rate", std::to_string(s.refresh_hz));
    v.emplace_back("emulation.unlimited_framerate", s.unlimited ? "1" : "0");
    v.emplace_back("emulation.late_frames_at_once", s.rush ? "1" : "0");
    v.emplace_back("sound.surround", kSurroundNames[s.surround]);
    v.emplace_back("debug.save_input_logs", s.input_logs ? "1" : "0");
    v.emplace_back("debug.save_logs", s.save_logs ? "1" : "0");
    return v;
}

// Reads into `s` what `ini` names of the settings collect spells; the rest of `s` stays.
void parse(Settings& s, const std::map<std::string, std::string>& ini) {
    auto get = [&](const char* k) -> const std::string* {
        auto it = ini.find(k);
        return it == ini.end() ? nullptr : &it->second;
    };
    if (const std::string* v = get("display.window_mode"))
        for (int i = 0; i < 3; i++)
            if (*v == kWindowModeNames[i]) s.window_mode = i;
    if (const std::string* v = get("display.resolution")) {
        const int r = atoi(v->c_str());
        if (r >= 1 && r <= 6) s.scale = r;
    }
    if (const std::string* v = get("display.vsync")) s.vsync = atoi(v->c_str()) != 0;
    if (const std::string* v = get("display.show_fps")) s.show_fps = atoi(v->c_str()) != 0;
    if (const std::string* v = get("display.aspect"))
        for (int i = 0; i < kNumAspects; i++)
            if (*v == kAspects[i].key) s.aspect = i;
    if (const std::string* v = get("emulation.cpu_speed")) {
        const double c = atof(v->c_str());
        // The nearest of the menu's speeds.
        for (int i = 0; i < kNumCpuScales; i++)
            if (std::abs(kCpuScales[i] - c) < std::abs(kCpuScales[s.cpu] - c)) s.cpu = i;
    }
    if (const std::string* v = get("emulation.late_frames_at_once")) s.rush = atoi(v->c_str()) != 0;
    if (const std::string* v = get("emulation.refresh_rate"))
        s.refresh_hz = std::clamp((int)(atof(v->c_str()) + 0.5), kMinHz, kMaxHz);
    if (const std::string* v = get("emulation.unlimited_framerate")) s.unlimited = atoi(v->c_str()) != 0;
    if (const std::string* v = get("graphics.per_pixel_lighting")) s.ppl = atoi(v->c_str()) != 0;
    if (const std::string* v = get("graphics.anti_aliasing")) s.aa = *v == "fxaa" ? 1 : 0;
    if (const std::string* v = get("graphics.msaa"))
        for (int i = 0; i < kNumMsaa; i++)
            if (*v == kMsaaNames[i]) s.msaa = i;
    // Older files: flat_lighting=1, and lighting=no_shading (a full-strength kind of flat
    // lighting the menu had for a day), both load as flat lighting.
    if (const std::string* v = get("graphics.flat_lighting")) s.lighting = atoi(v->c_str()) ? kFlat : kShaded;
    if (const std::string* v = get("graphics.lighting")) s.lighting = *v == "shaded" ? kShaded : kFlat;
    if (const std::string* v = get("graphics.shader_compilation"))
        for (int i = 0; i < 3; i++)
            if (*v == kShaderModes[i]) s.shaders = i;
    if (const std::string* v = get("graphics.compile_shaders_at_start")) s.shaders_at_start = atoi(v->c_str()) != 0;
    if (const std::string* v = get("graphics.prepare_all_msaa_levels")) s.shaders_all_msaa = atoi(v->c_str()) != 0;
    if (const std::string* v = get("graphics.anisotropic_filtering"))
        for (int i = 0; i < kNumAniso; i++)
            if (*v == kAnisoNames[i]) s.aniso = i;
    if (const std::string* v = get("graphics.dump_textures")) s.dump_textures = atoi(v->c_str()) != 0;
    if (const std::string* v = get("graphics.load_custom_textures")) s.load_textures = atoi(v->c_str()) != 0;
    if (const std::string* v = get("graphics.prefetch_custom_textures")) s.prefetch_textures = atoi(v->c_str()) != 0;
    if (const std::string* v = get("sound.surround"))
        for (int i = 0; i < 2; i++)
            if (*v == kSurroundNames[i]) s.surround = i;
    if (const std::string* v = get("debug.save_input_logs")) s.input_logs = atoi(v->c_str()) != 0;
    if (const std::string* v = get("debug.save_logs")) s.save_logs = atoi(v->c_str()) != 0;
}

std::string g_image;   // the disc image the player chose (first boot), saved as general.image

void save() {
    FILE* f = fopen(g_path.c_str(), "w");
    if (!f) {
        fprintf(stderr, "[menu] cannot write %s\n", g_path.c_str());
        return;
    }
    fprintf(f, "# Written by the options menu (F1).\n");
    std::string section;
    for (const auto& kv : collect(g_set)) {
        const size_t dot = kv.first.find('.');
        const std::string sec = kv.first.substr(0, dot);
        if (sec != section) fprintf(f, "%s[%s]\n", section.empty() ? "" : "\n", sec.c_str());
        section = sec;
        fprintf(f, "%s=%s\n", kv.first.c_str() + dot + 1, kv.second.c_str());
    }
    if (!toggles().empty()) {
        fprintf(f, "\n[game]\n");
        for (const Toggle& t : toggles()) fprintf(f, "%s=%d\n", t.key.c_str(), t.value ? 1 : 0);
    }
    if (!g_image.empty()) fprintf(f, "\n[general]\nimage=%s\n", g_image.c_str());
    // The Controls tab's bindings, where they differ from the defaults (pad_bindings.h).
    const auto controls = bindings::collect();
    if (!controls.empty()) {
        fprintf(f, "\n[controls]\n");
        for (const auto& kv : controls) fprintf(f, "%s=%s\n", kv.first.c_str(), kv.second.c_str());
    }
    fclose(f);
}

// ---- the Controls tab ----
// A binding is changed by choosing it and then pressing what it should be: a key for the
// keyboard's, a button or an axis pushed for the controller's. Esc, or kCaptureSecs, cancels;
// Delete leaves the input unbound.
struct Capture {
    bool active = false;
    bindings::Device dev = bindings::Device::Keyboard;
    bindings::Input in = bindings::Input::A;
    Uint64 t0 = 0;
    // Axes seen at rest since the capture began, per controller: an axis is taken only when it
    // is pushed from rest, so a trigger or stick already held when it began does not count.
    std::map<SDL_JoystickID, std::array<bool, SDL_CONTROLLER_AXIS_MAX>> rested;
};
Capture g_cap;
const double kCaptureSecs = 5.0;
const int kAxisRest = 8000, kAxisPushed = 16384;   // of an axis's 32767
// Gamepad navigation is off during a capture and after it until every controller is let go:
// the button just bound, still held, would otherwise act on the menu.
bool g_pad_hold;
bool g_focus_menu;   // the menu has just opened: its window takes the focus

// Each controller SDL has open (the frontend's, and the menu's own for navigation).
template <typename F>
void for_each_controller(F f) {
    for (int i = 0; i < SDL_NumJoysticks(); i++)
        if (SDL_IsGameController(i))
            if (SDL_GameController* c = SDL_GameControllerFromInstanceID(SDL_JoystickGetDeviceInstanceID(i))) f(c);
}

bool controllers_idle() {
    bool idle = true;
    for_each_controller([&](SDL_GameController* c) {
        for (int b = 0; b < SDL_CONTROLLER_BUTTON_MAX; b++)
            if (SDL_GameControllerGetButton(c, (SDL_GameControllerButton)b)) idle = false;
        for (int a = 0; a < SDL_CONTROLLER_AXIS_MAX; a++)
            if (std::abs((int)SDL_GameControllerGetAxis(c, (SDL_GameControllerAxis)a)) >= kAxisRest) idle = false;
    });
    return idle;
}

bindings::Source& binding(bindings::Device dev, bindings::Input in) {
    bindings::Bindings& b = bindings::current();
    return (dev == bindings::Device::Keyboard ? b.key : b.pad)[(int)in];
}

bool stick_axis(bindings::Input in) {
    using bindings::Input;
    return in == Input::StickX || in == Input::StickY || in == Input::CX || in == Input::CY;
}

void begin_capture(bindings::Device dev, bindings::Input in) {
    g_cap = Capture{};
    g_cap.active = true;
    g_cap.dev = dev;
    g_cap.in = in;
    g_cap.t0 = SDL_GetPerformanceCounter();
    for_each_controller([](SDL_GameController* c) {
        auto& r = g_cap.rested[SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(c))];
        for (int a = 0; a < SDL_CONTROLLER_AXIS_MAX; a++)
            r[a] = std::abs((int)SDL_GameControllerGetAxis(c, (SDL_GameControllerAxis)a)) < kAxisRest;
    });
    g_pad_hold = true;
}

// Ends the capture, binding `s` if given.
void end_capture(const bindings::Source* s) {
    if (s && g_cap.active) {
        binding(g_cap.dev, g_cap.in) = *s;
        save();
    }
    g_cap.active = false;
}

// An event while a binding waits: true when it was the capture's.
bool capture_event(const SDL_Event& e) {
    using bindings::Source;
    const bool pad = g_cap.dev == bindings::Device::Controller;
    switch (e.type) {
    case SDL_KEYDOWN: {
        if (e.key.repeat) return true;
        const SDL_Scancode sc = e.key.keysym.scancode;
        if (sc == SDL_SCANCODE_F1) {   // closes the menu, as ever
            end_capture(nullptr);
            return false;
        }
        if (sc == SDL_SCANCODE_ESCAPE) {
            end_capture(nullptr);
        } else if (sc == SDL_SCANCODE_DELETE) {
            const Source none;
            end_capture(&none);
        } else if (!pad) {
            const Source k{Source::Key, (int)sc, 1};
            end_capture(&k);
        }
        return true;
    }
    case SDL_TEXTINPUT:
        return true;
    case SDL_CONTROLLERBUTTONDOWN:
        if (pad && !stick_axis(g_cap.in)) {
            const Source b{Source::Button, (int)e.cbutton.button, 1};
            end_capture(&b);
        }
        return true;
    case SDL_CONTROLLERAXISMOTION: {
        if (!pad) return true;
        bool& rested = g_cap.rested[e.caxis.which][e.caxis.axis];
        const int v = e.caxis.value;
        if (std::abs(v) < kAxisRest) rested = true;
        if (std::abs(v) < kAxisPushed || !rested) return true;
        // A stick axis is captured pushed the way the prompt asks, right or up: the end it was
        // pushed to is the GameCube's positive end. Anything else takes the half pushed.
        const Source a{stick_axis(g_cap.in) ? Source::Axis : Source::AxisHalf, (int)e.caxis.axis, v < 0 ? -1 : 1};
        end_capture(&a);
        return true;
    }
    default:
        return false;
    }
}

const char* const kControlsHelp =
    "Choose a binding, then press the key or button for it: Esc, or five seconds, cancels, and Delete leaves the "
    "input unbound. A key or button bound to L or R presses the trigger all the way. On a controller, Back and "
    "Start together open and close this menu, the D-pad or left stick moves through it, A chooses and B backs out, "
    "whatever the bindings are.";

bool controls_tab() {
    using bindings::Device;
    using bindings::Input;
    bool changed = false;
    bindings::Bindings& b = bindings::current();
    if (SDL_GameController* c = bindings::controller()) ImGui::Text("Controller: %s", SDL_GameControllerName(c));
    else ImGui::TextDisabled("No controller connected: one plugged in is used at once.");
    static const Input kRows[] = {
        Input::A, Input::B, Input::X, Input::Y, Input::Z, Input::Start,
        Input::DUp, Input::DDown, Input::DLeft, Input::DRight,
        Input::L, Input::R, Input::LAnalog, Input::RAnalog,
        Input::StickUp, Input::StickDown, Input::StickLeft, Input::StickRight, Input::StickY, Input::StickX,
        Input::CUp, Input::CDown, Input::CLeft, Input::CRight, Input::CY, Input::CX,
    };
    const ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_ScrollY;
    if (ImGui::BeginTable("bindings", 3, flags, ImVec2(0.0f, 340.0f))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("GameCube", ImGuiTableColumnFlags_WidthFixed, 150.0f);
        ImGui::TableSetupColumn("Keyboard", ImGuiTableColumnFlags_WidthFixed, 140.0f);
        ImGui::TableSetupColumn("Controller", ImGuiTableColumnFlags_WidthFixed, 190.0f);
        ImGui::TableHeadersRow();
        const double secs = (double)(SDL_GetPerformanceCounter() - g_cap.t0) / (double)SDL_GetPerformanceFrequency();
        const int left = std::max(1, (int)std::ceil(kCaptureSecs - secs));
        for (Input in : kRows) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(bindings::input_label(in));
            for (Device dev : {Device::Keyboard, Device::Controller}) {
                ImGui::TableNextColumn();
                if (!bindings::applies(dev, in)) continue;
                ImGui::PushID((int)in * 2 + (int)dev);
                const bool waiting = g_cap.active && g_cap.dev == dev && g_cap.in == in;
                char label[96];
                if (waiting) {
                    const char* what = dev == Device::Keyboard                      ? "Press a key"
                                       : in == Input::StickX || in == Input::CX ? "Push it right"
                                       : in == Input::StickY || in == Input::CY ? "Push it up"
                                                                                : "Press a button";
                    snprintf(label, sizeof(label), "%s... %d###bind", what, left);
                } else {
                    snprintf(label, sizeof(label), "%s###bind", bindings::source_label(dev, in, binding(dev, in)).c_str());
                }
                if (waiting) ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
                if (ImGui::Button(label, ImVec2(-FLT_MIN, 0.0f)) && !g_cap.active) begin_capture(dev, in);
                if (waiting) ImGui::PopStyleColor();
                ImGui::PopID();
            }
        }
        ImGui::EndTable();
    }
    auto deadzone = [&](const char* label, int& units, float lo, float hi, const char* help) {
        float pct = units * 100.0f / 32767.0f;
        if (ImGui::SliderFloat(label, &pct, lo, hi, "%.0f%%")) {
            units = std::clamp((int)std::lround(pct * 32767.0f / 100.0f), 0, 32767);
            changed = true;
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", help);
    };
    deadzone("Main stick deadzone", b.stick_deadzone, 0.0f, 50.0f,
             "How far the controller's stick moves before the game sees it move. Raise it if the\n"
             "character creeps with the stick let go; lower it for a quicker response.");
    deadzone("C-stick deadzone", b.cstick_deadzone, 0.0f, 50.0f, "The same for the stick bound to the C-stick.");
    deadzone("Trigger click", b.trigger_threshold, 5.0f, 100.0f,
             "How far an analog trigger bound to L or R is pulled before it clicks, as a GameCube\n"
             "trigger clicks at the end of its travel. The analog value follows the trigger either way.");
    if (ImGui::Button("Reset to defaults")) {
        end_capture(nullptr);
        b = bindings::defaults();
        changed = true;
    }
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Every binding and slider on this tab back to the defaults.");
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 480.0f);
    ImGui::TextDisabled("%s", kControlsHelp);
    ImGui::PopTextWrapPos();
    return changed;
}

void apply_window_mode() {
    Uint32 flags = 0;
    if (g_set.window_mode == kBorderless) flags = SDL_WINDOW_FULLSCREEN_DESKTOP;
    else if (g_set.window_mode == kFullscreen) {
        // Exclusive fullscreen at the desktop's own mode.
        SDL_DisplayMode dm;
        if (SDL_GetDesktopDisplayMode(SDL_GetWindowDisplayIndex(g_win), &dm) == 0) SDL_SetWindowDisplayMode(g_win, &dm);
        flags = SDL_WINDOW_FULLSCREEN;
    }
    if (SDL_SetWindowFullscreen(g_win, flags) != 0) fprintf(stderr, "[menu] window mode: %s\n", SDL_GetError());
}

void apply_vsync() {
    // Adaptive first where asked for, which tears rather than halving the rate when a
    // frame is late.
    if (g_set.vsync) {
        if (SDL_GL_SetSwapInterval(-1) != 0) SDL_GL_SetSwapInterval(1);
    } else {
        SDL_GL_SetSwapInterval(0);
    }
}

void apply_aspect() {
    const Aspect& a = kAspects[g_set.aspect];
    gx::render_set_stretch(g_set.aspect == kStretch);
    gx::set_widescreen(a.ratio > 0.0 ? (float)a.ratio : 0.0f);
}

// A window left at the old shape would show the new one between bars, so a window (not
// maximised) is made the picture's shape by its width, keeping its height and centre.
void fit_window_to_aspect() {
    const double r = kAspects[g_set.aspect].ratio;
    if (r <= 0.0 || g_set.window_mode != kWindowed) return;
    if (SDL_GetWindowFlags(g_win) & SDL_WINDOW_MAXIMIZED) return;
    int w, h;
    SDL_GetWindowSize(g_win, &w, &h);
    const int nw = (int)(h * r + 0.5);
    if (nw == w) return;
    int x, y;
    SDL_GetWindowPosition(g_win, &x, &y);
    SDL_SetWindowSize(g_win, nw, h);
    SDL_SetWindowPosition(g_win, x - (nw - w) / 2, y);
}

// After the settings changed other than through their own controls (a preset): everything
// that differs from `old` is applied as the controls would.
void apply_changed(const Settings& old) {
    if (g_set.window_mode != old.window_mode) apply_window_mode();
    if (g_set.vsync != old.vsync) apply_vsync();
    if (g_set.aspect != old.aspect) {
        apply_aspect();
        fit_window_to_aspect();
    }
    if (g_set.ppl != old.ppl) gx::render_set_per_pixel_lighting(g_set.ppl);
    if (g_set.aa != old.aa) gx::render_set_fxaa(g_set.aa == 1);
    if (g_set.msaa != old.msaa) gx::render_set_msaa(kMsaaLevels[g_set.msaa]);
    if (g_set.aniso != old.aniso) gx::render_set_anisotropy(kAnisoLevels[g_set.aniso]);
    if (g_set.lighting != old.lighting) apply_lighting(g_set.lighting);
    if (g_set.dump_textures != old.dump_textures || g_set.load_textures != old.load_textures ||
        g_set.prefetch_textures != old.prefetch_textures)
        apply_texpack(g_set);
    if (g_set.cpu != old.cpu) clock_set_cpu_scale(kCpuScales[g_set.cpu]);
    if (g_set.refresh_hz != old.refresh_hz || g_set.unlimited != old.unlimited) apply_refresh();
    if (g_set.rush != old.rush) vi_set_rush(g_set.rush);
    if (g_set.surround != old.surround) apply_surround(g_set, true);
    // The internal resolution is applied between frames (draw).
}

// A game switch changed from the menu: a logged one at the next pad poll (input_log.h), and
// not while a replay holds it. False when it could not change.
bool set_toggle(Toggle& t, bool v) {
    if (t.logged) {
        if (!input_option_change(t.key.c_str(), v)) return false;
    } else if (t.apply) {
        t.apply(v);
    }
    t.value = v;
    return true;
}

// Whether the settings are as preset `p` has them: every value it names, compared as
// settings.ini would spell both.
bool preset_matches(const Preset& p) {
    // No resolution set is the one the frontend chose, which a preset names as a number.
    Settings now = g_set;
    if (!now.scale) now.scale = g_applied_scale;
    Settings want = now;
    const std::map<std::string, std::string> pv(p.values.begin(), p.values.end());
    parse(want, pv);
    const auto have = collect(now), wanted = collect(want);
    auto find = [](const std::vector<std::pair<std::string, std::string>>& v, const std::string& k) {
        for (const auto& kv : v)
            if (kv.first == k) return kv.second;
        return std::string();
    };
    for (const auto& kv : p.values) {
        if (kv.first.compare(0, 5, "game.") == 0) {
            const Toggle* t = find_toggle(kv.first.c_str() + 5);
            if (t && t->value != (atoi(kv.second.c_str()) != 0)) return false;
        } else if (find(have, kv.first) != find(wanted, kv.first)) {
            return false;
        }
    }
    return true;
}

// The kNewerKeys and the game's switches that the file lacks (`missing`, as settings.ini
// spells them): all from the first preset the settings match with those left out, if any;
// else each keeps its default. Taken together, so that a file older than two of them still
// finds its preset; one at a time, each was compared against the other's default.
void load_newer_keys(const std::vector<std::string>& missing) {
    if (missing.empty()) return;
    for (const Preset& p : presets()) {
        Preset rest = p;
        std::map<std::string, std::string> value;
        for (auto it = rest.values.begin(); it != rest.values.end();)
            if (std::find(missing.begin(), missing.end(), it->first) != missing.end()) {
                value[it->first] = it->second;
                it = rest.values.erase(it);
            } else {
                ++it;
            }
        if (!value.empty() && preset_matches(rest)) {
            parse(g_set, value);
            for (const auto& kv : value)
                if (kv.first.compare(0, 5, "game.") == 0)
                    if (Toggle* t = find_toggle(kv.first.c_str() + 5)) t->value = atoi(kv.second.c_str()) != 0;
            return;
        }
    }
}

// The preset the settings match, or -1: Custom.
int current_preset() {
    for (size_t i = 0; i < presets().size(); i++)
        if (preset_matches(presets()[i])) return (int)i;
    return -1;
}

void apply_preset(const Preset& p) {
    const Settings old = g_set;
    parse(g_set, std::map<std::string, std::string>(p.values.begin(), p.values.end()));
    apply_changed(old);
    for (const auto& kv : p.values)
        if (kv.first.compare(0, 5, "game.") == 0)
            if (Toggle* t = find_toggle(kv.first.c_str() + 5)) set_toggle(*t, atoi(kv.second.c_str()) != 0);
    save();
}

const char* const kCustomHelp = "Settings of your own: chosen by itself whenever the settings match none of the\n"
                                "presets. Every setting is in the options menu's tabs.";

// The preset picker: the one the settings match, else Custom. True when one was applied.
bool preset_combo(const char* label) {
    if (presets().empty()) return false;
    const int cur = current_preset();
    bool applied = false;
    if (ImGui::BeginCombo(label, cur >= 0 ? presets()[cur].name.c_str() : "Custom")) {
        for (size_t i = 0; i < presets().size(); i++) {
            if (ImGui::Selectable(presets()[i].name.c_str(), (int)i == cur) && (int)i != cur) {
                apply_preset(presets()[i]);
                applied = true;
            }
            if (ImGui::IsItemHovered() && !presets()[i].help.empty()) ImGui::SetTooltip("%s", presets()[i].help.c_str());
        }
        ImGui::Selectable("Custom", cur < 0);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", kCustomHelp);
        ImGui::EndCombo();
    } else if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s", cur >= 0 ? presets()[cur].help.c_str() : kCustomHelp);
    }
    return applied;
}

// The window's back buffer as it is about to be shown, as a PNG (GCN_MENU_SHOT).
void write_window_png(const char* path) {
    int w, h;
    SDL_GL_GetDrawableSize(g_win, &w, &h);
    std::vector<uint8_t> px((size_t)w * h * 4), fl(px.size());
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    const size_t stride = (size_t)w * 4;
    for (int y = 0; y < h; y++) memcpy(&fl[y * stride], &px[(size_t)(h - 1 - y) * stride], stride);
    for (size_t i = 3; i < fl.size(); i += 4) fl[i] = 255;
    ::write_png(path, fl.data(), w, h);
}

// The system's dialog for opening a file, for a disc image: its path, or "" if cancelled
// or there is none. Windows has one; elsewhere zenity or kdialog where installed, and
// osascript on macOS. The path can always be typed or dropped on the window instead.
std::string pick_file() {
#ifdef _WIN32
    char buf[1024] = "";
    OPENFILENAMEA ofn = {};
    ofn.lStructSize = sizeof(ofn);
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (SDL_GetWindowWMInfo(g_win, &info)) ofn.hwndOwner = info.info.win.window;
    ofn.lpstrFilter = "GameCube disc images (*.iso, *.ciso, *.gcm, *.rvz, *.wia)\0*.iso;*.ciso;*.gcm;*.rvz;*.wia\0All files\0*.*\0";
    ofn.lpstrFile = buf;
    ofn.nMaxFile = sizeof(buf);
    ofn.lpstrTitle = "Choose the game's disc image";
    // The working directory holds settings.ini and saves/: the dialog must not move it.
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_HIDEREADONLY;
    return GetOpenFileNameA(&ofn) ? std::string(buf) : std::string();
#else
#ifdef __APPLE__
    const char* cmds[] = {"osascript -e 'POSIX path of (choose file with prompt \"Choose the disc image\")' 2>/dev/null"};
#else
    const char* cmds[] = {"zenity --file-selection --title='Choose the game disc image' 2>/dev/null",
                          "kdialog --getopenfilename . '*.iso *.ciso *.gcm *.rvz *.wia' 2>/dev/null"};
#endif
    for (const char* cmd : cmds) {
        FILE* p = popen(cmd, "r");
        if (!p) continue;
        char buf[1024] = "";
        const bool got = fgets(buf, sizeof(buf), p) != nullptr;
        pclose(p);
        std::string s = got ? buf : "";
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
        if (!s.empty()) return s;
    }
    return std::string();
#endif
}

// The screens with loops of their own (first_boot, compile_shaders) run before the frontend's
// event loop, and SDL reports each pad already plugged in as an arrival at the start: taken
// off the queue there, the frontend never opened the pad and the game read no controller.
// So the devices' arrivals and removals they see are kept, and queued again when they end.
std::vector<SDL_Event> g_device_events;
void keep_device_event(const SDL_Event& e) {
    switch (e.type) {
    case SDL_JOYDEVICEADDED: case SDL_JOYDEVICEREMOVED:
    case SDL_CONTROLLERDEVICEADDED: case SDL_CONTROLLERDEVICEREMOVED: case SDL_CONTROLLERDEVICEREMAPPED:
        g_device_events.push_back(e);
        break;
    default:
        break;
    }
}
void requeue_device_events() {
    for (SDL_Event& e : g_device_events) SDL_PushEvent(&e);
    g_device_events.clear();
}

bool checkbox(const char* label, bool* v, const char* help) {
    const bool changed = ImGui::Checkbox(label, v);
    if (help && *help && ImGui::IsItemHovered()) ImGui::SetTooltip("%s", help);
    return changed;
}

void draw_menu() {
    ImGui::SetNextWindowPos(ImVec2(40, 40), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(520, 0), ImGuiCond_FirstUseEver);
    bool keep = true;
    if (g_focus_menu) {
        ImGui::SetNextWindowFocus();
        g_focus_menu = false;
    }
    if (!ImGui::Begin("Options (F1)", &keep, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::End();
        return;
    }
    bool changed = false;
    // A game's own switches (menu::add_toggle) go in the tab they name.
    auto game_toggles = [&](const char* section) {
        for (Toggle& t : toggles()) {
            if (!(t.section == section || (std::string(section) == "Graphics" && t.section != "Display" &&
                                           t.section != "Emulation" && t.section != "Debug")))
                continue;
            // A logged switch is part of the run (input_log.h): changed at the next pad poll,
            // and left as the replay has it while one does.
            const bool held = t.logged && input_option_replayed();
            ImGui::BeginDisabled(held);
            const bool hit = checkbox(t.label.c_str(), &t.value, t.help.c_str());
            ImGui::EndDisabled();
            if (held && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                ImGui::SetTooltip("%s\n\nThis replay sets it as its recording had it.", t.help.c_str());
            if (!hit) continue;
            const bool v = t.value;
            t.value = !v;
            if (set_toggle(t, v)) changed = true;
        }
    };
    // GCN_MENU_TAB=<name> opens the menu on that tab once, for GCN_MENU_SHOT.
    static const char* want_tab = getenv("GCN_MENU_TAB");
    auto first_tab = [](const char* name) -> ImGuiTabItemFlags {
        if (!want_tab || strcmp(want_tab, name) != 0) return 0;
        want_tab = nullptr;
        return ImGuiTabItemFlags_SetSelected;
    };
    // A game's presets (menu::add_preset), and Custom when the settings match none.
    if (!presets().empty()) {
        preset_combo("Preset");
        ImGui::Separator();
    }
    if (ImGui::BeginTabBar("tabs")) {
    if (ImGui::BeginTabItem("Display", nullptr, first_tab("Display"))) {
        if (ImGui::Combo("Window", &g_set.window_mode, "Windowed\0Borderless fullscreen\0Fullscreen\0")) {
            apply_window_mode();
            changed = true;
        }
        static const char* const kScales[] = {"1x Native (640x480)", "2x (1280x960)", "3x (1920x1440)",
                                              "4x (2560x1920)", "5x (3200x2400)", "6x (3840x2880)"};
        int idx = (g_set.scale ? g_set.scale : g_applied_scale) - 1;
        if (idx < 0) idx = 1;
        if (ImGui::Combo("Internal resolution", &idx, kScales, 6)) {
            g_set.scale = idx + 1;
            changed = true;
        }
        if (checkbox("V-Sync", &g_set.vsync,
                     "Wait for the display's refresh. Off presents frames as soon as they are drawn.")) {
            apply_vsync();
            changed = true;
        }
        if (ImGui::Combo("Aspect ratio", &g_set.aspect,
                         "4:3 (as the game was made)\0" "16:9 widescreen\0" "16:10 widescreen\0" "21:9 ultrawide\0"
                         "Stretch 4:3 to the window\0")) {
            apply_aspect();
            fit_window_to_aspect();
            changed = true;
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Widescreen shows more of the world at the sides; the HUD stays 4:3 in the middle.\n"
                              "In a game that culls to its own 4:3 view, things can appear late at the edges.\n"
                              "Movies stay 4:3.");
        changed |= checkbox("Show FPS", &g_set.show_fps, "The frame rate in the corner of the window.");
        game_toggles("Display");
        ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("Graphics", nullptr, first_tab("Graphics"))) {
        if (checkbox("Per-pixel lighting", &g_set.ppl,
                     "Light every pixel from the surface's interpolated normal, rather than lighting the\n"
                     "corners of each triangle and blending between them as the console does. Smoother\n"
                     "highlights and light falloff on large or low-detail surfaces.")) {
            gx::render_set_per_pixel_lighting(g_set.ppl);
            changed = true;
        }
        bool flat = g_set.lighting == kFlat;
        if (checkbox("Flat lighting", &flat,
                     "Models keep one even light that no longer changes as they turn and move under the\n"
                     "game's lights: each light counts at the middle of its strength, halfway between a\n"
                     "model's sunlit side and its dark side, rather than at its brightest.")) {
            g_set.lighting = flat ? kFlat : kShaded;
            apply_lighting(g_set.lighting);
            changed = true;
        }
        if (ImGui::Combo("Anti-aliasing", &g_set.aa, "Off\0" "FXAA\0")) {
            gx::render_set_fxaa(g_set.aa == 1);
            changed = true;
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("FXAA smooths the stair-steps along edges in the finished picture. A higher internal\n"
                              "resolution than the window's (Display tab) smooths them too, and sharpens detail,\n"
                              "at more cost. With MSAA on as well, FXAA works on the MSAA picture and also softens\n"
                              "what MSAA leaves, such as the cut-out edges of leaves and fences.");
        {
            // Only the sample counts this graphics card allows the game's picture; GCN_MSAA,
            // when set, decides for the run.
            const int max = gx::render_msaa_max();
            int n = 1;
            while (n < kNumMsaa && kMsaaLevels[n] <= max) n++;
            int shown = std::min(g_set.msaa, n - 1);
            ImGui::BeginDisabled(n == 1 || getenv("GCN_MSAA") != nullptr);
            if (ImGui::Combo("MSAA", &shown, "Off\0" "2x\0" "4x\0" "8x\0", n)) {
                g_set.msaa = shown;
                gx::render_set_msaa(kMsaaLevels[g_set.msaa]);
                changed = true;
            }
            ImGui::EndDisabled();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                ImGui::SetTooltip("%s", n == 1 ? "Multisample anti-aliasing is not available on this graphics card."
                                               : "Multisample anti-aliasing smooths the edges of everything the game draws as it draws\n"
                                                 "them, from 2, 4 or 8 samples a pixel. Sharper than FXAA, which can be on as well,\n"
                                                 "and costlier on the graphics card, the more so at a high internal resolution. The\n"
                                                 "game's own copies of the picture (shadows, screen effects) are smoothed too.");
        }
        if (ImGui::Combo("Anisotropic filtering", &g_set.aniso, "Off\0" "2x\0" "4x\0" "8x\0" "16x\0")) {
            gx::render_set_anisotropy(kAnisoLevels[g_set.aniso]);
            changed = true;
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Keeps textures sharp where they are seen at a low angle, as the ground and walls\n"
                              "stretching away from the camera are, rather than blurring them with distance.\n"
                              "Textures the game draws with hard pixels stay as they are. Little cost on most\n"
                              "graphics cards.");
        // GCN_UBERSHADER, when set, decides for the run.
        const bool shaders_env = getenv("GCN_UBERSHADER") != nullptr;
        ImGui::BeginDisabled(shaders_env);
        if (ImGui::Combo("Shader compilation", &g_set.shaders,
                         "Synchronous\0" "Hybrid (universal shader)\0" "Exclusive (universal shader)\0")) {
            gx::render_set_shader_mode(g_set.shaders);
            changed = true;
        }
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("How the game's shaders are made ready. All three draw the same picture.\n"
                              "Synchronous: each shader is compiled when it is first needed, and the game waits\n"
                              "for it, which can stutter the first time something new is on screen.\n"
                              "Hybrid: until a shader is ready, a universal shader draws in its place, so the\n"
                              "game does not wait. Where the graphics driver can only compile while the game\n"
                              "waits, the universal shader stands in for the rest of the session and the shader\n"
                              "is compiled at the next start. The recommended setting.\n"
                              "Exclusive: the universal shader draws everything. No compiling during play at all,\n"
                              "at a higher cost on the graphics card.%s",
                              shaders_env ? "\n\nGCN_UBERSHADER is set, and decides for this run." : "");
        changed |= checkbox("Compile shaders at start", &g_set.shaders_at_start,
                            "Before the game starts, compile every shader it has needed so far on this PC, and\n"
                            "prepare each for the ways it has been drawn, with the progress shown. After an\n"
                            "update of the game or of the graphics driver this can take a while; otherwise it\n"
                            "takes a moment. Off starts the game straight away and leaves the compiling to\n"
                            "play (as Shader compilation above says). Takes effect at the next start.");
        changed |= checkbox("Prepare all MSAA levels", &g_set.shaders_all_msaa,
                            "With Compile shaders at start: prepare the shaders for every MSAA level this PC has\n"
                            "(Off, 2x, 4x, 8x), not only the one set, so that changing MSAA later never stops\n"
                            "the game to prepare them. The first start after an update takes up to four times\n"
                            "as long; later starts take a moment. Takes effect at the next start."); 
        ImGui::SeparatorText("Texture packs");
        if (checkbox("Dump textures", &g_set.dump_textures,
                     "Write each texture the game draws, once, as a PNG into textures/dump/<disc ID>/ beside\n"
                     "the settings, named as Dolphin names them, mip levels as _mip1, _mip2 and so on. The\n"
                     "start of a texture pack: edit or redraw a texture, larger if you like, and put it in\n"
                     "textures/load/<disc ID>/. Copies the game makes of its own picture are left out.")) {
            apply_texpack(g_set);
            changed = true;
        }
        if (checkbox("Load custom textures", &g_set.load_textures,
                     "Draw the PNG and DDS files in textures/load/<disc ID>/ (subfolders included) in place of\n"
                     "the game's textures they are named after, at any size. Texture packs made for Dolphin\n"
                     "load as they are. Mip levels are taken from a DDS's own or a PNG's _mipN files where a\n"
                     "pack has them, and made otherwise.")) {
            apply_texpack(g_set);
            changed = true;
        }
        ImGui::BeginDisabled(!g_set.load_textures);
        if (checkbox("Prefetch custom textures", &g_set.prefetch_textures,
                     "Read the whole pack into memory when loading starts, rather than each texture when the\n"
                     "game first draws it: no texture shows as the original for a moment the first time it\n"
                     "is drawn, at the cost of the memory the whole pack takes.")) {
            apply_texpack(g_set);
            changed = true;
        }
        ImGui::EndDisabled();
        if (g_set.dump_textures || g_set.load_textures) {
            const std::string status = gx::texpack_status();
            if (!status.empty()) ImGui::TextDisabled("%s", status.c_str());
        }
        game_toggles("Graphics");
        ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("Emulation", nullptr, first_tab("Emulation"))) {
        if (ImGui::Combo("CPU speed", &g_set.cpu,
                         "1x (as the console)\0" "1.5x\0" "2x\0" "3x\0" "4x\0" "8x (maximum)\0")) {
            clock_set_cpu_scale(kCpuScales[g_set.cpu]);
            changed = true;
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("An overclock of the emulated CPU. A game that drops frames when a frame's work\n"
                              "does not fit in one refresh (as on the console) keeps its full frame rate for longer.\n"
                              "At 8x a frame's work takes so little of the game's time that only this PC's own\n"
                              "speed limits the frame rate. To go above 60 FPS, raise the refresh rate below.");
        ImGui::BeginDisabled(g_set.unlimited);
        if (ImGui::SliderInt("Refresh rate", &g_set.refresh_hz, kMinHz, kMaxHz, "%d Hz")) {
            apply_refresh();
            changed = true;
        }
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("How often the emulated console's video signal refreshes, which is what a game paces\n"
                              "its frames to (60 is the console's). A game that times itself by the clock runs at up\n"
                              "to this many frames a second at its normal speed; one that counts frames runs faster.\n"
                              "Ctrl+click to type a value.");
        if (checkbox("Unlimited framerate", &g_set.unlimited,
                     "No cap: with late frames shown at once, every frame is shown as soon as it is done,\n"
                     "and the game runs as fast as this PC can manage. The refresh rate above is unused.")) {
            apply_refresh();
            changed = true;
        }
        if (checkbox("Show late frames at once", &g_set.rush,
                     "A frame that takes longer than one refresh is shown as soon as it is done, instead of\n"
                     "waiting for the next refresh as on the console. The game then runs at whatever rate this\n"
                     "PC manages, up to the refresh rate, rather than dropping to half of it.")) {
            vi_set_rush(g_set.rush);
            changed = true;
        }
        if (ImGui::Combo("Surround", &g_set.surround, "Off\0" "Pro Logic II\0")) {
            apply_surround(g_set, true);
            changed = true;
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Decodes the game's stereo to 5.1, as a Dolby Pro Logic II receiver would. A 5.1 or 7.1\n"
                              "device gets the six channels; on a stereo one the 5.1 is mixed back down to two, as\n"
                              "Dolphin's DPL2 decoder is (which it runs only with the DSP on LLE). Off plays the game's\n"
                              "stereo as it is, as Dolphin does with the DSP on HLE.");
        game_toggles("Emulation");
        ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("Controls", nullptr, first_tab("Controls"))) {
        changed |= controls_tab();
        ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("Debug", nullptr, first_tab("Debug"))) {
        if (checkbox("Save input logs", &g_set.input_logs,
                     "Records what you press, for replaying a session in a bug report. Each launch, and each\n"
                     "level the game loads by restarting, gets a folder in saves/inputs with the controller\n"
                     "inputs, a copy of the memory card as it was then and, at a restart, a snapshot of the\n"
                     "console's memory (about 24 MB each). The game's own saves on the memory card are kept\n"
                     "either way.\n"
                     "Turned off, the log being written ends at once. Turned on, recording starts with the\n"
                     "next level the game loads that way, or the next launch.")) {
            input_log_set_enabled(g_set.input_logs);
            changed = true;
        }
        if (checkbox("Save logs", &g_set.save_logs,
                     "Writes what the game reports while it runs to a text file in the logs folder, for a\n"
                     "bug report: this PC's graphics card, driver, CPU and Windows or Linux version, the\n"
                     "settings, the messages from the game and, if it crashes, where and how. One file a\n"
                     "launch, named by the date and time; the newest 20 are kept.\n"
                     "Turned on, the log starts at once. Turned off, it stops with the next launch.\n"
                     "It can name the folders the game and its disc image are in.")) {
            if (g_set.save_logs) save_logs_begin();
            changed = true;
        }
        if (!log_file_path().empty()) ImGui::TextDisabled("Writing %s", log_file_path().c_str());
        game_toggles("Debug");
        ImGui::EndTabItem();
    }
    ImGui::EndTabBar();
    }
    ImGui::Separator();
    ImGui::TextDisabled("F1 or Esc closes this. Settings are saved to %s.", g_path.c_str());
    ImGui::End();
    if (changed) save();
    if (!keep) {
        g_open = false;
        end_capture(nullptr);
    }
}

void draw_fps() {
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    char buf[32];
    snprintf(buf, sizeof(buf), "%.0f FPS", g_fps);
    dl->AddRectFilled(ImVec2(6, 6), ImVec2(84, 28), IM_COL32(0, 0, 0, 160), 4.0f);
    dl->AddText(ImVec2(12, 9), IM_COL32(255, 255, 255, 255), buf);
}

}  // namespace

void init(SDL_Window* win, SDL_GLContext ctx, const char* settings_path, int scale) {
    g_win = win;
    g_applied_scale = scale;
    g_path = settings_path;
    const auto ini = load_ini(g_path);
    auto get = [&](const char* k) -> const std::string* {
        auto it = ini.find(k);
        return it == ini.end() ? nullptr : &it->second;
    };
    parse(g_set, ini);
    if (const std::string* v = get("general.image")) g_image = *v;
    // GCN_ASPECT=16:9 (any key above) for this run only, without touching the file.
    if (const char* v = getenv("GCN_ASPECT"))
        for (int i = 0; i < kNumAspects; i++)
            if (strcmp(v, kAspects[i].key) == 0) g_set.aspect = i;
    // GCN_CPU_SCALE, applied at start-up, stands for this run; as do GCN_VI_RUSH and
    // GCN_VI_SCALE.
    if (get("emulation.cpu_speed") && !getenv("GCN_CPU_SCALE")) clock_set_cpu_scale(kCpuScales[g_set.cpu]);
    if (!getenv("GCN_VI_RUSH")) vi_set_rush(g_set.rush);
    if (!getenv("GCN_VI_SCALE")) apply_refresh();
    apply_aspect();
    if (getenv("GCN_PPL")) g_set.ppl = atoi(getenv("GCN_PPL")) != 0;   // this run only
    gx::render_set_per_pixel_lighting(g_set.ppl);
    if (getenv("GCN_FXAA")) g_set.aa = atoi(getenv("GCN_FXAA")) ? 1 : 0;   // this run only
    gx::render_set_fxaa(g_set.aa == 1);
    // GCN_FLAT_LIGHT=1 (or its older name GCN_FLAT_SHADING) flat lighting, for this run only.
    if (getenv("GCN_FLAT_SHADING")) g_set.lighting = atoi(getenv("GCN_FLAT_SHADING")) ? kFlat : kShaded;
    if (getenv("GCN_FLAT_LIGHT")) g_set.lighting = atoi(getenv("GCN_FLAT_LIGHT")) ? kFlat : kShaded;
    apply_lighting(g_set.lighting);
    // A switch's earlier key (add_toggle_alias), where the file has no line under its own.
    std::map<std::string, bool> from_alias;
    for (const auto& kv : ini) {
        if (kv.first.compare(0, 5, "game.") != 0) continue;
        std::string k = kv.first.substr(5);
        bool v = atoi(kv.second.c_str()) != 0;
        if (menu::resolve_toggle_alias(k, v)) from_alias[k] = v;
    }
    std::vector<std::string> missing;
    for (const char* key : kNewerKeys)
        if (!get(key)) missing.push_back(key);
    for (Toggle& t : toggles()) {
        if (from_alias.count(t.key)) t.value = from_alias[t.key];
        if (const std::string* v = get(("game." + t.key).c_str())) t.value = atoi(v->c_str()) != 0;
        else if (!from_alias.count(t.key)) missing.push_back("game." + t.key);
    }
    load_newer_keys(missing);   // before the switches are applied, since it sets some
    for (Toggle& t : toggles()) {
        // GCN_OPTIONS=<key>=<0|1>,...: a game's switches for this run only.
        if (const char* e = getenv("GCN_OPTIONS")) {
            const std::string s = std::string(",") + e, k = "," + t.key + "=";
            const size_t at = s.find(k);
            if (at != std::string::npos) t.value = atoi(s.c_str() + at + k.size()) != 0;
        }
        // A logged switch starts as a replay has it (input_log.h); its setting stays as saved.
        const bool v = t.logged ? input_option_start(t.key.c_str(), t.value, t.def) : t.value;
        if (t.apply) t.apply(v);
    }
    if (g_set.window_mode != kWindowed) apply_window_mode();
    else fit_window_to_aspect();
    apply_vsync();
    if (getenv("GCN_ANISO")) {   // this run only (gx::render_set_anisotropy reads it too)
        const int a = atoi(getenv("GCN_ANISO"));
        for (int i = 0; i < kNumAniso; i++)
            if (kAnisoLevels[i] <= a) g_set.aniso = i;
    }
    gx::render_set_anisotropy(kAnisoLevels[g_set.aniso]);
    if (getenv("GCN_MSAA")) {   // this run only (gx::render_set_msaa reads it too)
        const int a = atoi(getenv("GCN_MSAA"));
        g_set.msaa = 0;
        for (int i = 0; i < kNumMsaa; i++)
            if (kMsaaLevels[i] <= a) g_set.msaa = i;
    }
    gx::render_set_msaa(kMsaaLevels[g_set.msaa]);
    // GCN_DUMP_TEXTURES, GCN_LOAD_TEXTURES, GCN_PREFETCH_TEXTURES (0 or 1): this run only.
    if (getenv("GCN_DUMP_TEXTURES")) g_set.dump_textures = atoi(getenv("GCN_DUMP_TEXTURES")) != 0;
    if (getenv("GCN_LOAD_TEXTURES")) g_set.load_textures = atoi(getenv("GCN_LOAD_TEXTURES")) != 0;
    if (getenv("GCN_PREFETCH_TEXTURES")) g_set.prefetch_textures = atoi(getenv("GCN_PREFETCH_TEXTURES")) != 0;
    apply_texpack(g_set);
    // GCN_SURROUND=0 or 1: off or the Pro Logic II decoder, this run only. Before the audio
    // device opens (main), which picks its channels by it.
    if (getenv("GCN_SURROUND")) g_set.surround = atoi(getenv("GCN_SURROUND")) ? 1 : 0;
    apply_surround(g_set, false);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;   // the menu's own layout is not worth a file
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    ImGui::StyleColorsDark();
    ImGui_ImplSDL2_InitForOpenGL(win, ctx);
    // Every controller moves through the menu, read as it is rather than through the
    // bindings, so that no binding can leave the menu unusable.
    ImGui_ImplSDL2_SetGamepadMode(ImGui_ImplSDL2_GamepadMode_AutoAll);
#ifdef GCN_GL_ES
    ImGui_ImplOpenGL3_Init("#version 300 es");  // the <name>_gles test build's ES context
#else
    ImGui_ImplOpenGL3_Init("#version 330 core");
#endif
    g_ready = true;
    if (getenv("GCN_MENU_OPEN") && atoi(getenv("GCN_MENU_OPEN"))) g_open = true;
    g_fps_t0 = SDL_GetPerformanceCounter();
}

void load_controls(const char* settings_path) { bindings::load(load_ini(settings_path ? settings_path : "")); }

bool event(const SDL_Event& e) {
    if (!g_ready) return false;
    if (g_open && g_cap.active && capture_event(e)) return true;
    if (e.type == SDL_KEYDOWN && !e.key.repeat) {
        if (e.key.keysym.scancode == SDL_SCANCODE_F1 || (g_open && e.key.keysym.scancode == SDL_SCANCODE_ESCAPE)) {
            g_open = !g_open;
            g_focus_menu = g_open;
            end_capture(nullptr);
            return true;
        }
    }
    // Back and Start together on any controller, in either order, open and close the menu.
    if (e.type == SDL_CONTROLLERBUTTONDOWN &&
        (e.cbutton.button == SDL_CONTROLLER_BUTTON_START || e.cbutton.button == SDL_CONTROLLER_BUTTON_BACK)) {
        SDL_GameController* c = SDL_GameControllerFromInstanceID(e.cbutton.which);
        const auto other = e.cbutton.button == SDL_CONTROLLER_BUTTON_START ? SDL_CONTROLLER_BUTTON_BACK
                                                                            : SDL_CONTROLLER_BUTTON_START;
        if (c && SDL_GameControllerGetButton(c, other)) {
            g_open = !g_open;
            g_focus_menu = g_open;
            end_capture(nullptr);
            g_pad_hold = true;
            return true;
        }
    }
    ImGui_ImplSDL2_ProcessEvent(&e);
    if (!g_open) return false;
    const ImGuiIO& io = ImGui::GetIO();
    switch (e.type) {
    case SDL_KEYDOWN: case SDL_KEYUP: case SDL_TEXTINPUT: return true;
    case SDL_MOUSEBUTTONDOWN: case SDL_MOUSEBUTTONUP: case SDL_MOUSEWHEEL: case SDL_MOUSEMOTION: return io.WantCaptureMouse;
    default: return false;
    }
}

bool is_open() { return g_open; }

void draw() {
    if (!g_ready) return;
    // Between frames: the place a change of internal resolution may be made.
    if (g_set.scale && g_set.scale != g_applied_scale) {
        gx::render_set_internal_scale(g_set.scale);
        g_applied_scale = g_set.scale;
    }
    g_fps_frames++;
    const Uint64 now = SDL_GetPerformanceCounter();
    const double secs = (double)(now - g_fps_t0) / (double)SDL_GetPerformanceFrequency();
    if (secs >= 0.5) {
        g_fps = (float)(g_fps_frames / secs);
        g_fps_frames = 0;
        g_fps_t0 = now;
    }
    if (!g_open && !g_set.show_fps) return;
    if (g_cap.active && (double)(now - g_cap.t0) / (double)SDL_GetPerformanceFrequency() >= kCaptureSecs)
        end_capture(nullptr);
    if (g_pad_hold && !g_cap.active && controllers_idle()) g_pad_hold = false;
    ImGuiIO& io = ImGui::GetIO();
    if (g_cap.active || g_pad_hold) io.ConfigFlags &= ~ImGuiConfigFlags_NavEnableGamepad;
    else io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
    ImGui_ImplOpenGL3_NewFrame();
    ImGui_ImplSDL2_NewFrame();
    ImGui::NewFrame();
    if (g_open) draw_menu();
    if (g_set.show_fps) draw_fps();
    ImGui::Render();
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    // GCN_MENU_SHOT=<file.png>: the window as it is about to be shown, menu and all, written
    // once, 300 presented frames in -- with GCN_MENU_OPEN=1, a look at the menu from a run
    // with no one at the keyboard.
    static const char* shot = getenv("GCN_MENU_SHOT");
    static int shot_in = 300;
    if (shot && shot_in > 0 && --shot_in == 0) write_window_png(shot);
}

void shutdown() {
    if (!g_ready) return;
    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplSDL2_Shutdown();
    ImGui::DestroyContext();
    g_ready = false;
}

ShaderSettings shader_settings(const char* settings_path) {
    Settings s;
    parse(s, load_ini(settings_path ? settings_path : ""));
    return {s.shaders, s.shaders_at_start, s.shaders_all_msaa};
}

// The compile screen, one frame of it: "Compiling shaders", `done` of `total`, and `text`.
static void draw_compile_screen(int done, int total, const char* text) {
        int w, h;
        SDL_GL_GetDrawableSize(g_win, &w, &h);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(0, 0, w, h);
        glClearColor(0.08f, 0.09f, 0.11f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplSDL2_NewFrame();
        ImGui::NewFrame();
        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + vp->WorkSize.y * 0.5f),
                                ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowSize(ImVec2(std::min(520.0f, vp->WorkSize.x - 32.0f), 0.0f), ImGuiCond_Always);
        ImGui::Begin("compile_shaders", nullptr,
                     ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                         ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings);
        ImGui::Text("Compiling shaders");
        char label[64];
        snprintf(label, sizeof(label), "%d of %d", done, total);
        ImGui::ProgressBar(total > 0 ? (float)done / (float)total : 0.0f, ImVec2(-1.0f, 0.0f), label);
        ImGui::TextWrapped("%s", text);
        ImGui::End();
        ImGui::Render();
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
        // GCN_MENU_SHOT also takes this screen, 3 frames in: on a cold driver a frame can take
        // seconds.
        static const char* shot = getenv("GCN_MENU_SHOT");
        static int shot_in = 3;
        if (shot && shot_in > 0 && --shot_in == 0) write_window_png(shot);
        SDL_GL_SwapWindow(g_win);
}

bool compile_shaders() {
    if (!g_ready) return true;
    int done = 0, total = 0;
    const Uint64 t0 = SDL_GetPerformanceCounter();
    while (!gx::render_shader_cache_step(12.0, &done, &total)) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            ImGui_ImplSDL2_ProcessEvent(&e);
            keep_device_event(e);
            if (e.type == SDL_QUIT || (e.type == SDL_WINDOWEVENT && e.window.event == SDL_WINDOWEVENT_CLOSE)) return false;
        }
        // Nothing shown for a load that is over in a moment, as one with a warm driver is.
        const double secs = (double)(SDL_GetPerformanceCounter() - t0) / (double)SDL_GetPerformanceFrequency();
        if (secs < 0.25) continue;
        draw_compile_screen(done, total,
                            "This takes a while after an update of the game or of the graphics driver, and a moment "
                            "otherwise. Compiling them now keeps the game from stuttering the first time it draws "
                            "something. It can be turned off in the options menu (F1), Graphics tab: Compile shaders "
                            "at start.");
    }
    requeue_device_events();
    return true;
}

void shader_progress(int done, int total) {
    static Uint64 t0;
    if (!g_ready) return;
    if (done == 0) t0 = SDL_GetPerformanceCounter();
    // The window kept answering, its events left queued for the frontend's loop.
    SDL_PumpEvents();
    const double secs = (double)(SDL_GetPerformanceCounter() - t0) / (double)SDL_GetPerformanceFrequency();
    if (secs < 0.25 || done >= total) return;
    draw_compile_screen(done, total,
                        "The shaders are being prepared for the new anti-aliasing setting, once for each setting: "
                        "the game is paused meanwhile. Preparing all MSAA levels (options menu, Graphics tab) does "
                        "this at the start instead.");
}

bool saved_logs(const char* settings_path) {
    Settings s;
    parse(s, load_ini(settings_path ? settings_path : ""));
    return s.save_logs;
}

bool saved_input_logs(const char* settings_path) {
    Settings s;
    parse(s, load_ini(settings_path ? settings_path : ""));
    return s.input_logs;
}

std::string saved_image(const char* settings_path) {
    const auto ini = load_ini(settings_path ? settings_path : "");
    const auto it = ini.find("general.image");
    return it == ini.end() ? std::string() : it->second;
}

bool first_boot(std::string& image, const FirstBoot& fb) {
    if (!g_ready) return false;
    char path[1024];
    snprintf(path, sizeof(path), "%s", image.c_str());
    std::string checked = "\x01", problem;   // the path last checked, and what was wrong with it
    bool start = false;
    while (!start) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            ImGui_ImplSDL2_ProcessEvent(&e);
            keep_device_event(e);
            if (e.type == SDL_QUIT ||
                (e.type == SDL_WINDOWEVENT && e.window.event == SDL_WINDOWEVENT_CLOSE)) return false;
            if (e.type == SDL_DROPFILE) {
                snprintf(path, sizeof(path), "%s", e.drop.file);
                SDL_free(e.drop.file);
            }
        }
        if (checked != path) {
            checked = path;
            problem = *path ? fb.check(path) : std::string("Choose the disc image.");
        }
        int w, h;
        SDL_GL_GetDrawableSize(g_win, &w, &h);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(0, 0, w, h);
        glClearColor(0.08f, 0.09f, 0.11f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplSDL2_NewFrame();
        ImGui::NewFrame();
        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + vp->WorkSize.y * 0.5f),
                                ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowSize(ImVec2(std::min(640.0f, vp->WorkSize.x - 32.0f), 0.0f), ImGuiCond_Always);
        ImGui::Begin("first_boot", nullptr,
                     ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                         ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings);
        ImGui::SetWindowFontScale(1.5f);
        ImGui::Text("%s", fb.title);
        ImGui::SetWindowFontScale(1.0f);
        ImGui::Separator();
        ImGui::Spacing();
        ImGui::TextWrapped("Your copy of the game. This needs %s, as an .iso, .ciso or .rvz disc image. Choose it below, "
                           "type its path, or drop the file on this window.",
                           fb.wanted.c_str());
        ImGui::SetNextItemWidth(-90.0f);
        ImGui::InputText("##image", path, sizeof(path));
        ImGui::SameLine();
        if (ImGui::Button("Browse...", ImVec2(-1.0f, 0.0f))) {
            const std::string picked = pick_file();
            if (!picked.empty()) snprintf(path, sizeof(path), "%s", picked.c_str());
        }
        ImGui::PushStyleColor(ImGuiCol_Text, problem.empty() ? ImVec4(0.45f, 0.85f, 0.45f, 1.0f) : ImVec4(0.95f, 0.55f, 0.45f, 1.0f));
        ImGui::TextWrapped("%s", problem.empty() ? "This is the right disc." : problem.c_str());
        ImGui::PopStyleColor();
        if (!presets().empty()) {
            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();
            ImGui::Text("Settings");
            const int cur = current_preset();
            for (size_t i = 0; i < presets().size(); i++) {
                if (ImGui::RadioButton(presets()[i].name.c_str(), (int)i == cur) && (int)i != cur) apply_preset(presets()[i]);
                if (!presets()[i].help.empty()) {
                    ImGui::Indent();
                    ImGui::TextDisabled("%s", presets()[i].help.c_str());
                    ImGui::Unindent();
                }
            }
            ImGui::RadioButton("Custom", cur < 0);
            ImGui::Indent();
            ImGui::TextDisabled("%s", kCustomHelp);
            ImGui::Unindent();
        }
        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();
        ImGui::TextWrapped("In the game, F1 opens the options menu: every setting, and these presets, can be changed "
                           "there at any time. F1 or Esc closes it.");
        ImGui::Spacing();
        ImGui::BeginDisabled(!problem.empty());
        if (ImGui::Button("Start", ImVec2(120.0f, 0.0f))) start = true;
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button("Quit", ImVec2(120.0f, 0.0f))) {
            ImGui::End();
            ImGui::Render();
            return false;
        }
        ImGui::End();
        ImGui::Render();
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
        // GCN_MENU_SHOT also takes this screen, 30 frames in.
        static const char* shot = getenv("GCN_MENU_SHOT");
        static int shot_in = 30;
        if (shot && shot_in > 0 && --shot_in == 0) write_window_png(shot);
        SDL_GL_SwapWindow(g_win);
        if (SDL_GetWindowFlags(g_win) & SDL_WINDOW_MINIMIZED) SDL_Delay(50);
        else SDL_Delay(5);
    }
    image = path;
    g_image = path;
    save();
    requeue_device_events();
    return true;
}

}  // namespace menu
