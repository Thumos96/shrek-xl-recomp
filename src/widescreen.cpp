// Widescreen from the game's own camera (gcn-recomp graphics.md, "Widescreen").
//
// The renderer can widen the picture by narrowing the game's perspective draws, but not
// what the game culls: it leaves out whatever its 4:3 camera does not see, and at 16:9
// scenery and objects were missing at the sides (less so at 16:10). So the game's own
// camera is widened instead, by k = (4/3) / shown aspect, in the two places it uses its
// field of view (recomp/patches.txt):
//
// - Culling. The camera (a static block at 8048A9E8: view matrix, then fov 90 at +0x30, an
//   aspect 4/3 at +0x34, near, far, then the planes) gets its planes from 80074F18, which
//   turns fov and aspect into a vertical field and calls 800760A8(planes, horizontal fov,
//   vertical fov, near, far). At that call (80074F54) the horizontal field becomes
//   2*atan(tan(fov/2) / k): the side planes open by as much as the picture does.
// - Projection. The four callers of MTXPerspective (80048D68: 800195E8, 80019DF4, 8001AB88,
//   80025CA8) pass the viewport's w/h (4/3) as the aspect and fov * h/w as the vertical
//   field. At its entry (80048D88) a call for the full frame gets the shown aspect: the
//   vertical view stays as it was, the horizontal one widens.
//
// Changing the block's fov instead widened both at once but also the game's own lookup into
// the copied shadow count (texture matrix 33), which it builds from the fov at 4:3 and not
// through MTXPerspective or MTXLightPerspective: the shadows on the ground came out a fifth
// too large. Left at 4:3, that lookup is one the renderer recognises and moves with the
// picture, so the renderer keeps the texgens and leaves the projection to the game.
#include "runtime.h"
#include "gx/render.h"
#include <cmath>

namespace {
struct Widescreen {
    Widescreen() { gx::set_widescreen_by_game(true, false); }
} g_widescreen;
}  // namespace

// MTXPerspective(m, fovY = f1, aspect = f2, near = f3, far = f4), at its entry.
extern "C" void ws_perspective(CPU* c) {
    const float k = gx::widescreen_k();
    if (k == 1.0f) return;
    const double aspect = c->f[2].d;
    if (fabs(aspect - 4.0 / 3.0) > 0.01) return;   // not the full frame: a texture's view
    c->f[2].d = (double)(float)(aspect / k);
}

// 800760A8(planes = r3, hfov = f1 (degrees), vfov = f2, near = f3, far = f4), at the call
// that makes the camera's culling planes.
extern "C" void ws_cull(CPU* c) {
    const float k = gx::widescreen_k();
    if (k == 1.0f) return;
    const float deg = 3.14159265f / 180.0f;
    const float h = (float)c->f[1].d;
    if (!(h > 1.0f && h < 179.0f)) return;
    c->f[1].d = (double)(2.0f * atanf(tanf(h * 0.5f * deg) / k) / deg);
}
