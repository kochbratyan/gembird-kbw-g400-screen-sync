// KBW-G400 Studio — animation constructor presets.
// Versioned, serialisable preset model stored as JSON next to the app config
// (%APPDATA%\pingbo\presets.json).  Presets describe a base layer (pattern +
// colours + timing) and optional reactive overlays; the host compiles them
// into the existing StreamSpec and streams them over Col08 (PC mode only).
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "json.hpp"
#include "kbw_core.hpp"

namespace kbw {

inline constexpr int PRESET_VERSION = 1;

// One animation "layer": pattern type, colours, timing and brightness.
struct PresetBase {
    std::string pattern = "static";
    Rgb color{89, 195, 255};
    Rgb color2{255, 59, 48};
    bool gradient = false;
    Direction direction = Direction::Right;
    double speed = 1.0;       // 0.05..4.0
    double smoothness = 0.5;  // 0..1
    double chase = 0.0;       // 0..1 (0 = chase off)
    int bright = 100;         // 0..100
};

// Optional reactive overlays (same fields as StreamSpec / EffectContext).
struct PresetOverlays {
    bool keys_react = false;
    Rgb key_color{89, 195, 255};
    double key_decay = 0.45;   // 0.05..2.0 s
    double key_strength = 0.8; // 0..1
    KeyMode key_mode = KeyMode::Single;

    bool sound_react = false;
    Rgb sound_color{89, 195, 255};
    double sound_sens = 1.0;   // 0.2..3.0
    double sound_decay = 0.5;  // 0..1
    SoundMode sound_mode = SoundMode::Pulse;

    bool any() const { return keys_react || sound_react; }
};

struct Preset {
    std::string id;
    std::string name;
    int version = PRESET_VERSION;
    PresetBase base;
    PresetOverlays overlays;
};

// Patterns that can be compiled into the live Col08 stream.
bool is_valid_pattern(const std::string& pattern);

// JSON (de)serialisation.  preset_to_json always includes the overlays block
// (used in host -> UI messages); the file writer omits it when both overlays
// are off, because overlays are optional.
nlohmann::json preset_to_json(const Preset& p);
bool preset_from_json(const nlohmann::json& j, Preset& out);

// Preset list plus the id of the last applied preset.
class PresetStore {
public:
    PresetStore() = default;
    explicit PresetStore(std::filesystem::path file);

    void set_path(std::filesystem::path file) { path_ = std::move(file); }
    const std::filesystem::path& path() const { return path_; }

    // Returns false when the file is missing or unreadable; the store is then
    // simply empty (the app starts with no presets, never with an error).
    bool load();
    bool save(std::string& err) const;

    Preset* find(const std::string& id);
    const Preset* find(const std::string& id) const;
    const Preset* active_preset() const;

    std::string next_id() const;
    std::string default_name() const;

    std::vector<Preset> presets;
    std::string active;  // id of the last applied preset, or empty

private:
    std::filesystem::path path_;
};

}  // namespace kbw
