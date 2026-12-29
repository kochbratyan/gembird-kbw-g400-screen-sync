#pragma once
#include <windows.h>
#include <algorithm>
#include <string>
#include <vector>

struct Monitor {
    std::wstring id;
    RECT rect;
    bool primary;
};

struct Settings {
    wchar_t monitor[32]{}; // empty selects the primary display
    int grid = 0;
    int left = 0, top = 0, right = 100, bottom = 100;
    int brightness = 80, gamma = 100, saturation = 100, contrast = 100;
    int blackStrength = 25;
    int attack = 65, release = 180, fps = 30;
    unsigned captureRevision = 1;
    int columns() const { return grid == 0 ? 21 : grid == 1 ? 18 : 16; }
    int rows() const { return grid == 0 ? 6 : grid == 1 ? 7 : 8; }
    void normalize();
};

std::vector<Monitor> monitors();
Settings loadSettings();
bool saveSettings(const Settings& settings, DWORD& error);
