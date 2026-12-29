#include "kbw_presets.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <system_error>

namespace kbw {

using json = nlohmann::json;
using ojson = nlohmann::ordered_json;

namespace {

const char* const kPatterns[] = {
    "static", "breathing", "rainbow", "wave", "marquee",
    "gradient", "centerwave", "sparkle", "perkey_rainbow",
};

const char* direction_str(Direction d) {
    switch (d) {
        case Direction::Left: return "left";
        case Direction::Up: return "up";
        case Direction::Down: return "down";
        case Direction::Right:
        default: return "right";
    }
}

Direction parse_direction(const json& j, Direction fb) {
    if (j.is_string()) {
        const std::string s = j.get<std::string>();
        if (s == "right") return Direction::Right;
        if (s == "left") return Direction::Left;
        if (s == "up") return Direction::Up;
        if (s == "down") return Direction::Down;
        return fb;
    }
    if (j.is_number_integer()) {
        const int v = j.get<int>();
        if (v >= 0 && v <= 3) return (Direction)v;
    }
    return fb;
}

const char* key_mode_str(KeyMode m) {
    return m == KeyMode::Wave ? "wave" : "single";
}

KeyMode parse_key_mode(const json& j, KeyMode fb) {
    if (j.is_string()) {
        const std::string s = j.get<std::string>();
        if (s == "single") return KeyMode::Single;
        if (s == "wave") return KeyMode::Wave;
        return fb;
    }
    if (j.is_number_integer()) {
        const int v = j.get<int>();
        if (v == 0) return KeyMode::Single;
        if (v == 1) return KeyMode::Wave;
    }
    return fb;
}

const char* sound_mode_str(SoundMode m) {
    switch (m) {
        case SoundMode::Spectrum: return "spectrum";
        case SoundMode::BassWave: return "bass";
        case SoundMode::Pulse:
        default: return "pulse";
    }
}

SoundMode parse_sound_mode(const json& j, SoundMode fb) {
    if (j.is_string()) {
        const std::string s = j.get<std::string>();
        if (s == "pulse") return SoundMode::Pulse;
        if (s == "spectrum") return SoundMode::Spectrum;
        if (s == "bass" || s == "basswave") return SoundMode::BassWave;
        return fb;
    }
    if (j.is_number_integer()) {
        const int v = j.get<int>();
        if (v == 0) return SoundMode::Pulse;
        if (v == 1) return SoundMode::Spectrum;
        if (v == 2) return SoundMode::BassWave;
    }
    return fb;
}

json color_json(const Rgb& c) {
    return json::array({c[0], c[1], c[2]});
}

Rgb parse_color(const json& j, Rgb fb) {
    if (!j.is_array() || j.size() < 3) return fb;
    Rgb c{};
    for (int i = 0; i < 3; ++i) {
        if (!j[i].is_number()) return fb;
        c[i] = (uint8_t)std::clamp(j[i].get<int>(), 0, 255);
    }
    return c;
}

double number_or(const json& j, const char* key, double fb) {
    if (j.is_object() && j.contains(key) && j[key].is_number()) return j[key].get<double>();
    return fb;
}

bool flag_or(const json& j, const char* key, bool fb) {
    if (j.is_object() && j.contains(key)) {
        if (j[key].is_boolean()) return j[key].get<bool>();
        if (j[key].is_number()) return j[key].get<double>() >= 0.5;
    }
    return fb;
}

ojson base_to_file_json(const PresetBase& b) {
    ojson o;
    o["pattern"] = b.pattern;
    o["color"] = ojson::array({b.color[0], b.color[1], b.color[2]});
    o["color2"] = ojson::array({b.color2[0], b.color2[1], b.color2[2]});
    o["gradient"] = b.gradient;
    o["direction"] = direction_str(b.direction);
    o["speed"] = b.speed;
    o["smoothness"] = b.smoothness;
    o["chase"] = b.chase;
    o["bright"] = b.bright;
    return o;
}

ojson overlays_to_file_json(const PresetOverlays& o) {
    ojson j;
    j["keysReact"] = o.keys_react;
    j["keyColor"] = ojson::array({o.key_color[0], o.key_color[1], o.key_color[2]});
    j["keyDecay"] = o.key_decay;
    j["keyStrength"] = o.key_strength;
    j["keyMode"] = key_mode_str(o.key_mode);
    j["soundReact"] = o.sound_react;
    j["soundColor"] = ojson::array({o.sound_color[0], o.sound_color[1], o.sound_color[2]});
    j["soundSens"] = o.sound_sens;
    j["soundDecay"] = o.sound_decay;
    j["soundMode"] = sound_mode_str(o.sound_mode);
    return j;
}

}  // namespace

bool is_valid_pattern(const std::string& pattern) {
    for (const char* p : kPatterns) {
        if (pattern == p) return true;
    }
    return false;
}

json preset_to_json(const Preset& p) {
    json j;
    j["id"] = p.id;
    j["name"] = p.name;
    j["version"] = p.version;
    j["base"] = {
        {"pattern", p.base.pattern},
        {"color", color_json(p.base.color)},
        {"color2", color_json(p.base.color2)},
        {"gradient", p.base.gradient},
        {"direction", direction_str(p.base.direction)},
        {"speed", p.base.speed},
        {"smoothness", p.base.smoothness},
        {"chase", p.base.chase},
        {"bright", p.base.bright},
    };
    j["overlays"] = {
        {"keysReact", p.overlays.keys_react},
        {"keyColor", color_json(p.overlays.key_color)},
        {"keyDecay", p.overlays.key_decay},
        {"keyStrength", p.overlays.key_strength},
        {"keyMode", key_mode_str(p.overlays.key_mode)},
        {"soundReact", p.overlays.sound_react},
        {"soundColor", color_json(p.overlays.sound_color)},
        {"soundSens", p.overlays.sound_sens},
        {"soundDecay", p.overlays.sound_decay},
        {"soundMode", sound_mode_str(p.overlays.sound_mode)},
    };
    return j;
}

bool preset_from_json(const json& j, Preset& out) {
    if (!j.is_object()) return false;
    Preset p;
    if (j.contains("id") && j["id"].is_string()) p.id = j["id"].get<std::string>();
    if (j.contains("name") && j["name"].is_string()) p.name = j["name"].get<std::string>();
    p.version = PRESET_VERSION;

    const json base = j.contains("base") && j["base"].is_object() ? j["base"] : json::object();
    if (base.contains("pattern") && base["pattern"].is_string()) {
        const std::string pat = base["pattern"].get<std::string>();
        p.base.pattern = is_valid_pattern(pat) ? pat : "static";
    }
    if (base.contains("color")) p.base.color = parse_color(base["color"], p.base.color);
    if (base.contains("color2")) p.base.color2 = parse_color(base["color2"], p.base.color2);
    p.base.gradient = flag_or(base, "gradient", p.base.gradient);
    if (base.contains("direction")) p.base.direction = parse_direction(base["direction"], p.base.direction);
    p.base.speed = std::clamp(number_or(base, "speed", p.base.speed), 0.05, 4.0);
    p.base.smoothness = std::clamp(number_or(base, "smoothness", p.base.smoothness), 0.0, 1.0);
    p.base.chase = std::clamp(number_or(base, "chase", p.base.chase), 0.0, 1.0);
    p.base.bright = std::clamp((int)std::lround(number_or(base, "bright", (double)p.base.bright)), 0, 100);

    if (j.contains("overlays") && j["overlays"].is_object()) {
        const json& ov = j["overlays"];
        p.overlays.keys_react = flag_or(ov, "keysReact", p.overlays.keys_react);
        if (ov.contains("keyColor")) p.overlays.key_color = parse_color(ov["keyColor"], p.overlays.key_color);
        p.overlays.key_decay = std::clamp(number_or(ov, "keyDecay", p.overlays.key_decay), 0.05, 2.0);
        p.overlays.key_strength = std::clamp(number_or(ov, "keyStrength", p.overlays.key_strength), 0.0, 1.0);
        if (ov.contains("keyMode")) p.overlays.key_mode = parse_key_mode(ov["keyMode"], p.overlays.key_mode);

        p.overlays.sound_react = flag_or(ov, "soundReact", p.overlays.sound_react);
        if (ov.contains("soundColor")) p.overlays.sound_color = parse_color(ov["soundColor"], p.overlays.sound_color);
        p.overlays.sound_sens = std::clamp(number_or(ov, "soundSens", p.overlays.sound_sens), 0.2, 3.0);
        p.overlays.sound_decay = std::clamp(number_or(ov, "soundDecay", p.overlays.sound_decay), 0.0, 1.0);
        if (ov.contains("soundMode")) p.overlays.sound_mode = parse_sound_mode(ov["soundMode"], p.overlays.sound_mode);
    }

    out = std::move(p);
    return true;
}

PresetStore::PresetStore(std::filesystem::path file) : path_(std::move(file)) {}

Preset* PresetStore::find(const std::string& id) {
    if (id.empty()) return nullptr;
    for (auto& p : presets) {
        if (p.id == id) return &p;
    }
    return nullptr;
}

const Preset* PresetStore::find(const std::string& id) const {
    if (id.empty()) return nullptr;
    for (const auto& p : presets) {
        if (p.id == id) return &p;
    }
    return nullptr;
}

const Preset* PresetStore::active_preset() const {
    return find(active);
}

std::string PresetStore::next_id() const {
    static unsigned seq = 0;
    for (;;) {
        ++seq;
        const auto tick = (uint64_t)std::chrono::steady_clock::now().time_since_epoch().count();
        char buf[32];
        std::snprintf(buf, sizeof(buf), "p_%08llx%04x",
                      (unsigned long long)((tick >> 6) & 0xffffffffULL), seq & 0xffffu);
        std::string id(buf);
        if (!find(id)) return id;
    }
}

std::string PresetStore::default_name() const {
    for (int n = 1;; ++n) {
        const std::string candidate = "Пресет " + std::to_string(n);
        bool used = false;
        for (const auto& p : presets) {
            if (p.name == candidate) {
                used = true;
                break;
            }
        }
        if (!used) return candidate;
    }
}

bool PresetStore::load() {
    presets.clear();
    active.clear();
    if (path_.empty()) return false;
    std::ifstream f(path_, std::ios::binary);
    if (!f) return false;
    const std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (text.empty()) return false;
    json doc;
    try {
        doc = json::parse(text);
    } catch (...) {
        return false;
    }
    if (!doc.is_object()) return false;

    if (doc.contains("active") && doc["active"].is_string()) {
        active = doc["active"].get<std::string>();
    }
    if (doc.contains("presets") && doc["presets"].is_array()) {
        for (const auto& item : doc["presets"]) {
            Preset p;
            if (!preset_from_json(item, p)) continue;
            if (p.id.empty() || find(p.id)) p.id = next_id();
            if (p.name.empty()) p.name = default_name();
            presets.push_back(std::move(p));
        }
    }
    if (!active.empty() && !find(active)) active.clear();
    return true;
}

bool PresetStore::save(std::string& err) const {
    err.clear();
    if (path_.empty()) {
        err = "путь к файлу пресетов не задан";
        return false;
    }
    std::error_code ec;
    if (path_.has_parent_path()) std::filesystem::create_directories(path_.parent_path(), ec);
    if (ec) {
        err = "не удалось создать папку";
        return false;
    }

    ojson doc;
    doc["version"] = PRESET_VERSION;
    doc["active"] = active;
    doc["presets"] = ojson::array();
    for (const auto& p : presets) {
        ojson item;
        item["id"] = p.id;
        item["name"] = p.name;
        item["version"] = PRESET_VERSION;
        item["base"] = base_to_file_json(p.base);
        if (p.overlays.any()) item["overlays"] = overlays_to_file_json(p.overlays);
        doc["presets"].push_back(std::move(item));
    }

    std::ofstream f(path_, std::ios::binary | std::ios::trunc);
    if (!f) {
        err = "не удалось открыть файл на запись";
        return false;
    }
    const std::string out = doc.dump(2) + "\n";
    f.write(out.data(), (std::streamsize)out.size());
    if (!f) {
        err = "ошибка записи файла";
        return false;
    }
    return true;
}

}  // namespace kbw
