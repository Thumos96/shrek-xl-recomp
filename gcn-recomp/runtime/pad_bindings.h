// The desktop's mapping of the keyboard and the game controller to the GameCube pad: one
// binding per GameCube input for each, which the options menu's Controls tab changes and
// settings.ini keeps under [controls]. The defaults are the mapping the frontend always had.
//
// It is applied to the live pad only. The input log records the pad state the game polled
// (input_log.h), after this mapping, so a replay plays the same whatever the bindings are.
// controls.txt (input_map.h) is applied on top, as before.
//
// settings.ini, [controls]: only what differs from the defaults is written, so a file
// without the section, or without a key, has the defaults.
//   keyboard_<input> = <SDL scancode name, as controls.txt spells keys> | none
//   controller_<input> = <SDL controller button> | <axis>+ | <axis>- | <axis> [reversed] | none
//   stick_deadzone, cstick_deadzone = <percent of the stick's travel that reads as centred>
//   trigger_threshold = <percent of an analog trigger's travel where L or R clicks>
// <input> is a b x y z start dpad_up dpad_down dpad_left dpad_right l r l_analog r_analog,
// and for the keyboard stick_up stick_down stick_left stick_right and cstick_..., for the
// controller stick_x stick_y cstick_x cstick_y. Controller names are SDL's: a b x y back
// guide start leftstick rightstick leftshoulder rightshoulder dpup dpdown dpleft dpright;
// axes leftx lefty rightx righty lefttrigger righttrigger. <axis>+ is the half of an axis
// from its centre towards SDL's positive end (right on a stick's X, down on its Y); a
// whole axis on a GameCube stick axis is `reversed` when its positive end pushes that
// stick left or down.
#pragma once
#include "hw/pad.h"
#include <map>
#include <string>
#include <utility>
#include <vector>

struct _SDL_GameController;

namespace bindings {

enum class Device { Keyboard, Controller };

enum class Input {
    A, B, X, Y, Z, Start, DUp, DDown, DLeft, DRight,
    L, R,               // the trigger's click: a key or button presses it all the way, analog too
    LAnalog, RAnalog,   // the trigger's travel
    StickUp, StickDown, StickLeft, StickRight,   // keys
    CUp, CDown, CLeft, CRight,
    StickX, StickY, CX, CY,                      // controller axes
    Count
};
constexpr int kInputs = (int)Input::Count;

struct Source {
    enum Kind : unsigned char { None, Key, Button, AxisHalf, Axis };
    Kind kind = None;
    int code = 0;   // SDL_Scancode, SDL_GameControllerButton or SDL_GameControllerAxis
    // AxisHalf: the half, +1 towards SDL's positive end. Axis: -1 turns it round onto the
    // GameCube's axis, as a stick's Y is by default (SDL's is positive downwards).
    int sign = 1;
    bool operator==(const Source& o) const { return kind == o.kind && code == o.code && (kind < AxisHalf || sign == o.sign); }
    bool operator!=(const Source& o) const { return !(*this == o); }
};

// The full travel of a controller axis is 32767.
struct Bindings {
    Source key[kInputs], pad[kInputs];
    int stick_deadzone = 4000;      // the main stick reads as centred until an axis passes this
    int cstick_deadzone = 1000;
    int trigger_threshold = 30000;  // an analog trigger bound to L or R clicks past this
};

// The mapping the frontend has always had.
Bindings defaults();
// The bindings in force, which the menu changes.
Bindings& current();

// Whether `in` has a binding on `dev`: the keyboard moves a stick by its four directions,
// a controller by an axis each way.
bool applies(Device dev, Input in);
const char* input_label(Input in);   // as the menu lists it
std::string source_label(Device dev, Input in, const Source& s);

// settings.ini: reads `controls.<key>` from `ini` (as the menu's reader keeps keys), and
// gives the [controls] lines that differ from the defaults.
void load(const std::map<std::string, std::string>& ini);
std::vector<std::pair<std::string, std::string>> collect();

// The keyboard and `ctrl` (may be null) through the bindings, merged into `p`: buttons are
// added, the analog triggers take the larger, and a stick is set only while it is pushed.
void apply(PadState& p, _SDL_GameController* ctrl);

// The controller the frontend reads for the game, for the menu to name.
void set_controller(_SDL_GameController* ctrl);
_SDL_GameController* controller();

}  // namespace bindings
