#pragma once
#include "frames.hpp"
#include <algorithm>

struct SampleRect { float left, top, right, bottom; };

// Slot numbers are from pomosh/kbw_core.cpp (led_for_key). The keycap
// dimensions use typical 15u-wide ANSI 60% geometry; pomosh has no dimensions.
inline constexpr auto KeyAreas = [] {
    std::array<SampleRect, LedCount> areas{};
    const auto set = [&](int slot, float x, int row, float width) {
        areas[slot] = {x / 15, row / 5.f, (x + width) / 15, (row + 1) / 5.f};
    };

    // Keep an edge-clamped footprint for slots that the supplied map doesn't identify.
    for (int slot = 0; slot < LedCount; ++slot) {
        const float x = 14.f * std::min(slot / 6, 13) / 13;
        set(slot, x, std::clamp(slot % 6 - 1, 0, 4), 1);
    }

    for (int key = 0; key < 13; ++key) set(1 + 6 * key, float(key), 0, 1);
    set(79, 13, 0, 2); // Backspace

    set(2, 0, 1, 1.5f); // Tab
    for (int key = 0; key < 12; ++key) set(8 + 6 * key, 1.5f + key, 1, 1);
    set(80, 13.5f, 1, 1.5f); // Backslash

    set(3, 0, 2, 1.75f); // Caps Lock
    for (int key = 0; key < 11; ++key) set(9 + 6 * key, 1.75f + key, 2, 1);
    set(81, 12.75f, 2, 2.25f); // Enter

    set(4, 0, 3, 2.25f); // Left Shift
    for (int key = 0; key < 10; ++key) set(10 + 6 * key, 2.25f + key, 3, 1);
    set(82, 12.25f, 3, 2.75f); // Right Shift

    set(5, 0, 4, 1.25f);
    set(11, 1.25f, 4, 1.25f);
    set(17, 2.5f, 4, 1.25f);
    // Sample the centered 11 mm light window, using the standard 19.05 mm key pitch.
    constexpr float spaceCenter = 3.75f + 6.25f / 2;
    constexpr float spaceWindow = 11.f / 19.05f;
    set(35, spaceCenter - spaceWindow / 2, 4, spaceWindow);
    set(53, 10, 4, 1.25f); // Right Alt / Left
    set(59, 12.5f, 4, 1.25f); // Menu / Down
    set(65, 13.75f, 4, 1.25f); // Right Ctrl / Right
    return areas;
}();
