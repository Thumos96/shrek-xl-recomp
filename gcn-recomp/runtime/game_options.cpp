// The registry behind menu::add_toggle (game_options.h).
#include "game_options.h"

namespace menu {

std::vector<Toggle>& toggles() {
    static std::vector<Toggle> t;
    return t;
}

void add_toggle(const char* key, const char* label, const char* help, bool def, ToggleFn apply, const char* section,
                bool logged) {
    toggles().push_back({key, label, help ? help : "", section ? section : "Graphics", def, apply, def, logged});
}

std::vector<Preset>& presets() {
    static std::vector<Preset> p;
    return p;
}

void add_preset(const char* name, const char* help, std::vector<std::pair<std::string, std::string>> values) {
    presets().push_back({name, help ? help : "", std::move(values)});
}

namespace {
struct Alias {
    std::string old_key, key;
    bool inverted;
};
std::vector<Alias>& aliases() {
    static std::vector<Alias> a;
    return a;
}
}  // namespace

void add_toggle_alias(const char* old_key, const char* key, bool inverted) {
    aliases().push_back({old_key, key, inverted});
}

bool resolve_toggle_alias(std::string& key, bool& value) {
    for (const Alias& a : aliases())
        if (a.old_key == key) {
            key = a.key;
            value = a.inverted ? !value : value;
            return true;
        }
    return false;
}

Toggle* find_toggle(const char* key) {
    for (Toggle& t : toggles())
        if (t.key == key) return &t;
    return nullptr;
}

}  // namespace menu
