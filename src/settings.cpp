#include "settings.hpp"
#include <charconv>
#include <filesystem>
#include <fstream>
#include <string_view>

void Settings::normalize() {
    grid = std::clamp(grid, 0, 2);
    left = std::clamp(left, 0, 99);
    top = std::clamp(top, 0, 99);
    right = std::clamp(right, left + 1, 100);
    bottom = std::clamp(bottom, top + 1, 100);
    brightness = std::clamp(brightness, 0, 100);
    gamma = std::clamp(gamma, 20, 400);
    saturation = std::clamp(saturation, 0, 200);
    contrast = std::clamp(contrast, 0, 200);
    blackStrength = std::clamp(blackStrength, 0, 100);
    attack = std::clamp(attack, 1, 3000);
    release = std::clamp(release, 1, 3000);
    fps = std::clamp(fps, 28, 30);
}

namespace {
BOOL CALLBACK appendMonitor(HMONITOR handle, HDC, LPRECT, LPARAM data) {
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    if (GetMonitorInfoW(handle, &info)) {
        reinterpret_cast<std::vector<Monitor>*>(data)->push_back(
            {info.szDevice, info.rcMonitor, (info.dwFlags & MONITORINFOF_PRIMARY) != 0});
    }
    return TRUE;
}
}

std::vector<Monitor> monitors() {
    std::vector<Monitor> result;
    EnumDisplayMonitors(nullptr, nullptr, appendMonitor, reinterpret_cast<LPARAM>(&result));
    return result;
}

namespace {
struct SettingKey {
    const char* name;
    int Settings::*field;
};

constexpr SettingKey keys[]{
    {"grid", &Settings::grid}, {"left", &Settings::left}, {"top", &Settings::top},
    {"right", &Settings::right}, {"bottom", &Settings::bottom},
    {"brightness", &Settings::brightness}, {"gamma", &Settings::gamma},
    {"saturation", &Settings::saturation}, {"contrast", &Settings::contrast},
    {"blackStrength", &Settings::blackStrength},
    {"attack", &Settings::attack}, {"release", &Settings::release}, {"fps", &Settings::fps},
};

std::filesystem::path settingsPath() {
    std::wstring path(32768, L'\0');
    const DWORD count = GetModuleFileNameW(nullptr, path.data(), DWORD(path.size()));
    if (!count || count >= path.size()) return {};
    path.resize(count);
    return std::filesystem::path(path).parent_path() / L"settings.json";
}

// The settings format is a flat object with display-name strings and integer values.
class SettingsJson {
    std::string_view text_;
    void space() {
        const auto first = text_.find_first_not_of(" \r\n\t");
        text_.remove_prefix(first == text_.npos ? text_.size() : first);
    }
    bool take(char c) {
        space();
        if (text_.empty() || text_.front() != c) return false;
        text_.remove_prefix(1);
        return true;
    }
    bool string(std::string& value) {
        if (!take('"')) return false;
        while (!text_.empty()) {
            char c = text_.front();
            text_.remove_prefix(1);
            if (c == '"') return true;
            if (c == '\\') {
                if (text_.empty()) return false;
                c = text_.front();
                text_.remove_prefix(1);
                if (c != '\\' && c != '"' && c != '/') return false;
            }
            if (static_cast<unsigned char>(c) < 32) return false;
            value += c;
        }
        return false;
    }
    bool field(Settings& s) {
        std::string key;
        if (!string(key) || !take(':')) return false;
        space();
        if (text_.empty()) return false;
        if (text_.front() == '"') {
            std::string value;
            if (!string(value)) return false;
            if (key == "monitor") {
                if (value.empty()) { s.monitor[0] = 0; return true; }
                const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                    int(value.size()), s.monitor, int(std::size(s.monitor) - 1));
                if (!count) return false;
                s.monitor[count] = 0;
            }
            return true;
        }
        int value = 0;
        const auto parsed = std::from_chars(text_.data(), text_.data() + text_.size(), value);
        if (parsed.ec != std::errc{}) return false;
        text_.remove_prefix(parsed.ptr - text_.data());
        for (const auto& setting : keys) {
            if (key == setting.name) s.*setting.field = value;
        }
        return key != "monitor";
    }
public:
    explicit SettingsJson(std::string_view text) : text_(text) {
        if (text_.starts_with("\xEF\xBB\xBF")) text_.remove_prefix(3);
    }
    bool read(Settings& s) {
        if (!take('{')) return false;
        if (!take('}')) {
            do {
                if (!field(s)) return false;
            } while (take(','));
            if (!take('}')) return false;
        }
        space();
        return text_.empty();
    }
};
}

Settings loadSettings() {
    const auto path = settingsPath();
    if (path.empty()) return {};
    std::ifstream file(path, std::ios::binary);
    if (!file) return {};
    char buffer[8192];
    file.read(buffer, sizeof buffer);
    if (file.gcount() == sizeof buffer) return {};
    Settings settings;
    if (!SettingsJson(std::string_view(buffer, size_t(file.gcount()))).read(settings)) return {};
    settings.normalize();
    return settings;
}

bool saveSettings(const Settings& s, DWORD& error) {
    const auto path = settingsPath();
    if (path.empty()) { error = ERROR_BAD_PATHNAME; return false; }
    char monitor[128];
    const int count = WideCharToMultiByte(CP_UTF8, 0, s.monitor, -1, monitor, sizeof monitor, nullptr, nullptr);
    if (!count) { error = GetLastError(); return false; }
    std::string json = "{\r\n  \"monitor\": \"";
    for (int i = 0; i < count - 1; ++i) {
        if (monitor[i] == '\\' || monitor[i] == '"') json += '\\';
        json += monitor[i];
    }
    json += '"';
    for (const auto& setting : keys) {
        json += ",\r\n  \"" + std::string(setting.name) + "\": " + std::to_string(s.*setting.field);
    }
    json += "\r\n}\r\n";

    auto temp = path;
    temp += L".tmp";
    HANDLE file = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) { error = GetLastError(); return false; }
    DWORD written = 0;
    bool ok = WriteFile(file, json.data(), DWORD(json.size()), &written, nullptr) != FALSE;
    if (!ok) error = GetLastError();
    if (ok && written != json.size()) { ok = false; error = ERROR_WRITE_FAULT; }
    CloseHandle(file);
    if (ok && MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
    if (ok) error = GetLastError();
    DeleteFileW(temp.c_str());
    return false;
}
