// See pad_bindings.h.
#include "pad_bindings.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
// After the standard headers: SDL_endian.h trips over clang's intrinsics otherwise.
#include <SDL.h>

namespace bindings {
namespace {

struct InputInfo {
    const char* key;     // in settings.ini, after keyboard_ / controller_
    const char* label;   // in the menu
};
const InputInfo kInfo[kInputs] = {
    {"a", "A"}, {"b", "B"}, {"x", "X"}, {"y", "Y"}, {"z", "Z"}, {"start", "Start"},
    {"dpad_up", "D-pad up"}, {"dpad_down", "D-pad down"}, {"dpad_left", "D-pad left"}, {"dpad_right", "D-pad right"},
    {"l", "L (click)"}, {"r", "R (click)"}, {"l_analog", "L (analog)"}, {"r_analog", "R (analog)"},
    {"stick_up", "Main stick up"}, {"stick_down", "Main stick down"},
    {"stick_left", "Main stick left"}, {"stick_right", "Main stick right"},
    {"cstick_up", "C-stick up"}, {"cstick_down", "C-stick down"},
    {"cstick_left", "C-stick left"}, {"cstick_right", "C-stick right"},
    {"stick_x", "Main stick left/right"}, {"stick_y", "Main stick up/down"},
    {"cstick_x", "C-stick left/right"}, {"cstick_y", "C-stick up/down"},
};

Source key(SDL_Scancode sc) { return {Source::Key, (int)sc, 1}; }
Source button(SDL_GameControllerButton b) { return {Source::Button, (int)b, 1}; }
Source half(SDL_GameControllerAxis a, int sign) { return {Source::AxisHalf, (int)a, sign}; }
Source axis(SDL_GameControllerAxis a, int sign) { return {Source::Axis, (int)a, sign}; }

// SDL's stick Y axes are positive downwards, the GameCube's upwards: turned round is their
// natural way onto a GameCube stick's Y.
int natural_sign(int a) { return (a == SDL_CONTROLLER_AXIS_LEFTY || a == SDL_CONTROLLER_AXIS_RIGHTY) ? -1 : 1; }
bool is_trigger(int a) { return a == SDL_CONTROLLER_AXIS_TRIGGERLEFT || a == SDL_CONTROLLER_AXIS_TRIGGERRIGHT; }
bool is_stick_axis(Input in) { return in == Input::StickX || in == Input::StickY || in == Input::CX || in == Input::CY; }
bool is_stick_dir(Input in) { return in >= Input::StickUp && in <= Input::CRight; }

Bindings g_cur = defaults();
SDL_GameController* g_ctrl;

uint8_t axis_to_u8(int v, bool invert) {
    float f = v / 32767.0f;
    if (invert) f = -f;
    int r = 128 + (int)(f * 100.0f);
    return (uint8_t)std::clamp(r, 0, 255);
}

// Percent of the travel, as settings.ini spells a dead zone: three decimals bring back the
// same whole unit of the 32767.
std::string percent(int units) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%.3f", units * 100.0 / 32767.0);
    return buf;
}
int units(const std::string& pct) { return std::clamp((int)std::lround(atof(pct.c_str()) * 32767.0 / 100.0), 0, 32767); }

std::string spell(Device dev, const Source& s) {
    switch (s.kind) {
    case Source::None: return "none";
    case Source::Key: {
        const char* n = SDL_GetScancodeName((SDL_Scancode)s.code);
        return n && *n ? std::string(n) : "none";
    }
    case Source::Button: {
        const char* n = SDL_GameControllerGetStringForButton((SDL_GameControllerButton)s.code);
        return n ? std::string(n) : "none";
    }
    case Source::AxisHalf: case Source::Axis: {
        const char* n = SDL_GameControllerGetStringForAxis((SDL_GameControllerAxis)s.code);
        if (!n) return "none";
        if (s.kind == Source::AxisHalf) return std::string(n) + (s.sign < 0 ? "-" : "+");
        return std::string(n) + (s.sign != natural_sign(s.code) ? " reversed" : "");
    }
    }
    (void)dev;
    return "none";
}

// The other way; false for what is not a source of `dev` for `in`.
bool unspell(Device dev, Input in, std::string v, Source& out) {
    while (!v.empty() && (v.back() == ' ' || v.back() == '\t')) v.pop_back();
    if (v == "none" || v.empty()) {
        out = Source{};
        return true;
    }
    if (dev == Device::Keyboard) {
        const SDL_Scancode sc = SDL_GetScancodeFromName(v.c_str());
        if (sc == SDL_SCANCODE_UNKNOWN) return false;
        out = key(sc);
        return true;
    }
    if (is_stick_axis(in)) {
        bool reversed = false;
        const size_t sp = v.find(' ');
        if (sp != std::string::npos) {
            if (v.substr(sp + 1) != "reversed") return false;
            reversed = true;
            v = v.substr(0, sp);
        }
        const SDL_GameControllerAxis a = SDL_GameControllerGetAxisFromString(v.c_str());
        if (a == SDL_CONTROLLER_AXIS_INVALID) return false;
        out = axis(a, natural_sign(a) * (reversed ? -1 : 1));
        return true;
    }
    if (v.back() == '+' || v.back() == '-') {
        const int sign = v.back() == '-' ? -1 : 1;
        v.pop_back();
        const SDL_GameControllerAxis a = SDL_GameControllerGetAxisFromString(v.c_str());
        if (a == SDL_CONTROLLER_AXIS_INVALID) return false;
        out = half(a, sign);
        return true;
    }
    const SDL_GameControllerButton b = SDL_GameControllerGetButtonFromString(v.c_str());
    if (b == SDL_CONTROLLER_BUTTON_INVALID) return false;
    out = button(b);
    return true;
}

std::string ini_key(Device dev, Input in) {
    return std::string(dev == Device::Keyboard ? "keyboard_" : "controller_") + kInfo[(int)in].key;
}

}  // namespace

Bindings defaults() {
    Bindings b;
    auto K = [&](Input in, SDL_Scancode sc) { b.key[(int)in] = key(sc); };
    auto P = [&](Input in, Source s) { b.pad[(int)in] = s; };
    K(Input::Start, SDL_SCANCODE_RETURN);
    K(Input::A, SDL_SCANCODE_X);
    K(Input::B, SDL_SCANCODE_Z);
    K(Input::X, SDL_SCANCODE_C);
    K(Input::Y, SDL_SCANCODE_S);
    K(Input::Z, SDL_SCANCODE_D);
    K(Input::L, SDL_SCANCODE_Q);
    K(Input::R, SDL_SCANCODE_W);
    K(Input::DUp, SDL_SCANCODE_I);
    K(Input::DDown, SDL_SCANCODE_K);
    K(Input::DLeft, SDL_SCANCODE_J);
    K(Input::DRight, SDL_SCANCODE_L);
    K(Input::StickLeft, SDL_SCANCODE_LEFT);
    K(Input::StickRight, SDL_SCANCODE_RIGHT);
    K(Input::StickUp, SDL_SCANCODE_UP);
    K(Input::StickDown, SDL_SCANCODE_DOWN);
    P(Input::A, button(SDL_CONTROLLER_BUTTON_A));
    P(Input::B, button(SDL_CONTROLLER_BUTTON_X));
    P(Input::X, button(SDL_CONTROLLER_BUTTON_B));
    P(Input::Y, button(SDL_CONTROLLER_BUTTON_Y));
    P(Input::Start, button(SDL_CONTROLLER_BUTTON_START));
    P(Input::Z, button(SDL_CONTROLLER_BUTTON_RIGHTSHOULDER));
    P(Input::DUp, button(SDL_CONTROLLER_BUTTON_DPAD_UP));
    P(Input::DDown, button(SDL_CONTROLLER_BUTTON_DPAD_DOWN));
    P(Input::DLeft, button(SDL_CONTROLLER_BUTTON_DPAD_LEFT));
    P(Input::DRight, button(SDL_CONTROLLER_BUTTON_DPAD_RIGHT));
    P(Input::StickX, axis(SDL_CONTROLLER_AXIS_LEFTX, 1));
    P(Input::StickY, axis(SDL_CONTROLLER_AXIS_LEFTY, -1));
    P(Input::CX, axis(SDL_CONTROLLER_AXIS_RIGHTX, 1));
    P(Input::CY, axis(SDL_CONTROLLER_AXIS_RIGHTY, -1));
    P(Input::L, half(SDL_CONTROLLER_AXIS_TRIGGERLEFT, 1));
    P(Input::R, half(SDL_CONTROLLER_AXIS_TRIGGERRIGHT, 1));
    P(Input::LAnalog, half(SDL_CONTROLLER_AXIS_TRIGGERLEFT, 1));
    P(Input::RAnalog, half(SDL_CONTROLLER_AXIS_TRIGGERRIGHT, 1));
    return b;
}

Bindings& current() { return g_cur; }

bool applies(Device dev, Input in) {
    return dev == Device::Keyboard ? !is_stick_axis(in) : !is_stick_dir(in);
}

const char* input_label(Input in) { return kInfo[(int)in].label; }

std::string source_label(Device dev, Input in, const Source& s) {
    if (s.kind == Source::None) return "-";
    if (s.kind == Source::Key) {
        const char* n = SDL_GetScancodeName((SDL_Scancode)s.code);
        return n && *n ? std::string(n) : "Key " + std::to_string(s.code);
    }
    (void)dev;
    // The controller's own names where SDL can tell them apart: a PlayStation pad's, else
    // an Xbox pad's, which is how SDL names every controller's buttons by position.
    SDL_GameControllerType type = g_ctrl ? SDL_GameControllerGetType(g_ctrl) : SDL_CONTROLLER_TYPE_UNKNOWN;
    const bool ps = type == SDL_CONTROLLER_TYPE_PS3 || type == SDL_CONTROLLER_TYPE_PS4 || type == SDL_CONTROLLER_TYPE_PS5;
    if (s.kind == Source::Button) {
        switch (s.code) {
        case SDL_CONTROLLER_BUTTON_A: return ps ? "Cross" : "A";
        case SDL_CONTROLLER_BUTTON_B: return ps ? "Circle" : "B";
        case SDL_CONTROLLER_BUTTON_X: return ps ? "Square" : "X";
        case SDL_CONTROLLER_BUTTON_Y: return ps ? "Triangle" : "Y";
        case SDL_CONTROLLER_BUTTON_BACK: return ps ? "Select" : "Back";
        case SDL_CONTROLLER_BUTTON_GUIDE: return ps ? "PS" : "Guide";
        case SDL_CONTROLLER_BUTTON_START: return ps ? "Options" : "Start";
        case SDL_CONTROLLER_BUTTON_LEFTSTICK: return ps ? "L3" : "Left stick click";
        case SDL_CONTROLLER_BUTTON_RIGHTSTICK: return ps ? "R3" : "Right stick click";
        case SDL_CONTROLLER_BUTTON_LEFTSHOULDER: return ps ? "L1" : "LB";
        case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER: return ps ? "R1" : "RB";
        case SDL_CONTROLLER_BUTTON_DPAD_UP: return "D-pad up";
        case SDL_CONTROLLER_BUTTON_DPAD_DOWN: return "D-pad down";
        case SDL_CONTROLLER_BUTTON_DPAD_LEFT: return "D-pad left";
        case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: return "D-pad right";
        default: {
            const char* n = SDL_GameControllerGetStringForButton((SDL_GameControllerButton)s.code);
            return n ? n : "?";
        }
        }
    }
    const int a = s.code;
    const char* stick = a <= SDL_CONTROLLER_AXIS_LEFTY ? "Left stick" : "Right stick";
    if (is_trigger(a)) {
        const char* t = a == SDL_CONTROLLER_AXIS_TRIGGERLEFT ? (ps ? "L2" : "LT") : (ps ? "R2" : "RT");
        if (s.kind == Source::AxisHalf && s.sign < 0) return std::string(t) + " (released)";
        if (s.kind == Source::Axis && s.sign < 0) return std::string(t) + ", reversed";
        return t;
    }
    const bool y = a == SDL_CONTROLLER_AXIS_LEFTY || a == SDL_CONTROLLER_AXIS_RIGHTY;
    if (s.kind == Source::AxisHalf)
        return std::string(stick) + (y ? (s.sign < 0 ? " up" : " down") : (s.sign < 0 ? " left" : " right"));
    std::string l = std::string(stick) + (y ? " up/down" : " left/right");
    if (s.sign != natural_sign(a)) l += ", reversed";
    (void)in;
    return l;
}

void load(const std::map<std::string, std::string>& ini) {
    g_cur = defaults();
    for (Device dev : {Device::Keyboard, Device::Controller})
        for (int i = 0; i < kInputs; i++) {
            const Input in = (Input)i;
            if (!applies(dev, in)) continue;
            const auto it = ini.find("controls." + ini_key(dev, in));
            if (it == ini.end()) continue;
            Source s;
            if (unspell(dev, in, it->second, s)) (dev == Device::Keyboard ? g_cur.key : g_cur.pad)[i] = s;
            else fprintf(stderr, "[controls] settings.ini: %s=%s is not a %s binding; the default stays\n",
                         ini_key(dev, in).c_str(), it->second.c_str(), dev == Device::Keyboard ? "key" : "controller");
        }
    auto num = [&](const char* k, int& out) {
        const auto it = ini.find(std::string("controls.") + k);
        if (it != ini.end()) out = units(it->second);
    };
    num("stick_deadzone", g_cur.stick_deadzone);
    num("cstick_deadzone", g_cur.cstick_deadzone);
    num("trigger_threshold", g_cur.trigger_threshold);
}

std::vector<std::pair<std::string, std::string>> collect() {
    std::vector<std::pair<std::string, std::string>> v;
    const Bindings d = defaults();
    for (Device dev : {Device::Keyboard, Device::Controller})
        for (int i = 0; i < kInputs; i++) {
            const Input in = (Input)i;
            if (!applies(dev, in)) continue;
            const Source& s = (dev == Device::Keyboard ? g_cur.key : g_cur.pad)[i];
            const Source& ds = (dev == Device::Keyboard ? d.key : d.pad)[i];
            if (s != ds) v.emplace_back(ini_key(dev, in), spell(dev, s));
        }
    if (g_cur.stick_deadzone != d.stick_deadzone) v.emplace_back("stick_deadzone", percent(g_cur.stick_deadzone));
    if (g_cur.cstick_deadzone != d.cstick_deadzone) v.emplace_back("cstick_deadzone", percent(g_cur.cstick_deadzone));
    if (g_cur.trigger_threshold != d.trigger_threshold)
        v.emplace_back("trigger_threshold", percent(g_cur.trigger_threshold));
    return v;
}

void apply(PadState& p, SDL_GameController* ctrl) {
    const Bindings& b = g_cur;
    static const struct { Input in; uint16_t bit; } kButtons[] = {
        {Input::A, PAD_A}, {Input::B, PAD_B}, {Input::X, PAD_X}, {Input::Y, PAD_Y}, {Input::Z, PAD_Z},
        {Input::Start, PAD_START}, {Input::DUp, PAD_UP}, {Input::DDown, PAD_DOWN}, {Input::DLeft, PAD_LEFT},
        {Input::DRight, PAD_RIGHT},
    };

    // The keyboard.
    int nkeys = 0;
    const uint8_t* k = SDL_GetKeyboardState(&nkeys);
    auto down = [&](Input in) {
        const Source& s = b.key[(int)in];
        return s.kind == Source::Key && s.code > 0 && s.code < nkeys && k[s.code];
    };
    for (const auto& e : kButtons)
        if (down(e.in)) p.buttons |= e.bit;
    if (down(Input::L)) { p.buttons |= PAD_L; p.trig_l = 255; }
    if (down(Input::R)) { p.buttons |= PAD_R; p.trig_r = 255; }
    if (down(Input::LAnalog)) p.trig_l = 255;
    if (down(Input::RAnalog)) p.trig_r = 255;
    auto key_stick = [&](Input up, Input dn, Input lf, Input rt, uint8_t& x, uint8_t& y) {
        int sx = 0, sy = 0;
        if (down(lf)) sx -= 100;
        if (down(rt)) sx += 100;
        if (down(up)) sy += 100;
        if (down(dn)) sy -= 100;
        if (sx || sy) {
            x = (uint8_t)(128 + sx);
            y = (uint8_t)(128 + sy);
        }
    };
    key_stick(Input::StickUp, Input::StickDown, Input::StickLeft, Input::StickRight, p.stick_x, p.stick_y);
    key_stick(Input::CUp, Input::CDown, Input::CLeft, Input::CRight, p.cstick_x, p.cstick_y);

    if (!ctrl) return;
    // The controller. An axis's half reads 0 to 32767 from the centre out.
    auto half_value = [&](const Source& s) {
        const int v = SDL_GameControllerGetAxis(ctrl, (SDL_GameControllerAxis)s.code) * s.sign;
        return std::clamp(v, 0, 32767);
    };
    // A digital input: a button, or an axis's half past the trigger threshold (a trigger)
    // or half way (a stick).
    auto pressed = [&](Input in) {
        const Source& s = b.pad[(int)in];
        if (s.kind == Source::Button) return SDL_GameControllerGetButton(ctrl, (SDL_GameControllerButton)s.code) != 0;
        if (s.kind == Source::AxisHalf) return half_value(s) > (is_trigger(s.code) ? b.trigger_threshold : 16384);
        return false;
    };
    for (const auto& e : kButtons)
        if (pressed(e.in)) p.buttons |= e.bit;
    auto trigger = [&](Input click, Input travel, uint16_t bit, uint8_t& out) {
        const Source& s = b.pad[(int)travel];
        if (s.kind == Source::AxisHalf) {
            const int v = half_value(s);
            if (v > 1000) out = std::max(out, (uint8_t)(v * 255 / 32767));
        } else if (s.kind == Source::Button && SDL_GameControllerGetButton(ctrl, (SDL_GameControllerButton)s.code)) {
            out = 255;
        }
        if (pressed(click)) {
            p.buttons |= bit;
            if (b.pad[(int)click].kind == Source::Button) out = 255;
        }
    };
    trigger(Input::L, Input::LAnalog, PAD_L, p.trig_l);
    trigger(Input::R, Input::RAnalog, PAD_R, p.trig_r);
    auto stick = [&](Input ix, Input iy, int dz, uint8_t& x, uint8_t& y) {
        const Source& sx = b.pad[(int)ix];
        const Source& sy = b.pad[(int)iy];
        auto raw = [&](const Source& s) {
            return s.kind == Source::Axis || s.kind == Source::AxisHalf
                       ? (int)SDL_GameControllerGetAxis(ctrl, (SDL_GameControllerAxis)s.code) : 0;
        };
        const int vx = raw(sx), vy = raw(sy);
        if (abs(vx) > dz || abs(vy) > dz) {
            x = axis_to_u8(vx, sx.sign < 0);
            y = axis_to_u8(vy, sy.sign < 0);
        }
    };
    stick(Input::StickX, Input::StickY, b.stick_deadzone, p.stick_x, p.stick_y);
    stick(Input::CX, Input::CY, b.cstick_deadzone, p.cstick_x, p.cstick_y);
}

void set_controller(SDL_GameController* ctrl) { g_ctrl = ctrl; }
SDL_GameController* controller() { return g_ctrl; }

}  // namespace bindings
