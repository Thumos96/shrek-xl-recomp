// This game's own entries in the options menu (gcn-recomp game_options.h).
//
// Shadows. Each frame the game counts shadow volumes into the red channel of the EFB:
// the level's pair (draws 21-22 in the swamp) and one pair per object, each pair drawn
// with depth test GEQUAL and no depth write (BP 0x40 = 0x0D), adding its vertex colour for
// back faces and reverse-subtracting it for front faces (BP 0x41 0x00F13D, 0x00F93D). The
// lit draws then compare the copied count with 0x80 to decide what the sun reaches.
// Leaving the volumes out keeps the count at 0x80 everywhere: everything is sunlit.
//
// Sun highlights: see below. Shading (the lights) is the runtime's own switch.
#include "game_options.h"
#include "runtime.h"
#include "gx/render.h"
#include "gx/render_gl.h"

namespace {

bool g_shadows = true;

bool skip_shadow_volumes(const gx::PixelState& st) {
    return !g_shadows && (st.bp[0x40] & 0xFF) == 0x0D && (st.bp[0x41] & ~0x800u) == 0x00F13Du;
}

struct Options {
    Options() {
        gx::render_set_draw_filter(skip_shadow_volumes);
        menu::add_toggle("shadows", "Shadows", "Shadows cast by the scenery and characters. Off, everything is in sunlight.",
                         true, [](bool on) { g_shadows = on; });
        // The sun's highlight: a sphere map (texture hash 593d22acf8ddc09c, slot 2 of the lit
        // grass and scenery, ~150 draws a frame at the swamp start) the TEV adds to the lit
        // colour. Black in its place adds nothing.
        menu::add_toggle("sun_highlights", "Sun highlights",
                         "The sun's shine on the grass and the scenery. Off, surfaces have no sun glare.", true,
                         [](bool on) { gx::render_set_texture_override(0x593d22acf8ddc09cull, !on, 0x000000FFu); });
        // Input buffering: the jump state's two counts of its own updates, listed in
        // recomp/steps.txt so that its ground check comes a 60 Hz frame after takeoff at any
        // frame rate (progress.md, "Short hop right after landing"). Off, they count every
        // frame as the game has them, and above 60 FPS a jump pressed within ~70 ms of landing
        // is cut to a short hop. It changes the game, so it is logged: replays play the same
        // either way. For its first day it was "Disable input buffering", the other way round;
        // settings files and input logs from then name it so.
        menu::add_toggle("input_buffering", "Input buffering",
                         "On (recommended): a jump is given a 60 FPS frame before the game checks for the\n"
                         "ground under it, so jumps come out full at any frame rate.\n"
                         "Off: the check comes on the next frame, as the game counts it. Above 60 FPS a jump\n"
                         "pressed just after landing is then often cut short to a small hop. At 60 FPS the two\n"
                         "are the same.\n"
                         "Recorded in the input log, so a replay plays the same either way.",
                         true,
                         [](bool on) {
                             step_set_site_scaled(0x80294EE0u, on);
                             step_set_site_scaled(0x80295EE8u, on);
                             step_set_site_scaled(0x80296200u, on);   // the wall jump's
                             step_set_site_scaled(0x802974E8u, on);
                         },
                         "Emulation", true);
        menu::add_toggle_alias("disable_input_buffering", "input_buffering", true);

        // Loading (gcn-recomp clock_set_loading_after). The game hands over no frames while it
        // loads a level and while the New Game storybook plays; its play never goes 100 ms
        // without one (its longest frames are about 60 ms). The storybook turns its pages by
        // counting retraces, so at 360 Hz it ran six times the console's pace, and a level's
        // load is CPU work, as long as the CPU speed set makes it (2.8 s at 1x, 0.6 s at 8x
        // with the storybook skipped). Counted as loading, both go at the console's pace;
        // with Fast loading the CPU keeps the speed set during a load, and the storybook, which
        // waits on retraces rather than work, keeps the console's pace all the same. (Not the
        // most there is: the logo movies wait on the clock in a busy loop, and at 64x a
        // desktop kept them at a fourteenth of real time.)
        clock_set_loading_after(0.1);
        menu::add_toggle("fast_loading", "Fast loading",
                         "Off: loading screens take as long as on the console.\n"
                         "On: levels load at the CPU speed set on this tab, like the rest of the game.\n"
                         "Recorded in the input log, so a replay plays the same either way.",
                         false, [](bool on) { clock_set_fast_loading(on); }, "Emulation", true);

        // Presets (first-boot screen, top of the options menu). Both name the same settings,
        // so that switching between them leaves nothing of the other behind; window mode,
        // V-Sync and the FPS counter are the player's own and left out.
        menu::add_preset("Original Game", "As on the console: 60 FPS, 4:3, 640x480, the game's own lighting.",
                         {{"display.resolution", "1"},
                          {"display.aspect", "4:3"},
                          {"graphics.per_pixel_lighting", "0"},
                          {"graphics.anti_aliasing", "off"},
                          {"graphics.msaa", "off"},
                          {"graphics.anisotropic_filtering", "off"},
                          {"graphics.lighting", "shaded"},
                          {"emulation.cpu_speed", "1.0"},
                          {"emulation.refresh_rate", "60"},
                          {"emulation.unlimited_framerate", "0"},
                          {"emulation.late_frames_at_once", "0"},
                          {"game.shadows", "1"},
                          {"game.sun_highlights", "1"},
                          {"game.input_buffering", "0"},
                          {"game.physics_steps", "0"},
                          {"game.physics_smoothing", "0"},
                          {"game.fast_loading", "0"}});
        menu::add_preset("Modern PC",
                         "Up to 144 FPS, 16:9 widescreen, 1920x1440 with 4x MSAA and FXAA, 16x anisotropic filtering, per-pixel lighting, a 4x CPU and fast loading.",
                         {{"display.resolution", "3"},
                          {"display.aspect", "16:9"},
                          {"graphics.per_pixel_lighting", "1"},
                          {"graphics.anti_aliasing", "fxaa"},
                          {"graphics.msaa", "4x"},
                          {"graphics.anisotropic_filtering", "16x"},
                          {"graphics.lighting", "shaded"},
                          {"emulation.cpu_speed", "4.0"},
                          {"emulation.refresh_rate", "144"},
                          {"emulation.unlimited_framerate", "0"},
                          {"emulation.late_frames_at_once", "1"},
                          {"game.shadows", "1"},
                          {"game.sun_highlights", "1"},
                          {"game.input_buffering", "1"},
                          {"game.physics_steps", "1"},
                          {"game.physics_smoothing", "1"},
                          {"game.fast_loading", "1"}});
    }
} g_options;

}  // namespace
