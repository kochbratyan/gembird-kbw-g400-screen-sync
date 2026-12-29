#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace kbw {

using Rgb = std::array<uint8_t, 3>;

constexpr int LED_COUNT = 126;

// LED index (matrix order, col * 6 + row) for a key name from the 60% map.
// Returns -1 when the key is unknown.
int led_for_key(const std::string& name);

// Keyboard LED index -> physical grid cell (Y * 21 + X) used by the on-board
// custom per-key layouts (flash slots 0xBC00..0xC361).  Returns -1 if unmapped.
int grid_cell_for_led(int led);

// Spatial direction shared by the animated / gradient patterns.
enum class Direction {
    Right = 0,  // left -> right  (default)
    Left = 1,   // right -> left
    Up = 2,     // bottom -> top
    Down = 3,   // top -> bottom
};

// Key reaction modes.
enum class KeyMode {
    Single = 0,  // flash only the pressed key
    Wave = 1,    // flash + fading ring expanding from the pressed key
};

// Sound reaction modes.
enum class SoundMode {
    Pulse = 0,     // whole board pulses with loudness
    Spectrum = 1,  // left = bass, right = treble
    BassWave = 2,  // travelling wave driven by the bass band
};

// Live key input for reactive effects. Filled by the Raw Input handler on the
// UI thread and read lock-free by the 28 fps stream thread:
//   press_time[led]  steady_clock seconds of the last press (0 = never)
//   wave ring        last WAVE_SLOTS presses (led + steady_clock time) so the
//                    renderer can draw expanding rings without any locking.
struct KeyActivity {
    static constexpr int WAVE_SLOTS = 16;
    std::array<std::atomic<double>, LED_COUNT> press_time{};
    std::array<std::atomic<int>, WAVE_SLOTS> wave_led{};
    std::array<std::atomic<double>, WAVE_SLOTS> wave_time{};
    std::atomic<uint32_t> press_seq{0};

    KeyActivity();
    void press(int led, double now);  // now = steady_clock seconds
    void clear();
};

struct AudioActivity {
    std::atomic<float> level{0.0f};    // 0..1 overall loudness
    std::atomic<float> bass{0.0f};     // 0..1 low band
    std::atomic<float> mid{0.0f};      // 0..1 mid band
    std::atomic<float> treble{0.0f};   // 0..1 high band
    std::atomic<bool> active{false};   // a render stream carried audible data recently
};

// Everything a pattern renderer needs besides the StreamSpec.
struct EffectContext {
    double t = 0.0;                      // seconds since the stream started
    double dt = 0.0;                     // seconds since the previous frame
    double now = 0.0;                    // steady_clock seconds (for key press ages)
    const KeyActivity* keys = nullptr;   // optional, may be null
    const AudioActivity* audio = nullptr; // optional, may be null
};

struct StreamSpec {
    // Patterns: static | breathing | rainbow | wave |
    //           marquee | gradient | centerwave | sparkle | perkey_rainbow
    std::string pattern = "static";
    Rgb color{255, 255, 255};        // primary / selected colour
    Rgb color2{0, 0, 0};             // secondary colour for two-colour blends
    bool gradient = false;           // blend color -> color2 (two-colour mode)
    Rgb base{0, 0, 0};               // static per-key: colour of unpainted keys
    int bright = 100;                // 0..100
    double speed = 1.0;              // 0.05..4.0
    double smoothness = 0.5;         // 0..1: 0 = crisp/pulsing, 1 = soft/flowing
    double chase = 0.0;              // 0..1: per-key phase delay along the direction
    Direction direction = Direction::Right;
    std::array<uint8_t, LED_COUNT> has{};
    std::array<Rgb, LED_COUNT> leds{};

    // Stage 3: reactive overlays drawn on top of the PC pattern (live stream only).
    bool keys_react = false;
    Rgb key_color{255, 255, 255};     // flash colour (UI sends accent or custom)
    double key_decay = 0.45;          // seconds for the flash / wave to fade
    double key_strength = 0.8;        // 0..1 brightness of the overlay
    KeyMode key_mode = KeyMode::Single;

    bool sound_react = false;
    Rgb sound_color{255, 255, 255};   // glow colour (UI sends accent or custom)
    double sound_sens = 1.0;          // 0.2..3.0 sensitivity/gain
    double sound_decay = 0.5;         // 0..1 envelope release (0 = snappy, 1 = long)
    SoundMode sound_mode = SoundMode::Pulse;
};

class Engine {
public:
    Engine();
    ~Engine();
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    bool connected();

    // Persisted lighting: written to the keyboard's flash (survives replug, 2.4G).
    // effect: 0 = off, 1 = static, 2 = breathing, 3 = spectrum, 11 = wave, ...
    bool apply_effect(int effect, Rgb color, int bright_pct, double speed, std::string& err);
    bool apply_solid(Rgb color, int bright_pct, std::string& err);

    // Persisted per-key layout: writes slot n (0..4) to 0xBC00 + 0x17A*n and
    // switches the keyboard to custom mode 0x20 + n.
    bool save_perkey(int slot, const StreamSpec& spec, std::string& err);

    // Live host streaming through Col08 (not persisted, USB only).
    bool start_stream(const StreamSpec& spec, std::string& err);
    void update_stream(const StreamSpec& spec);
    // Updates only the stage-3 reaction fields of the live spec (keeps the
    // per-key canvas and pattern untouched).
    void update_reaction(const StreamSpec& src);
    void stop_stream();
    bool streaming() const { return streaming_.load(); }

    // Live inputs shared with the host (Raw Input) and the audio capture thread.
    KeyActivity& key_activity() { return keys_; }
    AudioActivity& audio_activity() { return audio_; }

    // Raw diagnostics.
    bool read_page(uint16_t addr, uint8_t cmd, std::vector<uint8_t>& payload);

private:
    bool read_page_locked(uint16_t addr, uint8_t cmd, std::vector<uint8_t>& payload, std::string* err = nullptr);
    bool store_page_locked(uint16_t addr, const std::vector<uint8_t>& payload, std::string& err);
    bool write_live_config_locked(std::vector<uint8_t>& cfg, std::string& err);
    bool send_config_only_locked(const std::vector<uint8_t>& cfg, std::string& err);
    bool apply_buffers_locked(const std::vector<uint8_t>& palette,
                              const std::vector<uint8_t>& cfg, std::string& err);
    bool enter_stream_mode_locked(std::string& err);
    std::vector<uint8_t> live_config_locked(std::string* err = nullptr);
    static std::vector<uint8_t> make_palette(Rgb color);

    void stream_loop(StreamSpec spec);
    static std::vector<uint8_t> build_frame(const StreamSpec& spec, double t);

    std::mutex io_mtx_;
    std::mutex spec_mtx_;
    std::thread thread_;
    std::atomic<bool> streaming_{false};
    std::atomic<bool> stop_{false};
    StreamSpec spec_;
    KeyActivity keys_;    // live key pulses (stage 3 feeds this)
    AudioActivity audio_; // live loopback levels (stage 3 feeds this)
};

}  // namespace kbw
