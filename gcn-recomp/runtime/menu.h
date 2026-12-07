// The desktop's options menu: F1 opens and closes it (Esc closes it too), as do Back and
// Start together on a controller, drawn with Dear ImGui over the game's frame. While it is open the game reads a pad with nothing
// pressed. What it sets is kept in settings.ini beside controls.txt and applied at start.
//
// Display options are the runtime's own. A game project adds options of its own --
// switches only it knows how to make, such as leaving out a lighting pass -- with
// menu::add_toggle from a static initializer; they are shown under the game's title and
// saved with the rest.
#pragma once
// Declared rather than included: SDL.h renames main() unless SDL_MAIN_HANDLED comes first,
// which main.cpp arranges for itself.
struct SDL_Window;
union SDL_Event;
typedef void* SDL_GLContext;
#include "game_options.h"   // menu::add_toggle

namespace menu {

// Reads settings_path and applies it to the window and the renderer. Call once the GL
// context is current and the renderer is initialised at `scale` (the frontend's choice,
// which a resolution in the settings replaces).
void init(SDL_Window* win, SDL_GLContext ctx, const char* settings_path, int scale);
// Every window event, before the frontend acts on it. True when the menu used it (the
// key that toggles it, or anything typed or clicked while it is open).
bool event(const SDL_Event& e);
// The Controls tab's bindings (pad_bindings.h) from settings_path, which the frontend reads
// the keyboard and controller through. Called by the frontend before init, and with no menu
// at all (--vr).
void load_controls(const char* settings_path);
bool is_open();
// Draws the menu (and the FPS counter, if on) into the window's framebuffer, after the
// game's frame and before the swap.
void draw();
void shutdown();

// The first launch: before the game starts, a screen in the window where the player picks
// their copy of the disc (a file dialog, a typed path, or a file dropped on the window),
// which `check` vets against the disc this build was made from; learns that F1 opens the
// options menu; and picks one of the game's presets (menu::add_preset), or Custom. The
// disc's path is saved in settings.ini (general.image), and a later start with no image
// named uses it. Runs its own loop; call after init. True when the player starts the game,
// with `image` the disc; false when they close the window instead.
struct FirstBoot {
    const char* title;                        // the game's
    std::string wanted;                       // the disc it needs, as the player knows it
    std::string (*check)(const char* path);   // "" when `path` is that disc, else what is wrong
};
bool first_boot(std::string& image, const FirstBoot& fb);
// The disc image a settings file names (general.image), or "" -- read before init, to find
// the disc.
std::string saved_image(const char* settings_path);
// Debug > Save input logs as a settings file has it (debug.save_input_logs, off when it does
// not say), read before the start: whether the run writes input logs (input_log.h).
bool saved_input_logs(const char* settings_path);
// Debug > Save logs as a settings file has it (debug.save_logs, off when it does not say),
// read before the start: whether the run writes a log (log_file.h).
bool saved_logs(const char* settings_path);

// The shader settings (Graphics tab) a settings file names, read before init for
// gx::render_init: Shader compilation (gx::render_set_shader_mode) and whether the shader
// cache is built before the game starts (gx::render_set_shader_precompile).
struct ShaderSettings {
    int mode;
    bool at_start;
    bool all_msaa;   // gx::render_set_shader_all_msaa
};
ShaderSettings shader_settings(const char* settings_path);
// Builds the shader cache (gx::render_shader_cache_step, with the renderer told to defer it)
// with its progress shown in the window, if it takes more than a moment. Call after init,
// before the game starts. False when the player closes the window meanwhile.
bool compile_shaders();
// The same screen for warming in the middle of a run (gx::render_set_progress_hook: a change
// of MSAA), shown once it has taken a quarter of a second.
void shader_progress(int done, int total);

}  // namespace menu
