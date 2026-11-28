// Switches a game project offers the player (menu::add_toggle). The registry is part of
// the core runtime, so a game's sources link in every target; the desktop's options menu
// (menu.h) shows them, loads and saves them, and calls `apply` with their values. Where
// there is no menu they keep the defaults their code starts with.
#pragma once
#include <string>
#include <utility>
#include <vector>

namespace menu {

// A game's switch: `apply` is called with its value when the menu starts (from
// settings.ini, else `def`) and whenever it changes. `section` is the menu's tab it is
// listed in: "Display", "Graphics" (the default) or "Emulation".
//
// A switch that changes what the game does, not only how it looks (`logged`), is input as
// much as the pad is, and its state is part of the run: it is recorded in the input log
// and a replay sets it as it was (input_log.h, input_option_*). Its code must start in the
// state `def` gives, its `apply` runs on the guest thread at a pad poll (or before the
// guest starts), and while a replay holds it the menu shows it but does not change it.
using ToggleFn = void (*)(bool on);
void add_toggle(const char* key, const char* label, const char* help, bool def, ToggleFn apply,
                const char* section = "Graphics", bool logged = false);

struct Toggle {
    std::string key, label, help, section;
    bool value;     // as set (settings.ini, the menu); a replay may hold a logged one otherwise
    ToggleFn apply;
    bool def, logged;
};
std::vector<Toggle>& toggles();
Toggle* find_toggle(const char* key);

// A switch's earlier key, for a switch that was renamed or had its sense turned round:
// a settings.ini or input log that names `old_key` sets `key`, to the opposite value when
// `inverted`. A file that names both keeps `key`'s own value.
void add_toggle_alias(const char* old_key, const char* key, bool inverted);
// If `key` is an alias, rewrites `key` and `value` to the switch's own; false otherwise.
bool resolve_toggle_alias(std::string& key, bool& value);

// A set of settings the player can pick in one go: on the first-boot screen and at the top
// of the options menu. Each value is named as settings.ini names it, "section.key" -- the
// runtime's own ("graphics.per_pixel_lighting", "emulation.refresh_rate", ...) and the
// game's switches ("game.<key>"). The menu shows the preset the settings match (every value
// it names), and "Custom" when they match none. A game project defines its own, in the
// order it wants them listed; with none the menu shows no presets.
struct Preset {
    std::string name, help;
    std::vector<std::pair<std::string, std::string>> values;
};
void add_preset(const char* name, const char* help, std::vector<std::pair<std::string, std::string>> values);
std::vector<Preset>& presets();

}  // namespace menu
