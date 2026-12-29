#include "kbw_core.hpp"
#include "kbw_buffers.h"

#include <windows.h>
#include <setupapi.h>
#include <hidsdi.h>
#include <hidpi.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <thread>
#include <unordered_map>

namespace kbw {
namespace {

constexpr uint16_t VID = 0x258A;
constexpr uint16_t PID = 0x0049;

// Offsets inside the 1032-byte CONFIG buffer (8-byte report header + 1 KB page).
constexpr size_t LIVE_COPY_LEN = 254;   // 0xB600..0xB6FD comes back from the keyboard
constexpr size_t REC = 14;              // record 0 starts at buffer offset 8 + 6

constexpr size_t OFF_CUSTOM_FLAG = REC + 0x06;
constexpr size_t OFF_EFFECT = REC + 0x07;
constexpr size_t OFF_CUSTOM_MODE = REC + 0x08;
constexpr size_t OFF_PARAMS = REC + 0x16;
constexpr size_t OFF_CUSTOM_PARAMS = REC + 0x52;  // five pairs for Custom slots 0..4

constexpr uint8_t COLOR_ANNOUNCE_CFG[6] = {0x05, 0x83, 0xB6, 0x00, 0x00, 0x00};
constexpr uint8_t COLOR_ANNOUNCE_PAL[6] = {0x05, 0x88, 0xB8, 0x00, 0x00, 0x00};

struct ColPaths {
    std::wstring c5, c6, c8;
    bool valid() const { return !c5.empty() && !c6.empty() && !c8.empty(); }
};

bool find_cols(ColPaths& out) {
    out = {};
    ColPaths wired, wireless;
    GUID guid{};
    HidD_GetHidGuid(&guid);
    HDEVINFO set = SetupDiGetClassDevsW(&guid, nullptr, nullptr,
                                        DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) return false;

    SP_DEVICE_INTERFACE_DATA ifd{};
    ifd.cbSize = sizeof(ifd);
    for (DWORD i = 0; SetupDiEnumDeviceInterfaces(set, nullptr, &guid, i, &ifd); ++i) {
        DWORD needed = 0;
        SetupDiGetDeviceInterfaceDetailW(set, &ifd, nullptr, 0, &needed, nullptr);
        if (needed == 0) continue;
        std::vector<uint8_t> buf(needed);
        auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(buf.data());
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (!SetupDiGetDeviceInterfaceDetailW(set, &ifd, detail, needed, nullptr, nullptr)) continue;

        std::wstring path = detail->DevicePath;
        std::wstring lower = path;
        std::transform(lower.begin(), lower.end(), lower.begin(),
                       [](wchar_t c) { return (wchar_t)towlower(c); });
        // Wired KBW-G400 is 258a:0049; its 2.4 GHz receiver is 25a7:fa70.
        // Both expose MI_01 vendor collections, but the receiver only has an
        // 8-byte feature report (no flash page / config transport), so when
        // both are plugged in the wired keyboard always wins.
        const bool is_wired = lower.find(L"vid_258a&pid_0049") != std::wstring::npos;
        const bool is_wireless = lower.find(L"vid_25a7&pid_fa70") != std::wstring::npos;
        if (!is_wired && !is_wireless) continue;
        if (lower.find(L"&mi_01") == std::wstring::npos) continue;

        ColPaths& dst = is_wired ? wired : wireless;
        if (lower.find(L"&col05#") != std::wstring::npos) dst.c5 = path;
        else if (lower.find(L"&col06#") != std::wstring::npos) dst.c6 = path;
        else if (lower.find(L"&col08#") != std::wstring::npos) dst.c8 = path;
    }
    SetupDiDestroyDeviceInfoList(set);
    if (wired.valid()) out = wired;
    else if (wireless.valid()) out = wireless;
    return out.valid();
}

HANDLE open_path(const std::wstring& path) {
    if (path.empty()) return INVALID_HANDLE_VALUE;
    return CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                       FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                       OPEN_EXISTING, 0, nullptr);
}

int feature_report_len(HANDLE h) {
    PHIDP_PREPARSED_DATA pp = nullptr;
    if (!HidD_GetPreparsedData(h, &pp)) return -1;
    HIDP_CAPS caps{};
    NTSTATUS st = HidP_GetCaps(pp, &caps);
    HidD_FreePreparsedData(pp);
    if (st != HIDP_STATUS_SUCCESS) return -1;
    return caps.FeatureReportByteLength;
}

bool set_feature(HANDLE h, const uint8_t* data, size_t len) {
    int flen = feature_report_len(h);
    if (flen <= 0) return false;
    std::vector<uint8_t> buf((size_t)flen, 0);
    std::memcpy(buf.data(), data, std::min(len, (size_t)flen));
    return HidD_SetFeature(h, buf.data(), (ULONG)flen) != FALSE;
}

bool get_feature(HANDLE h, uint8_t report_id, std::vector<uint8_t>& out) {
    int flen = feature_report_len(h);
    if (flen <= 0) return false;
    out.assign((size_t)flen, 0);
    out[0] = report_id;
    if (!HidD_GetFeature(h, out.data(), (ULONG)flen)) return false;
    return true;
}

struct ScopedHandle {
    HANDLE h = INVALID_HANDLE_VALUE;
    explicit ScopedHandle(const std::wstring& path) : h(open_path(path)) {}
    ~ScopedHandle() {
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
    bool ok() const { return h != INVALID_HANDLE_VALUE; }
};

uint8_t scale_channel(uint8_t c, double factor) {
    double v = std::lround(c * factor);
    return (uint8_t)std::clamp(v, 0.0, 255.0);
}

Rgb scale_rgb(Rgb c, int bright_pct) {
    double f = std::clamp(bright_pct / 100.0, 0.0, 1.0);
    return {scale_channel(c[0], f), scale_channel(c[1], f), scale_channel(c[2], f)};
}

int bright_nibble(int bright_pct) {
    double f = std::clamp(bright_pct / 100.0, 0.0, 1.0);
    int n = (int)std::lround(f * 4.0);
    return std::clamp(n == 0 && bright_pct > 0 ? 1 : n, 0, 4);
}

int speed_nibble(double speed) {
    double f = std::clamp((speed - 0.2) / 2.8, 0.0, 1.0);
    return std::clamp((int)std::lround(f * 4.0), 0, 4);
}

std::array<float, 3> hsv_to_rgb(double h, double s, double v) {
    h = h - std::floor(h);
    double i = std::floor(h * 6.0);
    double f = h * 6.0 - i;
    double p = v * (1.0 - s);
    double q = v * (1.0 - f * s);
    double t = v * (1.0 - (1.0 - f) * s);
    double r = 0, g = 0, b = 0;
    switch (((int)i) % 6) {
        case 0: r = v; g = t; b = p; break;
        case 1: r = q; g = v; b = p; break;
        case 2: r = p; g = v; b = t; break;
        case 3: r = p; g = q; b = v; break;
        case 4: r = t; g = p; b = v; break;
        default: r = v; g = p; b = q; break;
    }
    return {(float)r, (float)g, (float)b};
}

}  // namespace

// ---------------------------------------------------------------- key / grid map

int led_for_key(const std::string& name) {
    static const struct { const char* key; int led; } table[] = {
        {"esc", 1}, {"tab", 2}, {"capslock", 3}, {"lshift", 4}, {"lctrl", 5},
        {"1", 7}, {"q", 8}, {"a", 9}, {"z", 10}, {"lwin", 11},
        {"2", 13}, {"w", 14}, {"s", 15}, {"x", 16}, {"lalt", 17},
        {"3", 19}, {"e", 20}, {"d", 21}, {"c", 22},
        {"4", 25}, {"r", 26}, {"f", 27}, {"v", 28},
        {"5", 31}, {"t", 32}, {"g", 33}, {"b", 34}, {"space", 35},
        {"6", 37}, {"y", 38}, {"h", 39}, {"n", 40},
        {"7", 43}, {"u", 44}, {"j", 45}, {"m", 46},
        {"8", 49}, {"i", 50}, {"k", 51}, {",", 52}, {"left", 53}, {"ralt", 53},
        {"9", 55}, {"o", 56}, {"l", 57}, {".", 58}, {"down", 59}, {"menu", 59},
        {"0", 61}, {"p", 62}, {";", 63}, {"up", 64}, {"/", 64},
        {"right", 65}, {"rctrl", 65},
        {"-", 67}, {"[", 68}, {"'", 69},
        {"=", 73}, {"]", 74},
        {"backspace", 79}, {"\\", 80}, {"enter", 81}, {"rshift", 82},
    };
    for (const auto& e : table) {
        if (name == e.key) return e.led;
    }
    return -1;
}

int grid_cell_for_led(int led) {
    // Physical 21x6 grid used by the firmware's custom per-key slots.
    // Rows 1..3: X follows the matrix column.  Z row is shifted one column
    // right (X2 = Z).  Row 5 uses the standard bottom-row positions.
    if (led < 0 || led >= LED_COUNT) return -1;
    int col = led / 6;
    int row = led % 6;
    switch (row) {
        case 1:  // Esc 1..0 - = Backspace
            if (col >= 0 && col <= 13) return 21 + col;
            return -1;
        case 2:  // Tab Q..P [ ] backslash
            if (col >= 0 && col <= 13) return 42 + col;
            return -1;
        case 3:  // Caps A..' Enter (no ISO key)
            if (col >= 0 && col <= 11) return 63 + col;
            if (col == 13) return 63 + 13;
            return -1;
        case 4:
            switch (col) {
                case 0: return 84;   // LShift
                case 1: return 86;   // Z  (X2, shifted one right)
                case 2: return 87;
                case 3: return 88;
                case 4: return 89;
                case 5: return 90;
                case 6: return 91;
                case 7: return 92;
                case 8: return 93;   // ,
                case 9: return 94;   // .
                case 10: return 95;  // /
                case 13: return 96;  // RShift
                default: return -1;
            }
        case 5:
            switch (col) {
                case 0: return 105;  // LCtrl
                case 1: return 106;  // LWin
                case 2: return 107;  // LAlt
                case 5: return 110;  // Space
                case 8: return 113;  // RAlt / Left
                case 9: return 114;  // Menu / Down
                case 10: return 115; // RCtrl / Right
                default: return -1;
            }
        default:
            return -1;
    }
}

// ---------------------------------------------------------------- Live inputs

KeyActivity::KeyActivity() {
    clear();
}

void KeyActivity::clear() {
    for (auto& t : press_time) t.store(0.0);
    for (auto& l : wave_led) l.store(-1);
    for (auto& t : wave_time) t.store(0.0);
    press_seq.store(0);
}

void KeyActivity::press(int led, double now) {
    if (led < 0 || led >= LED_COUNT) return;
    press_time[led].store(now, std::memory_order_relaxed);
    const uint32_t seq = press_seq.load(std::memory_order_relaxed) + 1;
    const int slot = (int)((seq - 1) % WAVE_SLOTS);
    // Payload first, then the sequence counter publishes the record.
    wave_led[slot].store(led, std::memory_order_relaxed);
    wave_time[slot].store(now, std::memory_order_relaxed);
    press_seq.store(seq, std::memory_order_release);
}

// ---------------------------------------------------------------- Engine

Engine::Engine() = default;

Engine::~Engine() {
    stop_stream();
}

bool Engine::connected() {
    ColPaths cols;
    return find_cols(cols);
}

bool Engine::read_page_locked(uint16_t addr, uint8_t cmd, std::vector<uint8_t>& payload,
                              std::string* err) {
    ColPaths cols;
    if (!find_cols(cols)) {
        if (err) *err = "keyboard not found (plug in via USB-C)";
        return false;
    }
    ScopedHandle c5(cols.c5), c6(cols.c6);
    if (!c5.ok() || !c6.ok()) {
        if (err) *err = "cannot open keyboard HID collections";
        return false;
    }

    uint8_t cmd_buf[6] = {0x05, cmd, (uint8_t)(addr >> 8), (uint8_t)(addr & 0xFF), 0, 0};
    std::vector<uint8_t> reply;
    for (int attempt = 0; attempt < 4; ++attempt) {
        if (!set_feature(c5.h, cmd_buf, sizeof(cmd_buf))) {
            if (err) *err = "SET_FEATURE read command failed";
            Sleep(20);
            continue;
        }
        Sleep(30);
        if (!get_feature(c6.h, 0x06, reply)) {
            if (err) *err = "GET_FEATURE failed";
            Sleep(20 * (attempt + 1));
            continue;
        }
        uint8_t hi = (uint8_t)(addr >> 8), lo = (uint8_t)(addr & 0xFF);
        size_t start = 0;
        if (reply.size() >= 8 && reply[0] == 0x06 && reply[2] == hi && reply[3] == lo) {
            start = 8;
        } else if (reply.size() >= 7 && reply[0] == cmd && reply[1] == hi && reply[2] == lo) {
            start = 7;
        } else if (reply.size() >= 8) {
            if (reply[0] == 0x06) {
                // Some firmware returns the requested page at the report
                // payload offset while zeroing the echoed command/address.
                start = 8;
            } else {
                if (err) *err = "unexpected feature reply header";
                Sleep(20 * (attempt + 1));
                continue;
            }
        } else {
            if (err) *err = "short feature reply";
            Sleep(20 * (attempt + 1));
            continue;
        }
        payload.assign(1024, 0);
        if (start < reply.size()) {
            size_t n = std::min<size_t>(1024, reply.size() - start);
            std::memcpy(payload.data(), reply.data() + start, n);
        }
        return true;
    }
    return false;
}

bool Engine::read_page(uint16_t addr, uint8_t cmd, std::vector<uint8_t>& payload) {
    std::lock_guard<std::mutex> lk(io_mtx_);
    return read_page_locked(addr, cmd, payload, nullptr);
}

bool Engine::store_page_locked(uint16_t addr, const std::vector<uint8_t>& payload,
                               std::string& err) {
    if (payload.size() != 1024) {
        err = "internal: block payload is not 1024 bytes";
        return false;
    }
    ColPaths cols;
    if (!find_cols(cols)) {
        err = "keyboard not found (plug in via USB-C)";
        return false;
    }
    ScopedHandle c5(cols.c5), c6(cols.c6);
    if (!c5.ok() || !c6.ok()) {
        err = "cannot open keyboard HID collections";
        return false;
    }
    uint8_t hi = (uint8_t)(addr >> 8), lo = (uint8_t)(addr & 0xFF);
    uint8_t cmd_buf[6] = {0x05, 0x09, hi, lo, 0, 0};
    if (!set_feature(c5.h, cmd_buf, sizeof(cmd_buf))) {
        err = "SET_FEATURE store command failed";
        return false;
    }
    Sleep(20);

    std::vector<uint8_t> body(1032, 0);
    body[0] = 0x06;
    body[1] = 0x09;
    body[2] = hi;
    body[3] = lo;
    std::memcpy(body.data() + 8, payload.data(), 1024);
    if (!set_feature(c6.h, body.data(), body.size())) {
        err = "SET_FEATURE store data failed";
        return false;
    }
    Sleep(150);

    // Verify the write landed in flash.
    std::vector<uint8_t> back;
    if (!read_page_locked(addr, 0x84, back, &err)) return false;
    for (size_t i = 0; i < 1024; ++i) {
        if (back[i] != payload[i]) {
            char msg[96];
            std::snprintf(msg, sizeof(msg), "flash verify failed at 0x%04X", (unsigned)(addr + i));
            err = msg;
            return false;
        }
    }
    return true;
}

std::vector<uint8_t> Engine::live_config_locked(std::string* err) {
    std::vector<uint8_t> cfg(KBW_CONFIG, KBW_CONFIG + sizeof(KBW_CONFIG));
    std::vector<uint8_t> page;
    if (read_page_locked(0xB600, 0x83, page, err)) {
        size_t n = std::min(LIVE_COPY_LEN, page.size());
        std::memcpy(cfg.data() + 8, page.data(), n);
    } else if (err) {
        return {};
    }
    return cfg;
}

std::vector<uint8_t> Engine::make_palette(Rgb color) {
    std::vector<uint8_t> pal(KBW_PALETTE, KBW_PALETTE + sizeof(KBW_PALETTE));
    for (size_t i = 8; i + 2 < 1016; i += 3) {
        pal[i] = color[0];
        pal[i + 1] = color[1];
        pal[i + 2] = color[2];
    }
    return pal;
}

bool Engine::apply_buffers_locked(const std::vector<uint8_t>& palette,
                                  const std::vector<uint8_t>& cfg, std::string& err) {
    ColPaths cols;
    if (!find_cols(cols)) {
        err = "keyboard not found (plug in via USB-C)";
        return false;
    }
    ScopedHandle c5(cols.c5), c6(cols.c6);
    if (!c5.ok() || !c6.ok()) {
        err = "cannot open keyboard HID collections";
        return false;
    }
    set_feature(c5.h, COLOR_ANNOUNCE_CFG, sizeof(COLOR_ANNOUNCE_CFG));
    set_feature(c5.h, COLOR_ANNOUNCE_PAL, sizeof(COLOR_ANNOUNCE_PAL));
    Sleep(20);
    if (!set_feature(c6.h, palette.data(), palette.size())) {
        err = "palette write failed";
        return false;
    }
    Sleep(20);
    if (!set_feature(c6.h, cfg.data(), cfg.size())) {
        err = "config write failed";
        return false;
    }
    Sleep(80);
    return true;
}

bool Engine::send_config_only_locked(const std::vector<uint8_t>& cfg, std::string& err) {
    ColPaths cols;
    if (!find_cols(cols)) {
        err = "keyboard not found (plug in via USB-C)";
        return false;
    }
    ScopedHandle c5(cols.c5), c6(cols.c6);
    if (!c5.ok() || !c6.ok()) {
        err = "cannot open keyboard HID collections";
        return false;
    }
    set_feature(c5.h, COLOR_ANNOUNCE_CFG, sizeof(COLOR_ANNOUNCE_CFG));
    Sleep(20);
    if (!set_feature(c6.h, cfg.data(), cfg.size())) {
        err = "config write failed";
        return false;
    }
    Sleep(80);
    return true;
}

bool Engine::write_live_config_locked(std::vector<uint8_t>& cfg, std::string& err) {
    return apply_buffers_locked(make_palette({0, 0, 0}), cfg, err);
}

bool Engine::apply_solid(Rgb color, int bright_pct, std::string& err) {
    return apply_effect(1, color, bright_pct, 1.0, err);
}

bool Engine::apply_effect(int effect, Rgb color, int bright_pct, double speed, std::string& err) {
    if (effect < 0 || effect > 20) {
        err = "effect out of range (0..20)";
        return false;
    }
    stop_stream();
    std::lock_guard<std::mutex> lk(io_mtx_);
    auto cfg = live_config_locked();

    cfg[OFF_CUSTOM_FLAG] = 0;
    cfg[OFF_EFFECT] = (uint8_t)effect;

    Rgb pal_color = color;
    int nib = bright_nibble(bright_pct);
    int spd = speed_nibble(speed);
    if (effect == 1) {
        pal_color = scale_rgb(color, bright_pct);
        nib = 4;  // full duty, brightness comes from the palette colour
    }
    if (effect >= 1 && effect <= 20) {
        size_t p = OFF_PARAMS + (size_t)(2 * effect);
        cfg[p] = 0;  // palette colour index 0 (all palette entries hold pal_color)
        cfg[p + 1] = (uint8_t)((spd << 4) | nib);
    }

    return apply_buffers_locked(make_palette(pal_color), cfg, err);
}

bool Engine::save_perkey(int slot, const StreamSpec& spec, std::string& err) {
    if (slot < 0 || slot > 4) {
        err = "per-key slot out of range (0..4)";
        return false;
    }
    stop_stream();
    std::lock_guard<std::mutex> lk(io_mtx_);

    auto cfg = live_config_locked(&err);
    if (cfg.empty()) return false;

    std::vector<uint8_t> block0, block1;
    if (!read_page_locked(0xBC00, 0x84, block0, &err)) return false;
    if (!read_page_locked(0xC000, 0x84, block1, &err)) return false;

    // Custom slots contain a static 126-key snapshot.  Render parameter-only
    // patterns as a still image too (especially gradients); the PC Col08
    // animation is never copied into flash frame by frame.  Keep brightness
    // at 100% here because the custom-mode brightness nibble below is the
    // single brightness control applied by the firmware.
    StreamSpec snapshot_spec = spec;
    snapshot_spec.bright = 100;
    const auto frame = build_frame(snapshot_spec, 0.0);

    std::array<uint8_t, 0x17A> layout{};
    for (int i = 0; i < LED_COUNT; ++i) {
        int cell = grid_cell_for_led(i);
        if (cell < 0) continue;
        const Rgb c = {
            frame[4 + i * 3 + 0],
            frame[4 + i * 3 + 1],
            frame[4 + i * 3 + 2],
        };
        layout[cell] = c[2];                // B plane
        layout[126 + cell] = c[1];          // G plane
        layout[252 + cell] = c[0];          // R plane
    }

    const size_t base = (size_t)slot * layout.size();
    for (size_t k = 0; k < layout.size(); ++k) {
        size_t pos = base + k;
        if (pos < block0.size()) block0[pos] = layout[k];
        else block1[pos - block0.size()] = layout[k];
    }

    if (base < block0.size() && !store_page_locked(0xBC00, block0, err)) return false;
    if (base + layout.size() > block0.size() && !store_page_locked(0xC000, block1, err)) return false;

    cfg[OFF_CUSTOM_FLAG] = 1;
    cfg[OFF_EFFECT] = 0x01;  // leave stream mode (0x04) / old firmware effect
    cfg[OFF_CUSTOM_MODE] = (uint8_t)(0x20 + slot);
    const size_t brightness_offset = OFF_CUSTOM_PARAMS + (size_t)(2 * slot) + 1;
    const int nib = bright_nibble(spec.bright);
    cfg[brightness_offset] = (uint8_t)((cfg[brightness_offset] & 0xF0) | nib);
    if (!send_config_only_locked(cfg, err)) return false;

    const auto active = live_config_locked(&err);
    if (active.empty()) return false;
    if (active[OFF_CUSTOM_FLAG] != cfg[OFF_CUSTOM_FLAG] ||
        active[OFF_CUSTOM_MODE] != cfg[OFF_CUSTOM_MODE] ||
        (active[brightness_offset] & 0x0F) != nib) {
        err = "custom mode or brightness did not persist in keyboard configuration";
        return false;
    }
    return true;
}

bool Engine::enter_stream_mode_locked(std::string& err) {
    auto cfg = live_config_locked();
    cfg[OFF_CUSTOM_FLAG] = 0;
    cfg[OFF_EFFECT] = 0x04;
    return send_config_only_locked(cfg, err);
}

// ---------------------------------------------------------------- Effect engine

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kTwoPi = 2.0 * kPi;

double clamp01(double v) { return std::clamp(v, 0.0, 1.0); }
double fract01(double v) { return v - std::floor(v); }

Rgb lerp_rgb(const Rgb& a, const Rgb& b, double t) {
    t = clamp01(t);
    auto mix = [t](uint8_t x, uint8_t y) {
        return (uint8_t)std::clamp<long>(std::lround(x + (y - x) * t), 0, 255);
    };
    return {mix(a[0], b[0]), mix(a[1], b[1]), mix(a[2], b[2])};
}

Rgb shade_rgb(const Rgb& c, double factor) {
    factor = clamp01(factor);
    auto f = [factor](uint8_t v) {
        return (uint8_t)std::clamp<long>(std::lround(v * factor), 0, 255);
    };
    return {f(c[0]), f(c[1]), f(c[2])};
}

Rgb from_unit_rgb(const std::array<float, 3>& f, double factor) {
    factor = clamp01(factor);
    auto f8 = [factor](float v) {
        return (uint8_t)std::clamp<long>(std::lround((double)v * 255.0 * factor), 0, 255);
    };
    return {f8(f[0]), f8(f[1]), f8(f[2])};
}

struct LedPoint {
    double x;  // 0..1 across the layout
    double y;  // 0..1 top to bottom
};

// Physical LED positions on the 21x6 firmware grid, normalised to 0..1.
const std::array<LedPoint, LED_COUNT>& led_positions() {
    static const std::array<LedPoint, LED_COUNT> table = [] {
        std::array<LedPoint, LED_COUNT> pts{};
        for (int i = 0; i < LED_COUNT; ++i) {
            double x, y;
            int cell = grid_cell_for_led(i);
            if (cell >= 0) {
                int gx = cell % 21;
                int gy = cell / 21;  // physical row 1..5
                x = clamp01(gx / 13.0);
                y = clamp01((gy - 1) / 4.0);
            } else {
                x = clamp01((i / 6) / 13.0);
                y = clamp01((i % 6) / 5.0);
            }
            pts[i] = {x, y};
        }
        return pts;
    }();
    return table;
}

// 0 at the origin of the chosen direction, 1 at its far end.
double direction_depth(Direction dir, double x, double y) {
    switch (dir) {
        case Direction::Left: return 1.0 - x;
        case Direction::Up: return 1.0 - y;
        case Direction::Down: return y;
        case Direction::Right:
        default: return x;
    }
}

bool is_horizontal(Direction dir) {
    return dir == Direction::Right || dir == Direction::Left;
}

// Wave shaping: smoothness 0 -> narrow crisp pulses, 1 -> pure sine.
double ease_curve(double w, double smoothness) {
    const double gamma = 1.0 + 2.0 * (1.0 - clamp01(smoothness));
    return std::pow(clamp01(w), gamma);
}

// Gradient shaping: 0 -> linear, 1 -> smoothstep.
double blend_curve(double d, double smoothness) {
    const double u = clamp01(d);
    const double s = u * u * (3.0 - 2.0 * u);
    return u + (s - u) * clamp01(smoothness);
}

uint64_t mix_hash(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

double hash01(uint64_t x) {
    return (double)(mix_hash(x) >> 11) * (1.0 / 9007199254740992.0);
}

using RenderFn = void (*)(const StreamSpec&, const EffectContext&, std::array<Rgb, LED_COUNT>&);

// --- static: solid colour, two-colour layout gradient, or per-key canvas ------

void render_static(const StreamSpec& spec, const EffectContext&, std::array<Rgb, LED_COUNT>& out) {
    const auto& pos = led_positions();
    const double br = clamp01(spec.bright / 100.0);
    const double sm = clamp01(spec.smoothness);
    for (int i = 0; i < LED_COUNT; ++i) {
        if (spec.has[i]) {
            out[i] = shade_rgb(spec.leds[i], br);
        } else if (spec.gradient) {
            const double d = direction_depth(spec.direction, pos[i].x, pos[i].y);
            out[i] = shade_rgb(lerp_rgb(spec.color, spec.color2, blend_curve(d, sm)), br);
        } else {
            out[i] = shade_rgb(spec.base, br);
        }
    }
}

// --- breathing: pulse of one or two colours, optional per-key chase delay ------

void render_breathing(const StreamSpec& spec, const EffectContext& ctx,
                      std::array<Rgb, LED_COUNT>& out) {
    const auto& pos = led_positions();
    const double br = clamp01(spec.bright / 100.0);
    const double sm = clamp01(spec.smoothness);
    const double sp = std::clamp(spec.speed, 0.05, 4.0);
    const double ch = clamp01(spec.chase);
    for (int i = 0; i < LED_COUNT; ++i) {
        const double d = direction_depth(spec.direction, pos[i].x, pos[i].y);
        const double phase = kTwoPi * (ctx.t * sp * 0.5 - ch * d);
        const double w = 0.5 + 0.5 * std::sin(phase);
        const double k = ease_curve(w, sm);
        const double inten = 0.08 + 0.92 * k;
        const Rgb c = spec.gradient ? lerp_rgb(spec.color, spec.color2, k) : spec.color;
        out[i] = shade_rgb(c, br * inten);
    }
}

// --- rainbow: full hue sweep, direction reverses it, chase adds phase lag ------

void render_rainbow(const StreamSpec& spec, const EffectContext& ctx,
                    std::array<Rgb, LED_COUNT>& out) {
    const auto& pos = led_positions();
    const double br = clamp01(spec.bright / 100.0);
    const double sp = std::clamp(spec.speed, 0.05, 4.0);
    const double ch = clamp01(spec.chase);
    const bool reverse = spec.direction == Direction::Left || spec.direction == Direction::Up;
    for (int i = 0; i < LED_COUNT; ++i) {
        const double spatial = reverse
            ? 1.0 - (double)i / (LED_COUNT - 1)
            : (double)i / (LED_COUNT - 1);
        const double d = direction_depth(spec.direction, pos[i].x, pos[i].y);
        const double hue = spatial + ctx.t * sp - ch * d * sp;
        out[i] = from_unit_rgb(hsv_to_rgb(hue, 1.0, 1.0), br);
    }
}

// --- wave: travelling band along direction; colour -> color2 if gradient ------

void render_wave(const StreamSpec& spec, const EffectContext& ctx,
                 std::array<Rgb, LED_COUNT>& out) {
    const auto& pos = led_positions();
    const double br = clamp01(spec.bright / 100.0);
    const double sm = clamp01(spec.smoothness);
    const double sp = std::clamp(spec.speed, 0.05, 4.0);
    const double ch = clamp01(spec.chase);
    const double cycles = is_horizontal(spec.direction) ? 4.5 : 2.5;
    for (int i = 0; i < LED_COUNT; ++i) {
        const double d = direction_depth(spec.direction, pos[i].x, pos[i].y);
        const double phase = kTwoPi * (d * cycles - ctx.t * sp * 0.5 - ch * d * 0.5);
        const double w = 0.5 + 0.5 * std::sin(phase);
        const double k = ease_curve(w, sm);
        const Rgb c = spec.gradient ? lerp_rgb(spec.color, spec.color2, d) : spec.color;
        out[i] = shade_rgb(c, br * k);
    }
}

// --- marquee: comet with a soft tail; chase adds an echo comet -----------------

void render_marquee(const StreamSpec& spec, const EffectContext& ctx,
                    std::array<Rgb, LED_COUNT>& out) {
    const auto& pos = led_positions();
    const double br = clamp01(spec.bright / 100.0);
    const double sm = clamp01(spec.smoothness);
    const double sp = std::clamp(spec.speed, 0.05, 4.0);
    const double ch = clamp01(spec.chase);
    const double head = fract01(ctx.t * sp * 0.5);
    const double tail = 0.18 + 0.45 * sm;
    auto comet = [sm, tail](double h, double d, double* blend_out) -> double {
        const double behind = fract01(h - d + 1.0);
        if (blend_out) *blend_out = clamp01(behind / tail);
        if (behind >= tail) return 0.0;
        return ease_curve(1.0 - behind / tail, sm);
    };
    for (int i = 0; i < LED_COUNT; ++i) {
        const double d = direction_depth(spec.direction, pos[i].x, pos[i].y);
        double blend = 0.0;
        double k = comet(head, d, &blend);
        if (ch > 0.001) k = std::max(k, 0.8 * comet(fract01(head - 0.5 * ch), d, nullptr));
        const Rgb c = spec.gradient ? lerp_rgb(spec.color, spec.color2, blend) : spec.color;
        out[i] = shade_rgb(c, br * k);
    }
}

// --- gradient: static two-colour gradient across the layout --------------------

void render_gradient(const StreamSpec& spec, const EffectContext&,
                     std::array<Rgb, LED_COUNT>& out) {
    const auto& pos = led_positions();
    const double br = clamp01(spec.bright / 100.0);
    const double sm = clamp01(spec.smoothness);
    for (int i = 0; i < LED_COUNT; ++i) {
        const double d = direction_depth(spec.direction, pos[i].x, pos[i].y);
        out[i] = shade_rgb(lerp_rgb(spec.color, spec.color2, blend_curve(d, sm)), br);
    }
}

// --- centerwave: rings radiating from the middle of the keyboard ---------------

void render_centerwave(const StreamSpec& spec, const EffectContext& ctx,
                       std::array<Rgb, LED_COUNT>& out) {
    const auto& pos = led_positions();
    const double br = clamp01(spec.bright / 100.0);
    const double sm = clamp01(spec.smoothness);
    const double sp = std::clamp(spec.speed, 0.05, 4.0);
    const double ch = clamp01(spec.chase);
    for (int i = 0; i < LED_COUNT; ++i) {
        const double dx = pos[i].x - 0.5;
        const double dy = pos[i].y - 0.5;
        const double r = clamp01(std::sqrt(dx * dx + dy * dy) / 0.7071067811865476);
        const double phase = kTwoPi * (r * 2.5 - ctx.t * sp * 0.5 - ch * r * 0.5);
        const double w = 0.5 + 0.5 * std::sin(phase);
        const double k = ease_curve(w, sm);
        const Rgb c = spec.gradient ? lerp_rgb(spec.color, spec.color2, r) : spec.color;
        out[i] = shade_rgb(c, br * k);
    }
}

// --- sparkle: deterministic per-LED twinkle (no stored state) -------------------

void render_sparkle(const StreamSpec& spec, const EffectContext& ctx,
                    std::array<Rgb, LED_COUNT>& out) {
    const auto& pos = led_positions();
    const double br = clamp01(spec.bright / 100.0);
    const double sm = clamp01(spec.smoothness);
    const double sp = std::clamp(spec.speed, 0.05, 4.0);
    const double ch = clamp01(spec.chase);
    for (int i = 0; i < LED_COUNT; ++i) {
        const double d = direction_depth(spec.direction, pos[i].x, pos[i].y);
        const double f = 0.35 + 1.05 * hash01((uint64_t)i * 0x9e3779b97f4a7c15ULL + 1);
        const double ph = hash01((uint64_t)i * 0xc2b2ae3d27d4eb4fULL + 7);
        const double w = 0.5 + 0.5 * std::sin(kTwoPi * (ctx.t * sp * f + ph - ch * d));
        const double k = ease_curve(w, sm);
        const Rgb c = spec.gradient
            ? lerp_rgb(spec.color, spec.color2,
                       hash01((uint64_t)i * 0x27d4eb2f165667c5ULL + 3))
            : spec.color;
        out[i] = shade_rgb(c, br * k);
    }
}

// --- perkey_rainbow: rainbow mapped over the physical layout, not LED order -----

void render_perkey_rainbow(const StreamSpec& spec, const EffectContext& ctx,
                           std::array<Rgb, LED_COUNT>& out) {
    const auto& pos = led_positions();
    const double br = clamp01(spec.bright / 100.0);
    const double sp = std::clamp(spec.speed, 0.05, 4.0);
    const double ch = clamp01(spec.chase);
    for (int i = 0; i < LED_COUNT; ++i) {
        const double d = direction_depth(spec.direction, pos[i].x, pos[i].y);
        const double hue = d * 0.85 + (1.0 - pos[i].y) * 0.25
                         - ctx.t * sp * 0.25 - ch * d * 0.5;
        out[i] = from_unit_rgb(hsv_to_rgb(hue, 1.0, 1.0), br);
    }
}

RenderFn pattern_lookup(const std::string& name) {
    static const std::unordered_map<std::string, RenderFn> registry = {
        {"static", render_static},
        {"breathing", render_breathing},
        {"rainbow", render_rainbow},
        {"wave", render_wave},
        {"marquee", render_marquee},
        {"gradient", render_gradient},
        {"centerwave", render_centerwave},
        {"sparkle", render_sparkle},
        {"perkey_rainbow", render_perkey_rainbow},
    };
    const auto it = registry.find(name);
    return it == registry.end() ? nullptr : it->second;
}

// Renders one 126-LED target frame (already scaled by brightness).
void render_pattern(const StreamSpec& spec, const EffectContext& ctx,
                    std::array<Rgb, LED_COUNT>& out) {
    RenderFn fn = pattern_lookup(spec.pattern);
    if (!fn) fn = render_static;
    fn(spec, ctx, out);
}

// ---------------------------------------------------------------- Reactive overlays (stage 3)
// Layer order: base PC pattern -> audio modulation -> key flash overlay.
// Both overlays respect the master brightness and never touch the base pattern.

Rgb boost_rgb(const Rgb& c, double factor, const Rgb& add, double add_k) {
    auto mix = [&](int idx) {
        return (uint8_t)std::clamp<long>(
            std::lround((double)c[idx] * factor + (double)add[idx] * add_k), 0, 255);
    };
    return {mix(0), mix(1), mix(2)};
}

void apply_audio_overlay(const StreamSpec& spec, const EffectContext& ctx,
                         std::array<Rgb, LED_COUNT>& out) {
    if (!spec.sound_react || !ctx.audio) return;
    const double br = clamp01(spec.bright / 100.0);
    if (br <= 0.0) return;
    const double sens = std::clamp(spec.sound_sens, 0.1, 4.0);
    const double level = clamp01(ctx.audio->level.load(std::memory_order_relaxed) * sens);
    const double bass = clamp01(ctx.audio->bass.load(std::memory_order_relaxed) * sens);
    const double mid = clamp01(ctx.audio->mid.load(std::memory_order_relaxed) * sens);
    const double treble = clamp01(ctx.audio->treble.load(std::memory_order_relaxed) * sens);
    const auto& pos = led_positions();

    for (int i = 0; i < LED_COUNT; ++i) {
        double k = 0.0;
        double glow = 0.0;
        switch (spec.sound_mode) {
            case SoundMode::Spectrum: {
                double e;
                if (pos[i].x < 0.5) {
                    const double w = pos[i].x * 2.0;
                    e = bass + (mid - bass) * w;
                } else {
                    const double w = (pos[i].x - 0.5) * 2.0;
                    e = mid + (treble - mid) * w;
                }
                k = clamp01(e);
                glow = k * 0.45;
                break;
            }
            case SoundMode::BassWave: {
                const double wave = 0.5 + 0.5 * std::sin(kTwoPi * (pos[i].y * 1.6 - ctx.t * 1.3));
                k = clamp01(bass * (0.25 + 0.75 * wave));
                glow = k * 0.55;
                break;
            }
            case SoundMode::Pulse:
            default:
                k = level;
                glow = level * 0.35;
                break;
        }
        if (k <= 0.0005) continue;
        out[i] = boost_rgb(out[i], 1.0 + 0.85 * k, spec.sound_color, glow * br);
    }
}

void apply_key_overlay(const StreamSpec& spec, const EffectContext& ctx,
                       std::array<Rgb, LED_COUNT>& out) {
    if (!spec.keys_react || !ctx.keys || ctx.now <= 0.0) return;
    const double br = clamp01(spec.bright / 100.0);
    const double strength = clamp01(spec.key_strength) * br;
    const double decay = std::clamp(spec.key_decay, 0.05, 2.0);
    if (strength <= 0.0) return;
    const double now = ctx.now;
    const auto& keys = *ctx.keys;
    std::array<double, LED_COUNT> env{};

    if (spec.key_mode == KeyMode::Wave) {
        const auto& pos = led_positions();
        const double speed = 1.25 / decay;        // ring reaches the far corner ~ at decay
        const double width = 0.16;                // ring thickness in layout units
        for (int slot = 0; slot < KeyActivity::WAVE_SLOTS; ++slot) {
            const double t = keys.wave_time[slot].load(std::memory_order_acquire);
            if (t <= 0.0) continue;
            const double age = now - t;
            if (age < 0.0 || age > decay) continue;
            const int src = keys.wave_led[slot].load(std::memory_order_relaxed);
            // The press ring can be overwritten concurrently: only use the
            // record when the timestamp stayed the same around the LED read.
            if (keys.wave_time[slot].load(std::memory_order_acquire) != t) continue;
            if (src < 0 || src >= LED_COUNT) continue;
            const double fade = std::pow(1.0 - age / decay, 1.5);
            const double radius = age * speed;
            for (int i = 0; i < LED_COUNT; ++i) {
                const double dx = pos[i].x - pos[src].x;
                const double dy = pos[i].y - pos[src].y;
                const double dist = std::sqrt(dx * dx + dy * dy);
                if (dist > radius + width * 4.0) continue;
                const double dd = dist - radius;
                const double ring = std::exp(-(dd * dd) / (2.0 * width * width));
                env[i] = std::max(env[i], fade * ring * 0.95);
            }
            const double k = 1.0 - age / decay;
            env[src] = std::max(env[src], k * k);
        }
    } else {
        for (int i = 0; i < LED_COUNT; ++i) {
            const double t = keys.press_time[i].load(std::memory_order_relaxed);
            if (t <= 0.0) continue;
            const double age = now - t;
            if (age < 0.0 || age > decay) continue;
            const double k = 1.0 - age / decay;
            env[i] = k * k;
        }
    }

    for (int i = 0; i < LED_COUNT; ++i) {
        if (env[i] <= 0.002) continue;
        out[i] = boost_rgb(out[i], 1.0, spec.key_color, strength * env[i]);
    }
}

// Packs 126 RGB slots into the Col08 feature report: 08 0a 7a 01 + 378 bytes.
std::vector<uint8_t> pack_frame(const std::array<Rgb, LED_COUNT>& leds) {
    std::vector<uint8_t> frame(4 + LED_COUNT * 3, 0);
    frame[0] = 0x08;
    frame[1] = 0x0A;
    frame[2] = 0x7A;
    frame[3] = 0x01;
    for (int i = 0; i < LED_COUNT; ++i) {
        frame[4 + i * 3 + 0] = leds[i][0];
        frame[4 + i * 3 + 1] = leds[i][1];
        frame[4 + i * 3 + 2] = leds[i][2];
    }
    return frame;
}

}  // namespace

// ---------------------------------------------------------------- Streaming

// Single-shot frame (tests / previews); the live loop below adds temporal
// smoothing on top of the same pattern renderers.
std::vector<uint8_t> Engine::build_frame(const StreamSpec& spec, double t) {
    EffectContext ctx;
    ctx.t = t;
    std::array<Rgb, LED_COUNT> leds{};
    render_pattern(spec, ctx, leds);
    return pack_frame(leds);
}

void Engine::stream_loop(StreamSpec spec) {
    ColPaths cols;
    if (!find_cols(cols)) {
        streaming_.store(false);
        return;
    }
    ScopedHandle c8(cols.c8);
    if (!c8.ok()) {
        streaming_.store(false);
        return;
    }
    auto start = std::chrono::steady_clock::now();
    auto last = start;
    int failures = 0;
    const auto period = std::chrono::milliseconds(28);

    std::array<Rgb, LED_COUNT> smoothed{};
    std::string smoothed_pattern;
    bool have_smoothed = false;

    EffectContext ctx;
    ctx.keys = &keys_;
    ctx.audio = &audio_;

    while (!stop_.load()) {
        {
            std::lock_guard<std::mutex> lk(spec_mtx_);
            spec = spec_;
        }
        auto now = std::chrono::steady_clock::now();
        ctx.t = std::chrono::duration<double>(now - start).count();
        ctx.dt = std::chrono::duration<double>(now - last).count();
        ctx.now = std::chrono::duration<double>(now.time_since_epoch()).count();
        last = now;

        // Layer order: base pattern -> audio modulation -> (smoothing) -> key flash.
        std::array<Rgb, LED_COUNT> target{};
        render_pattern(spec, ctx, target);
        apply_audio_overlay(spec, ctx, target);

        // Temporal smoothing ("плавность"): exponential blend toward the target
        // frame. Pattern changes snap immediately so switching never ghosts.
        const double sm = clamp01(spec.smoothness);
        if (have_smoothed && spec.pattern == smoothed_pattern && sm > 0.001) {
            const double alpha = 1.0 - 0.85 * sm * sm;
            for (int i = 0; i < LED_COUNT; ++i) {
                target[i] = lerp_rgb(smoothed[i], target[i], alpha);
            }
        }
        smoothed = target;
        smoothed_pattern = spec.pattern;
        have_smoothed = true;

        // Key flashes stay crisp: applied after smoothing so they are not dimmed
        // or smeared by the base pattern's smoothness setting.
        apply_key_overlay(spec, ctx, target);

        auto frame = pack_frame(target);
        if (!set_feature(c8.h, frame.data(), frame.size())) {
            if (++failures > 20) break;
        } else {
            failures = 0;
        }
        std::this_thread::sleep_for(period);
    }
    streaming_.store(false);
}

bool Engine::start_stream(const StreamSpec& spec, std::string& err) {
    stop_stream();
    if (spec.bright < 0) {
        err = "bad brightness";
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(io_mtx_);
        if (!enter_stream_mode_locked(err)) return false;
    }
    {
        std::lock_guard<std::mutex> lk(spec_mtx_);
        spec_ = spec;
    }
    stop_.store(false);
    streaming_.store(true);
    thread_ = std::thread([this, spec]() { stream_loop(spec); });
    return true;
}

void Engine::update_stream(const StreamSpec& spec) {
    std::lock_guard<std::mutex> lk(spec_mtx_);
    spec_ = spec;
}

void Engine::update_reaction(const StreamSpec& src) {
    std::lock_guard<std::mutex> lk(spec_mtx_);
    spec_.keys_react = src.keys_react;
    spec_.key_color = src.key_color;
    spec_.key_decay = src.key_decay;
    spec_.key_strength = src.key_strength;
    spec_.key_mode = src.key_mode;
    spec_.sound_react = src.sound_react;
    spec_.sound_color = src.sound_color;
    spec_.sound_sens = src.sound_sens;
    spec_.sound_decay = src.sound_decay;
    spec_.sound_mode = src.sound_mode;
}

void Engine::stop_stream() {
    stop_.store(true);
    if (thread_.joinable()) {
        if (thread_.get_id() != std::this_thread::get_id()) thread_.join();
    }
    streaming_.store(false);
}

}  // namespace kbw
