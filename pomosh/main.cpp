// KBW-G400 Studio — Win32 host + WebView2.
// Backend: kbw_core (native HID protocol).  UI: ui/index.html + styles.css + app.js
// served from https://app.local/ via SetVirtualHostNameToFolderMapping.

#include <windows.h>
#include <objbase.h>
#include <shlobj.h>
#include <hidusage.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

#include "WebView2.h"
#include "json.hpp"
#include "kbw_core.hpp"
#include "kbw_audio.hpp"
#include "kbw_presets.hpp"

using json = nlohmann::json;
namespace fs = std::filesystem;

// ---------------------------------------------------------------- GUIDs (explicit; MinGW has no __uuidof)

static const GUID IID_Controller2 = {0xc979903e, 0xd4ca, 0x4228, {0x92, 0xeb, 0x47, 0xee, 0x3f, 0xa9, 0x6e, 0xab}};
static const GUID IID_WebView2_3 = {0xA0D6DF20, 0x3B92, 0x416D, {0xAA, 0x0C, 0x43, 0x7A, 0x9C, 0x72, 0x78, 0x57}};

// ---------------------------------------------------------------- Globals

static kbw::Engine g_engine;
static HWND g_hwnd = nullptr;
static ICoreWebView2Controller* g_controller = nullptr;
static ICoreWebView2* g_webview = nullptr;
static std::mutex g_post_mtx;

// Last state known by the UI.
static bool g_connected = false;
static std::string g_mode = "static";
static kbw::Rgb g_color{89, 195, 255};
static kbw::Rgb g_color2{0, 0, 0};
static bool g_gradient = false;
static kbw::Direction g_direction = kbw::Direction::Right;
static double g_smoothness = 0.5;
static double g_chase = 0.0;
static int g_bright = 100;
static double g_speed = 1.0;
static kbw::Rgb g_perkey_base{};
static std::array<kbw::Rgb, kbw::LED_COUNT> g_perkey_leds{};
static std::array<uint8_t, kbw::LED_COUNT> g_perkey_has{};
static bool g_streaming = false;
static int g_fw_effect = -1;
// Reactive overlays (stage 3): parameters shared with the UI.
static bool g_keys_react = false;
static kbw::KeyMode g_key_mode = kbw::KeyMode::Single;
static kbw::Rgb g_key_color{89, 195, 255};
static double g_key_decay = 0.45;
static double g_key_strength = 0.8;
static bool g_sound_react = false;
static kbw::SoundMode g_sound_mode = kbw::SoundMode::Pulse;
static kbw::Rgb g_sound_color{89, 195, 255};
static double g_sound_sens = 1.0;
static double g_sound_decay = 0.5;

// WASAPI loopback worker (declared after g_engine so it can feed Engine::audio_activity()).
static kbw::AudioCapture g_audio_capture(g_engine.audio_activity());
static bool g_audio_posted = false;  // last metrics message had signal/active state

// Stage 4: animation constructor presets (%APPDATA%\pingbo\presets.json).
static kbw::PresetStore g_preset_store;

// ---------------------------------------------------------------- String helpers

static std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

static std::string narrow(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

static std::wstring exe_dir() {
    wchar_t buf[MAX_PATH * 4];
    DWORD n = GetModuleFileNameW(nullptr, buf, (DWORD)(sizeof(buf) / sizeof(buf[0])));
    std::wstring p(buf, n);
    size_t pos = p.find_last_of(L"\\/");
    return pos == std::wstring::npos ? L"." : p.substr(0, pos);
}

// ---------------------------------------------------------------- Posting to WebView2

static void post_json(const json& j) {
    std::lock_guard<std::mutex> lk(g_post_mtx);
    if (!g_webview) return;
    std::wstring text = widen(j.dump());
    g_webview->PostWebMessageAsJson(text.c_str());
}

static const char* direction_name(kbw::Direction d) {
    switch (d) {
        case kbw::Direction::Left: return "left";
        case kbw::Direction::Up: return "up";
        case kbw::Direction::Down: return "down";
        case kbw::Direction::Right:
        default: return "right";
    }
}

static const char* key_mode_name(kbw::KeyMode m) {
    return m == kbw::KeyMode::Wave ? "wave" : "single";
}

static const char* sound_mode_name(kbw::SoundMode m) {
    switch (m) {
        case kbw::SoundMode::Spectrum: return "spectrum";
        case kbw::SoundMode::BassWave: return "bass";
        case kbw::SoundMode::Pulse:
        default: return "pulse";
    }
}

static void send_state() {
    json j = {
        {"type", "state"},
        {"connected", g_connected},
        {"device", "KBW-G400"},
        {"mode", g_mode},
        {"color", {g_color[0], g_color[1], g_color[2]}},
        {"color2", {g_color2[0], g_color2[1], g_color2[2]}},
        {"gradient", g_gradient},
        {"direction", direction_name(g_direction)},
        {"smoothness", g_smoothness},
        {"chase", g_chase},
        {"chaseOn", g_chase > 0.0001},
        {"bright", g_bright},
        {"speed", g_speed},
        {"streaming", g_streaming},
        {"keysReact", g_keys_react},
        {"keyMode", key_mode_name(g_key_mode)},
        {"keyColor", {g_key_color[0], g_key_color[1], g_key_color[2]}},
        {"keyDecay", g_key_decay},
        {"keyStrength", g_key_strength},
        {"soundReact", g_sound_react},
        {"soundMode", sound_mode_name(g_sound_mode)},
        {"soundColor", {g_sound_color[0], g_sound_color[1], g_sound_color[2]}},
        {"soundSens", g_sound_sens},
        {"soundDecay", g_sound_decay},
        {"activePreset", g_preset_store.active},
    };
    if (g_fw_effect >= 0) j["firmwareEffect"] = g_fw_effect;
    post_json(j);
}

static void send_status(bool ok, const std::string& text, bool streaming_flag = false) {
    json j = {{"type", "status"}, {"ok", ok}, {"text", text}};
    if (streaming_flag) j["streaming"] = false;
    post_json(j);
}

// ---------------------------------------------------------------- Message handling

static kbw::Rgb parse_rgb(const json& j, kbw::Rgb fallback) {
    if (j.is_array() && j.size() >= 3) {
        kbw::Rgb c{};
        for (int i = 0; i < 3; ++i) {
            int v = j[i].is_number() ? j[i].get<int>() : (int)fallback[i];
            c[i] = (uint8_t)std::clamp(v, 0, 255);
        }
        return c;
    }
    return fallback;
}

static void parse_leds(const json& j, kbw::StreamSpec& spec) {
    spec.has.fill(0);
    if (!j.is_array()) return;
    int n = std::min<int>(kbw::LED_COUNT, (int)j.size());
    for (int i = 0; i < n; ++i) {
        if (!j[i].is_array() || j[i].size() < 3) continue;
        spec.has[i] = 1;
        for (int k = 0; k < 3; ++k) {
            int v = j[i][k].is_number() ? j[i][k].get<int>() : 0;
            spec.leds[i][k] = (uint8_t)std::clamp(v, 0, 255);
        }
    }
}

static kbw::Direction parse_direction(const json& j, kbw::Direction fallback) {
    if (j.is_string()) {
        const std::string s = j.get<std::string>();
        if (s == "right") return kbw::Direction::Right;
        if (s == "left") return kbw::Direction::Left;
        if (s == "up") return kbw::Direction::Up;
        if (s == "down") return kbw::Direction::Down;
        return fallback;
    }
    if (j.is_number_integer()) {
        const int v = j.get<int>();
        if (v >= 0 && v <= 3) return (kbw::Direction)v;
    }
    return fallback;
}

static kbw::KeyMode parse_key_mode(const json& j, kbw::KeyMode fallback) {
    if (j.is_string()) {
        const std::string s = j.get<std::string>();
        if (s == "single") return kbw::KeyMode::Single;
        if (s == "wave") return kbw::KeyMode::Wave;
        return fallback;
    }
    if (j.is_number_integer()) {
        const int v = j.get<int>();
        if (v == 0) return kbw::KeyMode::Single;
        if (v == 1) return kbw::KeyMode::Wave;
    }
    return fallback;
}

static kbw::SoundMode parse_sound_mode(const json& j, kbw::SoundMode fallback) {
    if (j.is_string()) {
        const std::string s = j.get<std::string>();
        if (s == "pulse") return kbw::SoundMode::Pulse;
        if (s == "spectrum") return kbw::SoundMode::Spectrum;
        if (s == "bass" || s == "basswave") return kbw::SoundMode::BassWave;
        return fallback;
    }
    if (j.is_number_integer()) {
        const int v = j.get<int>();
        if (v == 0) return kbw::SoundMode::Pulse;
        if (v == 1) return kbw::SoundMode::Spectrum;
        if (v == 2) return kbw::SoundMode::BassWave;
    }
    return fallback;
}

// Stage 3 reaction fields (all optional; missing fields keep the value in spec).
static void apply_reaction_fields(const json& m, kbw::StreamSpec& spec) {
    if (m.contains("keysReact") && m["keysReact"].is_boolean()) {
        spec.keys_react = m["keysReact"].get<bool>();
    }
    if (m.contains("keyColor")) spec.key_color = parse_rgb(m["keyColor"], spec.key_color);
    if (m.contains("keyDecay") && m["keyDecay"].is_number()) {
        spec.key_decay = std::clamp(m["keyDecay"].get<double>(), 0.05, 2.0);
    }
    if (m.contains("keyStrength") && m["keyStrength"].is_number()) {
        spec.key_strength = std::clamp(m["keyStrength"].get<double>(), 0.0, 1.0);
    }
    if (m.contains("keyMode")) spec.key_mode = parse_key_mode(m["keyMode"], spec.key_mode);

    if (m.contains("soundReact") && m["soundReact"].is_boolean()) {
        spec.sound_react = m["soundReact"].get<bool>();
    }
    if (m.contains("soundColor")) spec.sound_color = parse_rgb(m["soundColor"], spec.sound_color);
    if (m.contains("soundSens") && m["soundSens"].is_number()) {
        spec.sound_sens = std::clamp(m["soundSens"].get<double>(), 0.2, 3.0);
    }
    if (m.contains("soundDecay") && m["soundDecay"].is_number()) {
        spec.sound_decay = std::clamp(m["soundDecay"].get<double>(), 0.0, 1.0);
    }
    if (m.contains("soundMode")) spec.sound_mode = parse_sound_mode(m["soundMode"], spec.sound_mode);
}

// Applies the current reaction toggles/params to the worker threads.
static void sync_reactive() {
    if (!g_keys_react) g_engine.key_activity().clear();
    if (g_sound_react) {
        g_audio_capture.set_sensitivity((float)g_sound_sens);
        g_audio_capture.set_decay((float)g_sound_decay);
        if (!g_audio_capture.running()) g_audio_capture.start();
    } else if (g_audio_capture.running()) {
        g_audio_capture.stop();
    }
}

// Current UI selection as a base so messages that omit a field keep it.
static kbw::StreamSpec current_spec() {
    kbw::StreamSpec spec;
    spec.pattern = (g_mode == "firmware" || g_mode.empty()) ? "static" : g_mode;
    spec.color = g_color;
    spec.color2 = g_color2;
    spec.gradient = g_gradient;
    spec.direction = g_direction;
    spec.smoothness = g_smoothness;
    spec.chase = g_chase;
    spec.bright = g_bright;
    spec.speed = g_speed;
    if (g_mode != "firmware") {
        spec.base = g_perkey_base;
        spec.leds = g_perkey_leds;
        spec.has = g_perkey_has;
    }
    spec.keys_react = g_keys_react;
    spec.key_color = g_key_color;
    spec.key_decay = g_key_decay;
    spec.key_strength = g_key_strength;
    spec.key_mode = g_key_mode;
    spec.sound_react = g_sound_react;
    spec.sound_color = g_sound_color;
    spec.sound_sens = g_sound_sens;
    spec.sound_decay = g_sound_decay;
    spec.sound_mode = g_sound_mode;
    return spec;
}

static void remember_ui_params(const kbw::StreamSpec& spec) {
    g_color = spec.color;
    g_color2 = spec.color2;
    g_gradient = spec.gradient;
    g_direction = spec.direction;
    g_smoothness = spec.smoothness;
    g_chase = spec.chase;
    g_bright = spec.bright;
    g_speed = spec.speed;
    g_perkey_base = spec.base;
    g_perkey_leds = spec.leds;
    g_perkey_has = spec.has;
    g_keys_react = spec.keys_react;
    g_key_color = spec.key_color;
    g_key_decay = spec.key_decay;
    g_key_strength = spec.key_strength;
    g_key_mode = spec.key_mode;
    g_sound_react = spec.sound_react;
    g_sound_color = spec.sound_color;
    g_sound_sens = spec.sound_sens;
    g_sound_decay = spec.sound_decay;
    g_sound_mode = spec.sound_mode;
    sync_reactive();
}

// ---------------------------------------------------------------- Presets (stage 4)

// Compiles a stored preset into the existing StreamSpec (base layer + overlays).
static kbw::StreamSpec spec_from_preset(const kbw::Preset& p) {
    kbw::StreamSpec spec;
    spec.pattern = kbw::is_valid_pattern(p.base.pattern) ? p.base.pattern : "static";
    spec.color = p.base.color;
    spec.color2 = p.base.color2;
    spec.gradient = p.base.gradient;
    spec.direction = p.base.direction;
    spec.speed = p.base.speed;
    spec.smoothness = p.base.smoothness;
    spec.chase = p.base.chase;
    spec.bright = p.base.bright;
    spec.keys_react = p.overlays.keys_react;
    spec.key_color = p.overlays.key_color;
    spec.key_decay = p.overlays.key_decay;
    spec.key_strength = p.overlays.key_strength;
    spec.key_mode = p.overlays.key_mode;
    spec.sound_react = p.overlays.sound_react;
    spec.sound_color = p.overlays.sound_color;
    spec.sound_sens = p.overlays.sound_sens;
    spec.sound_decay = p.overlays.sound_decay;
    spec.sound_mode = p.overlays.sound_mode;
    return spec;
}

// Copies the editable StreamSpec fields into a preset (id / name untouched).
static void fill_preset_from_spec(kbw::Preset& p, const kbw::StreamSpec& spec) {
    p.base.pattern = kbw::is_valid_pattern(spec.pattern) ? spec.pattern : "static";
    p.base.color = spec.color;
    p.base.color2 = spec.color2;
    p.base.gradient = spec.gradient;
    p.base.direction = spec.direction;
    p.base.speed = std::clamp(spec.speed, 0.05, 4.0);
    p.base.smoothness = std::clamp(spec.smoothness, 0.0, 1.0);
    p.base.chase = std::clamp(spec.chase, 0.0, 1.0);
    p.base.bright = std::clamp(spec.bright, 0, 100);
    p.overlays.keys_react = spec.keys_react;
    p.overlays.key_color = spec.key_color;
    p.overlays.key_decay = std::clamp(spec.key_decay, 0.05, 2.0);
    p.overlays.key_strength = std::clamp(spec.key_strength, 0.0, 1.0);
    p.overlays.key_mode = spec.key_mode;
    p.overlays.sound_react = spec.sound_react;
    p.overlays.sound_color = spec.sound_color;
    p.overlays.sound_sens = std::clamp(spec.sound_sens, 0.2, 3.0);
    p.overlays.sound_decay = std::clamp(spec.sound_decay, 0.0, 1.0);
    p.overlays.sound_mode = spec.sound_mode;
}

static std::string trim_text(std::string s) {
    const auto ws = [](unsigned char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    size_t a = 0;
    size_t b = s.size();
    while (a < b && ws((unsigned char)s[a])) ++a;
    while (b > a && ws((unsigned char)s[b - 1])) --b;
    return s.substr(a, b - a);
}

// Truncates a UTF-8 string to at most max_cp code points without splitting a sequence.
static std::string utf8_clamp(std::string s, size_t max_cp) {
    size_t cp = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        const unsigned char c = (unsigned char)s[i];
        if ((c & 0xC0) == 0x80) continue;  // continuation byte
        if (++cp > max_cp) {
            s.resize(i);
            break;
        }
    }
    return s;
}

static bool msg_flag(const json& m, const char* key) {
    return m.contains(key) && m[key].is_boolean() && m[key].get<bool>();
}

// Writes the preset file; reports a failing path through the status bar.
static bool persist_presets() {
    std::string err;
    if (!g_preset_store.save(err)) {
        send_status(false, "Не удалось сохранить пресеты: " + err);
        return false;
    }
    return true;
}

static void clear_active_preset() {
    if (g_preset_store.active.empty()) return;
    g_preset_store.active.clear();
    persist_presets();
}

// Sends the full preset list + active id to the UI. `focus` selects a preset in
// the constructor list, `saved` marks the preset that was just written.
static void send_presets(const std::string& focus = std::string(),
                         const std::string& saved = std::string()) {
    json arr = json::array();
    for (const auto& p : g_preset_store.presets) arr.push_back(kbw::preset_to_json(p));
    json j = {{"type", "presets"}, {"activeId", g_preset_store.active}, {"presets", arr}};
    if (!focus.empty()) j["focus"] = focus;
    if (!saved.empty()) j["saved"] = saved;
    post_json(j);
}

// Applies a preset as a live Col08 stream (PC mode, ~28 fps).  Never writes
// firmware memory: the built-in modes / 14 firmware effects stay untouched.
static void apply_preset(const kbw::Preset& p) {
    const kbw::StreamSpec spec = spec_from_preset(p);
    g_engine.stop_stream();
    std::string err;
    const bool ok = g_engine.start_stream(spec, err);
    g_connected = g_engine.connected();
    g_mode = spec.pattern;
    remember_ui_params(spec);
    g_fw_effect = -1;
    g_streaming = ok;
    if (ok) {
        send_status(true, "Пресет «" + p.name + "» транслируется · PC, Col08");
    } else {
        send_status(false, "Пресет «" + p.name + "» не запущен: " + err, true);
    }
    if (g_preset_store.active != p.id) {
        g_preset_store.active = p.id;
        persist_presets();
    }
}

// Preset storage lives in %APPDATA%\pingbo\presets.json.
static void init_preset_store() {
    wchar_t buf[MAX_PATH * 4];
    fs::path dir;
    const DWORD n = GetEnvironmentVariableW(L"APPDATA", buf, (DWORD)(sizeof(buf) / sizeof(buf[0])));
    if (n > 0 && n < (DWORD)(sizeof(buf) / sizeof(buf[0]))) dir = fs::path(buf) / L"pingbo";
    else dir = fs::path(exe_dir()) / L"pingbo";
    g_preset_store.set_path(dir / L"presets.json");
    g_preset_store.load();
}

// Startup: restore the last applied preset (parameters + live stream, PC-only).
static void restore_active_preset() {
    const kbw::Preset* p = g_preset_store.active_preset();
    if (!p) return;
    const kbw::StreamSpec spec = spec_from_preset(*p);
    std::string err;
    g_streaming = g_engine.start_stream(spec, err);
    g_mode = spec.pattern;
    remember_ui_params(spec);
    g_fw_effect = -1;
}

/*
 * Message fields understood by StreamSpec (all optional; missing fields keep
 * the value from `base`):
 *   pattern / mode (string)      static | breathing | rainbow | wave |
 *                                marquee | gradient | centerwave | sparkle |
 *                                perkey_rainbow
 *   color, color2  [r,g,b]       primary / secondary colour (0..255)
 *   gradient       bool          two-colour blend (color -> color2)
 *   base           [r,g,b]       colour of unpainted keys in static per-key
 *   direction      "right"|"left"|"up"|"down"  (or 0..3)
 *   smoothness     0..1          0 = crisp/pulsing, 1 = soft/flowing
 *   chase          0..1          per-key phase delay along direction
 *   bright         0..100
 *   speed          0.05..4.0
 *   leds           [ [r,g,b] | null, ... ]   per-key layout (126 entries)
 *   keysReact      bool          key flash overlay on/off
 *   keyColor       [r,g,b]       flash colour
 *   keyDecay       0.05..2.0     flash/wave fade time in seconds
 *   keyStrength    0..1          overlay brightness
 *   keyMode        "single" | "wave"
 *   soundReact     bool          audio modulation on/off
 *   soundColor     [r,g,b]       audio glow colour
 *   soundSens      0.2..3.0      audio sensitivity/gain
 *   soundDecay     0..1          audio envelope release
 *   soundMode      "pulse" | "spectrum" | "bass"
 */
static kbw::StreamSpec spec_from_msg(const json& m, kbw::StreamSpec spec) {
    const std::string previous_pattern = spec.pattern;
    if (m.contains("pattern") && m["pattern"].is_string()) {
        spec.pattern = m["pattern"].get<std::string>();
    }
    if (m.contains("mode") && m["mode"].is_string()) {
        const std::string mode = m["mode"].get<std::string>();
        if (mode != "firmware") spec.pattern = mode;
    }
    if (spec.pattern.empty()) spec.pattern = "static";
    if (spec.pattern != previous_pattern) {
        spec.base = {};
        spec.has.fill(0);
    }
    if (m.contains("color")) spec.color = parse_rgb(m["color"], spec.color);
    if (m.contains("color2")) spec.color2 = parse_rgb(m["color2"], spec.color2);
    if (m.contains("gradient")) {
        if (m["gradient"].is_boolean()) spec.gradient = m["gradient"].get<bool>();
        else if (m["gradient"].is_number()) spec.gradient = m["gradient"].get<double>() >= 0.5;
    }
    if (m.contains("base")) spec.base = parse_rgb(m["base"], spec.base);
    if (m.contains("direction")) spec.direction = parse_direction(m["direction"], spec.direction);
    if (m.contains("smoothness") && m["smoothness"].is_number()) {
        spec.smoothness = std::clamp(m["smoothness"].get<double>(), 0.0, 1.0);
    }
    if (m.contains("chase") && m["chase"].is_number()) {
        spec.chase = std::clamp(m["chase"].get<double>(), 0.0, 1.0);
    }
    if (m.contains("bright") && m["bright"].is_number()) {
        spec.bright = std::clamp(m["bright"].get<int>(), 0, 100);
    }
    if (m.contains("speed") && m["speed"].is_number()) {
        spec.speed = std::clamp(m["speed"].get<double>(), 0.05, 4.0);
    }
    if (m.contains("leds")) parse_leds(m["leds"], spec);
    apply_reaction_fields(m, spec);
    return spec;
}

static int effect_for_mode(const kbw::StreamSpec& spec) {
    if (spec.gradient || spec.keys_react || spec.sound_react ||
        std::any_of(spec.has.begin(), spec.has.end(), [](uint8_t present) { return present != 0; })) {
        return -1;
    }
    if (spec.pattern == "static") return 1;
    if (spec.chase > 0.0) return -1;
    if (spec.pattern == "breathing" && spec.smoothness == 0.5) return 2;
    if (spec.direction != kbw::Direction::Right) return -1;
    if (spec.pattern == "rainbow") return 3;
    if (spec.pattern == "wave" && spec.smoothness == 0.5) return 11;
    return -1;
}

static void handle_message(const json& m) {
    if (!m.is_object() || !m.contains("cmd") || !m["cmd"].is_string()) return;
    const std::string cmd = m["cmd"].get<std::string>();

    if (cmd == "ready") {
        g_connected = g_engine.connected();
        g_streaming = g_engine.streaming();
        send_state();
        send_presets();
        if (g_connected) send_status(true, "Клавиатура подключена · USB");
        else send_status(false, "Клавиатура не найдена — подключи по USB-C");
        return;
    }

    // ---- Stage 4: animation constructor presets ----

    if (cmd == "preset_save") {
        // Upsert: with an existing "id" the stored preset is updated, otherwise
        // a new preset is created. "apply": true also starts streaming it.
        const kbw::StreamSpec spec = spec_from_msg(m, current_spec());
        const std::string want_id = m.value("id", std::string());
        const std::string name = utf8_clamp(trim_text(m.value("name", std::string())), 48);
        kbw::Preset* target = g_preset_store.find(want_id);
        if (!target) {
            kbw::Preset p;
            p.id = g_preset_store.next_id();
            p.name = name.empty() ? g_preset_store.default_name() : name;
            fill_preset_from_spec(p, spec);
            g_preset_store.presets.push_back(std::move(p));
            target = &g_preset_store.presets.back();
        } else {
            if (!name.empty()) target->name = name;
            fill_preset_from_spec(*target, spec);
        }
        const std::string saved_id = target->id;
        const std::string saved_name = target->name;
        const bool applied = msg_flag(m, "apply");
        persist_presets();
        if (applied) {
            const kbw::Preset* stored = g_preset_store.find(saved_id);
            if (stored) apply_preset(*stored);
        }
        send_presets(saved_id, saved_id);
        send_state();
        if (!applied) send_status(true, "Пресет «" + saved_name + "» сохранён");
        return;
    }

    if (cmd == "preset_apply") {
        const std::string id = m.value("id", std::string());
        const kbw::Preset* p = g_preset_store.find(id);
        if (!p) {
            send_status(false, "Пресет не найден");
            return;
        }
        apply_preset(*p);
        send_presets(id);
        send_state();
        return;
    }

    if (cmd == "preset_delete") {
        const std::string id = m.value("id", std::string());
        auto& list = g_preset_store.presets;
        auto it = std::find_if(list.begin(), list.end(),
                               [&](const kbw::Preset& p) { return p.id == id; });
        if (it == list.end()) {
            send_status(false, "Пресет не найден");
            return;
        }
        const std::string removed_name = it->name;
        const size_t idx = (size_t)std::distance(list.begin(), it);
        list.erase(it);
        std::string focus;
        if (!list.empty()) focus = list[std::min(idx, list.size() - 1)].id;
        if (g_preset_store.active == id) {
            // The active preset is gone: stop its stream so nothing keeps
            // running in the background without a preset.
            g_preset_store.active.clear();
            g_engine.stop_stream();
            g_streaming = false;
            g_engine.key_activity().clear();
        }
        persist_presets();
        send_presets(focus);
        send_state();
        send_status(true, "Пресет «" + removed_name + "» удалён");
        return;
    }

    if (cmd == "preset_duplicate") {
        const std::string id = m.value("id", std::string());
        const kbw::Preset* src = g_preset_store.find(id);
        if (!src) {
            send_status(false, "Пресет не найден");
            return;
        }
        kbw::Preset copy = *src;
        copy.id = g_preset_store.next_id();
        const std::string wanted = utf8_clamp(trim_text(m.value("name", std::string())), 48);
        copy.name = wanted.empty() ? utf8_clamp(src->name + " (копия)", 48) : wanted;
        copy.version = kbw::PRESET_VERSION;
        auto& list = g_preset_store.presets;
        auto it = std::find_if(list.begin(), list.end(),
                               [&](const kbw::Preset& p) { return p.id == id; });
        const std::string new_id = copy.id;
        const std::string new_name = copy.name;
        list.insert(it == list.end() ? list.end() : it + 1, std::move(copy));
        persist_presets();
        send_presets(new_id);
        send_status(true, "Пресет «" + new_name + "» создан");
        return;
    }

    if (cmd == "preset_rename") {
        const std::string id = m.value("id", std::string());
        kbw::Preset* p = g_preset_store.find(id);
        if (!p) {
            send_status(false, "Пресет не найден");
            return;
        }
        const std::string name = utf8_clamp(trim_text(m.value("name", std::string())), 48);
        if (name.empty()) {
            send_presets();
            send_status(false, "Имя пресета не может быть пустым");
            return;
        }
        if (p->name != name) {
            p->name = name;
            persist_presets();
        }
        // No focus: renaming must not re-select the preset if the user has
        // already clicked another one while the message was in flight.
        send_presets();
        send_status(true, "Пресет переименован: «" + name + "»");
        return;
    }

    // Reaction controls can change while no stream is running (so the audio
    // level meter works and the next stream starts with the right settings).
    // During streaming the UI sends the full perkey payload instead.
    if (cmd == "react") {
        kbw::StreamSpec spec = current_spec();
        apply_reaction_fields(m, spec);
        remember_ui_params(spec);
        if (g_engine.streaming()) g_engine.update_reaction(spec);
        return;
    }

    if (cmd == "apply") {
        kbw::StreamSpec spec = spec_from_msg(m, current_spec());
        const int effect = effect_for_mode(spec);
        if (effect < 0 && spec.pattern == "static" && !spec.gradient && !m.contains("base") &&
            std::none_of(spec.has.begin(), spec.has.end(), [](uint8_t present) { return present != 0; })) {
            spec.base = spec.color;
        }

        g_engine.stop_stream();
        g_streaming = false;
        g_engine.key_activity().clear();
        clear_active_preset();
        std::string err;
        const bool ok = effect < 0
            ? g_engine.save_perkey(0, spec, err)
            : g_engine.apply_effect(effect, spec.color, spec.bright, spec.speed, err);
        g_connected = g_engine.connected();
        if (ok) {
            g_mode = spec.pattern;
            remember_ui_params(spec);
            g_fw_effect = -1;
        }
        send_state();
        if (ok) {
            send_status(true, "Сохранено в память клавиатуры (" + spec.pattern + ")");
        } else {
            send_status(false, "Ошибка записи: " + err);
        }
        return;
    }

    if (cmd == "firmware_effect") {
        // Note: spec_from_msg ignores string "mode" == "firmware"; here "mode"
        // is the integer firmware effect id (0..13), so it is read separately.
        const int mode = m.value("mode", 1);
        const kbw::StreamSpec spec = spec_from_msg(m, current_spec());

        g_engine.stop_stream();
        g_engine.key_activity().clear();
        clear_active_preset();
        std::string err;
        const bool ok = g_engine.apply_effect(mode, spec.color, spec.bright, spec.speed, err);
        g_connected = g_engine.connected();
        if (ok) {
            g_mode = "firmware";
            g_fw_effect = mode;
            remember_ui_params(spec);
            g_streaming = false;
            send_status(true, "Эффект прошивки " + std::to_string(mode) + " сохранён в память");
        } else {
            send_status(false, "Ошибка записи: " + err);
        }
        send_state();
        return;
    }

    if (cmd == "off") {
        g_engine.stop_stream();
        g_engine.key_activity().clear();
        clear_active_preset();
        std::string err;
        const bool ok = g_engine.apply_solid({0, 0, 0}, 100, err);
        g_streaming = false;
        if (ok) {
            g_mode = "static";
            g_fw_effect = -1;
            send_status(true, "Подсветка выключена (сохранено)");
        } else {
            send_status(false, "Ошибка записи: " + err);
        }
        send_state();
        return;
    }

    if (cmd == "stream_start") {
        const kbw::StreamSpec spec = spec_from_msg(m, current_spec());
        g_engine.stop_stream();
        clear_active_preset();
        std::string err;
        if (!g_engine.start_stream(spec, err)) {
            g_streaming = false;
            send_status(false, "Трансляция не запущена: " + err, true);
        } else {
            g_streaming = true;
            g_mode = spec.pattern;
            remember_ui_params(spec);  // spec.color is the selected colour; spec.base the unpainted-key colour
            g_fw_effect = -1;
            send_status(true, "Трансляция запущена");
        }
        send_state();
        return;
    }

    if (cmd == "stream_stop") {
        g_engine.stop_stream();
        g_streaming = false;
        send_state();
        return;
    }

    if (cmd == "perkey") {
        if (!g_engine.streaming()) return;
        // Older callers sent only the LED array: current_spec() keeps the
        // pattern that is currently streaming and the selected colours/params.
        kbw::StreamSpec spec = spec_from_msg(m, current_spec());
        g_mode = spec.pattern;
        remember_ui_params(spec);
        g_engine.update_stream(spec);
        return;  // no state echo: the UI already owns the live per-key values
    }

    if (cmd == "perkey_save") {
        kbw::StreamSpec spec = spec_from_msg(m, current_spec());
        spec.gradient = spec.gradient || spec.pattern == "gradient";
        spec.pattern = "static";
        const int slot = std::clamp(m.value("slot", 0), 0, 4);
        g_engine.stop_stream();
        g_streaming = false;
        g_engine.key_activity().clear();
        clear_active_preset();
        std::string err;
        const bool ok = g_engine.save_perkey(slot, spec, err);
        g_connected = g_engine.connected();
        if (ok) {
            g_mode = "static";
            g_fw_effect = -1;
            remember_ui_params(spec);
        }
        send_state();
        if (ok) {
            send_status(true, "Раскраска сохранена в память: слот " + std::to_string(slot + 1) + " (Custom)");
        } else {
            send_status(false, "Не удалось сохранить раскраску: " + err);
        }
        return;
    }
}

static void handle_web_message(const std::wstring& raw) {
    try {
        json m = json::parse(narrow(raw));
        handle_message(m);
    } catch (...) {
        // Ignore malformed messages from JS.
    }
}

// ---------------------------------------------------------------- WebView2 handlers

class EnvHandler : public ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler {
public:
    LONG ref_ = 1;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = static_cast<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref_); }
    ULONG STDMETHODCALLTYPE Release() override {
        LONG r = InterlockedDecrement(&ref_);
        if (r == 0) delete this;
        return (ULONG)r;
    }
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT error_code, ICoreWebView2Environment* env) override;
};

class ControllerHandler : public ICoreWebView2CreateCoreWebView2ControllerCompletedHandler {
public:
    LONG ref_ = 1;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = static_cast<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref_); }
    ULONG STDMETHODCALLTYPE Release() override {
        LONG r = InterlockedDecrement(&ref_);
        if (r == 0) delete this;
        return (ULONG)r;
    }
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT error_code, ICoreWebView2Controller* controller) override;
};

class MessageHandler : public ICoreWebView2WebMessageReceivedEventHandler {
public:
    LONG ref_ = 1;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = static_cast<ICoreWebView2WebMessageReceivedEventHandler*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref_); }
    ULONG STDMETHODCALLTYPE Release() override {
        LONG r = InterlockedDecrement(&ref_);
        if (r == 0) delete this;
        return (ULONG)r;
    }
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2* sender,
                                     ICoreWebView2WebMessageReceivedEventArgs* args) override;
};

HRESULT ControllerHandler::Invoke(HRESULT error_code, ICoreWebView2Controller* controller) {
    if (FAILED(error_code) || !controller) {
        MessageBoxW(g_hwnd, L"WebView2 controller failed to start.", L"KBW-G400 Studio", MB_ICONERROR);
        return S_OK;
    }
    g_controller = controller;
    g_controller->AddRef();

    if (FAILED(controller->get_CoreWebView2(&g_webview)) || !g_webview) {
        MessageBoxW(g_hwnd, L"WebView2 core unavailable.", L"KBW-G400 Studio", MB_ICONERROR);
        return S_OK;
    }

    ICoreWebView2Settings* settings = nullptr;
    if (SUCCEEDED(g_webview->get_Settings(&settings)) && settings) {
        settings->put_IsStatusBarEnabled(FALSE);
        settings->put_AreDefaultContextMenusEnabled(FALSE);
        settings->put_IsZoomControlEnabled(FALSE);
        settings->put_AreDevToolsEnabled(FALSE);
        settings->Release();
    }

    ICoreWebView2Controller2* controller2 = nullptr;
    if (SUCCEEDED(controller->QueryInterface(IID_Controller2, (void**)&controller2)) && controller2) {
        COREWEBVIEW2_COLOR bg{255, 0x12, 0x14, 0x17};
        controller2->put_DefaultBackgroundColor(bg);
        controller2->Release();
    }

    ICoreWebView2_3* webview3 = nullptr;
    if (SUCCEEDED(g_webview->QueryInterface(IID_WebView2_3, (void**)&webview3)) && webview3) {
        std::wstring ui = exe_dir() + L"\\ui";
        webview3->SetVirtualHostNameToFolderMapping(L"app.local", ui.c_str(),
                                                    COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
        webview3->Release();
    }

    auto* handler = new MessageHandler();  // kept alive for the lifetime of the webview
    EventRegistrationToken token{};
    g_webview->add_WebMessageReceived(handler, &token);

    g_webview->Navigate(L"https://app.local/index.html");

    controller->put_IsVisible(TRUE);
    RECT rc{};
    GetClientRect(g_hwnd, &rc);
    controller->put_Bounds(rc);
    return S_OK;
}

HRESULT EnvHandler::Invoke(HRESULT error_code, ICoreWebView2Environment* env) {
    if (FAILED(error_code) || !env) {
        MessageBoxW(g_hwnd, L"WebView2 runtime not found. Install Microsoft Edge WebView2 Runtime.",
                    L"KBW-G400 Studio", MB_ICONERROR);
        return S_OK;
    }
    env->CreateCoreWebView2Controller(g_hwnd, new ControllerHandler());
    return S_OK;
}

HRESULT MessageHandler::Invoke(ICoreWebView2* sender,
                               ICoreWebView2WebMessageReceivedEventArgs* args) {
    LPWSTR raw = nullptr;
    if (args && SUCCEEDED(args->get_WebMessageAsJson(&raw)) && raw) {
        std::wstring text(raw);
        CoTaskMemFree(raw);
        handle_web_message(text);
    }
    return S_OK;
}

// ---------------------------------------------------------------- Window / startup

typedef HRESULT(STDAPICALLTYPE* PFN_CreateCoreWebView2EnvironmentWithOptions)(
    PCWSTR, PCWSTR, ICoreWebView2EnvironmentOptions*,
    ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler*);

static void start_webview(HWND hwnd) {
    HMODULE loader = LoadLibraryW(L"WebView2Loader.dll");
    if (!loader) {
        MessageBoxW(hwnd, L"WebView2Loader.dll is missing next to kbw_studio.exe.", L"KBW-G400 Studio",
                    MB_ICONERROR);
        return;
    }
    auto create_env = (PFN_CreateCoreWebView2EnvironmentWithOptions)GetProcAddress(
        loader, "CreateCoreWebView2EnvironmentWithOptions");
    if (!create_env) {
        MessageBoxW(hwnd, L"CreateCoreWebView2EnvironmentWithOptions not found.", L"KBW-G400 Studio",
                    MB_ICONERROR);
        return;
    }

    wchar_t local[MAX_PATH];
    std::wstring user_data = exe_dir() + L"\\webview_data";
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH)) {
        user_data = std::wstring(local) + L"\\KBW-G400 Studio\\WebView2";
    }
    std::error_code ec;
    fs::create_directories(fs::path(user_data), ec);

    if (FAILED(create_env(nullptr, user_data.c_str(), nullptr, new EnvHandler()))) {
        MessageBoxW(hwnd, L"Failed to create WebView2 environment.", L"KBW-G400 Studio", MB_ICONERROR);
    }
}

// ---------------------------------------------------------------- Key reaction (Raw Input)

struct ScanLed {
    unsigned scan;
    int led;
};

// Set-1 make codes -> LED index in the existing 126-key matrix. Extended (E0)
// keys are stored with bit 0xE000 set; arrows share LEDs with Alt/Menu/Ctrl in
// the 60% matrix, same as the static per-key map.
static const ScanLed kScanMap[] = {
    {0x01, 1},  {0x02, 7},  {0x03, 13}, {0x04, 19}, {0x05, 25}, {0x06, 31},
    {0x07, 37}, {0x08, 43}, {0x09, 49}, {0x0A, 55}, {0x0B, 61}, {0x0C, 67},
    {0x0D, 73}, {0x0E, 79}, {0x0F, 2},  {0x10, 8},  {0x11, 14}, {0x12, 20},
    {0x13, 26}, {0x14, 32}, {0x15, 38}, {0x16, 44}, {0x17, 50}, {0x18, 56},
    {0x19, 62}, {0x1A, 68}, {0x1B, 74}, {0x1C, 81}, {0x1D, 5},  {0x1E, 9},
    {0x1F, 15}, {0x20, 21}, {0x21, 27}, {0x22, 33}, {0x23, 39}, {0x24, 45},
    {0x25, 51}, {0x26, 57}, {0x27, 63}, {0x28, 69}, {0x2A, 4},  {0x2B, 80},
    {0x2C, 10}, {0x2D, 16}, {0x2E, 22}, {0x2F, 28}, {0x30, 34}, {0x31, 40},
    {0x32, 46}, {0x33, 52}, {0x34, 58}, {0x35, 64}, {0x36, 82}, {0x38, 17},
    {0x39, 35}, {0x3A, 3},  {0x5B, 11},
    {0xE01D, 65}, {0xE038, 53}, {0xE04B, 53}, {0xE04D, 65},
    {0xE048, 64}, {0xE050, 59}, {0xE05D, 59},
};

static int led_for_scancode(unsigned scan) {
    for (const auto& e : kScanMap) {
        if (e.scan == scan) return e.led;
    }
    return -1;
}

static void handle_raw_input(HRAWINPUT h) {
    if (!g_keys_react || !h) return;
    UINT size = 0;
    if (GetRawInputData(h, RID_INPUT, nullptr, &size, sizeof(RAWINPUTHEADER)) != 0 || size == 0) return;
    RAWINPUT raw{};
    if (size > sizeof(raw)) return;
    if (GetRawInputData(h, RID_INPUT, &raw, &size, sizeof(RAWINPUTHEADER)) != size) return;
    if (raw.header.dwType != RIM_TYPEKEYBOARD) return;
    const RAWKEYBOARD& kb = raw.data.keyboard;
    if (kb.Flags & RI_KEY_BREAK) return;  // key up
    if (kb.VKey == 0xFF) return;          // fake key used as a prefix
    unsigned scan = kb.MakeCode;
    if (kb.Flags & RI_KEY_E0) scan |= 0xE000;
    const int led = led_for_scancode(scan);
    if (led < 0) return;
    const double now = std::chrono::duration<double>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    g_engine.key_activity().press(led, now);
}

static void send_audio_metrics() {
    if (g_sound_react) {
        const auto& a = g_engine.audio_activity();
        post_json({
            {"type", "audio"},
            {"active", a.active.load()},
            {"level", a.level.load()},
            {"bass", a.bass.load()},
            {"mid", a.mid.load()},
            {"treble", a.treble.load()},
        });
        g_audio_posted = true;
    } else if (g_audio_posted) {
        post_json({{"type", "audio"}, {"active", false}, {"level", 0.0f},
                   {"bass", 0.0f}, {"mid", 0.0f}, {"treble", 0.0f}});
        g_audio_posted = false;
    }
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_SIZE:
            if (g_controller) {
                RECT rc{};
                GetClientRect(hwnd, &rc);
                g_controller->put_Bounds(rc);
            }
            return 0;

        case WM_INPUT:
            handle_raw_input((HRAWINPUT)lp);
            if (GET_RAWINPUT_CODE_WPARAM(wp) == RIM_INPUT) {
                return DefWindowProcW(hwnd, msg, wp, lp);
            }
            return 0;

        case WM_TIMER: {
            if (wp == 1) {
                bool now = g_engine.connected();
                bool st = g_engine.streaming();
                if (now != g_connected || st != g_streaming) {
                    g_connected = now;
                    g_streaming = st;
                    if (now) send_status(true, "Клавиатура подключена · USB");
                    else send_status(false, "Клавиатура не найдена — подключи по USB-C");
                    send_state();
                }
            } else if (wp == 2) {
                send_audio_metrics();
            }
            return 0;
        }

        case WM_CLOSE:
            g_audio_capture.stop();
            g_engine.stop_stream();
            DestroyWindow(hwnd);
            return 0;

        case WM_DESTROY:
            KillTimer(hwnd, 1);
            KillTimer(hwnd, 2);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
    SetProcessDPIAware();

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(RGB(0x12, 0x14, 0x17));
    wc.lpszClassName = L"KBWStudioWindow";
    RegisterClassExW(&wc);

    RECT rc{0, 0, 1120, 780};
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
    int w = rc.right - rc.left;
    int h = rc.bottom - rc.top;
    int sx = (GetSystemMetrics(SM_CXSCREEN) - w) / 2;
    int sy = (GetSystemMetrics(SM_CYSCREEN) - h) / 2;

    g_hwnd = CreateWindowExW(0, wc.lpszClassName, L"KBW-G400 Studio", WS_OVERLAPPEDWINDOW,
                             sx, sy, w, h, nullptr, nullptr, inst, nullptr);
    if (!g_hwnd) return 1;

    ShowWindow(g_hwnd, show);
    UpdateWindow(g_hwnd);

    // Key reaction input: RIDEV_INPUTSINK delivers WM_INPUT even when the
    // window is not focused. The handler ignores events while the toggle is off.
    RAWINPUTDEVICE rid{};
    rid.usUsagePage = HID_USAGE_PAGE_GENERIC;
    rid.usUsage = HID_USAGE_GENERIC_KEYBOARD;
    rid.dwFlags = RIDEV_INPUTSINK;
    rid.hwndTarget = g_hwnd;
    RegisterRawInputDevices(&rid, 1, sizeof(rid));

    SetTimer(g_hwnd, 1, 1200, nullptr);  // device / stream status poll
    SetTimer(g_hwnd, 2, 90, nullptr);    // audio level indicator feed

    // Stage 4: load saved presets and restore the last active one (PC stream).
    init_preset_store();
    restore_active_preset();

    start_webview(g_hwnd);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    g_audio_capture.stop();
    g_engine.stop_stream();
    return 0;
}
