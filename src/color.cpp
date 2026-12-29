#include "color.hpp"
#include "key_layout.hpp"
#include <cmath>

namespace {
Rgb mix(Rgb a, Rgb b, float t) {
    return {std::lerp(a.r, b.r, t), std::lerp(a.g, b.g, t), std::lerp(a.b, b.b, t)};
}

float peak(Rgb color) {
    return std::max({color.r, color.g, color.b});
}

float shadowFade(float value, float black, float full) {
    const float t = std::clamp((value - black) / (full - black), 0.f, 1.f);
    return t * t * (3 - 2 * t);
}

Rgb sampleArea(const ZoneFrame& frame, SampleRect area, float visibility) {
    if (!frame.width || !frame.height || visibility == 0) return {};
    const float left = area.left * frame.width, right = area.right * frame.width;
    const float top = area.top * frame.height, bottom = area.bottom * frame.height;
    const int endX = std::min(frame.width, int(std::ceil(right)));
    const int endY = std::min(frame.height, int(std::ceil(bottom)));
    Rgb sum;
    // Weight each fine zone by the portion inside the keycap or preview cell.
    for (int y = int(top); y < endY; ++y) {
        const float vertical = std::min(bottom, float(y + 1)) - std::max(top, float(y));
        for (int x = int(left); x < endX; ++x) {
            const float weight = vertical * (std::min(right, float(x + 1)) - std::max(left, float(x)));
            const auto& color = frame.colors[y * frame.width + x];
            sum.r += color.r * weight;
            sum.g += color.g * weight;
            sum.b += color.b * weight;
        }
    }
    const float scale = visibility / ((right - left) * (bottom - top));
    return {sum.r * scale, sum.g * scale, sum.b * scale};
}

Rgb correct(Rgb c, const Settings& s) {
    // Apply the shadow cutoff in captured RGB, before gamma or contrast can lift it.
    // Use the strongest channel so saturated colours are not mistaken for gray blacks.
    const float intensity = peak(c);
    if (intensity == 0) return {};
    const float strength = s.blackStrength / (100.f * 255);
    const float shadow = s.blackStrength == 0 ? 1.f :
        shadowFade(intensity, 48 * strength, 128 * strength);
    if (shadow == 0) return {};
    const float gray = .2126f * c.r + .7152f * c.g + .0722f * c.b;
    c = mix({gray, gray, gray}, c, s.saturation / 100.f);
    const float gain = shadow * s.brightness / 100.f;
    const auto channel = [&s, gain](float value) {
        const float adjusted = std::clamp((value - .5f) * s.contrast / 100.f + .5f, 0.f, 1.f);
        return (s.gamma == 100 ? adjusted : std::pow(adjusted, 100.f / s.gamma)) * gain;
    };
    return {channel(c.r), channel(c.g), channel(c.b)};
}

}

void ColorFilter::update(const ZoneFrame& source, const Settings& s, bool visible, float dt,
                         ZoneFrame& preview, LedFrame& leds) {
    if (visible && (smooth_.revision != source.revision || smooth_.width != source.width ||
                   smooth_.height != source.height)) {
        smooth_ = {};
        smooth_.width = source.width;
        smooth_.height = source.height;
        smooth_.revision = source.revision;
    }
    const float attack = -std::expm1(-dt * 1000 / s.attack);
    const float release = -std::expm1(-dt * 1000 / s.release);
    if (visible) {
        const auto step = [=](float from, float to) { return std::lerp(from, to, to > from ? attack : release); };
        for (int i = 0; i < source.width * source.height; ++i) {
            const auto target = correct(source.colors[i], s);
            auto& p = smooth_.colors[i];
            p = {step(p.r, target.r), step(p.g, target.g), step(p.b, target.b)};
        }
    }
    visibility_ = std::lerp(visibility_, visible ? 1.f : 0.f, -std::expm1(-dt / .085f));
    if (!visible && visibility_ < .003f) visibility_ = 0;

    preview.width = s.columns();
    preview.height = s.rows();
    for (int y = 0; y < preview.height; ++y) {
        for (int x = 0; x < preview.width; ++x) {
            const float w = float(preview.width), h = float(preview.height);
            preview.colors[y * preview.width + x] = sampleArea(smooth_,
                {x / w, y / h, (x + 1) / w, (y + 1) / h}, visibility_);
        }
    }
    for (int i = 0; i < LedCount; ++i) {
        const auto c = sampleArea(smooth_, KeyAreas[i], visibility_);
        leds[i * 3] = std::uint8_t(std::lround(c.r * 255));
        leds[i * 3 + 1] = std::uint8_t(std::lround(c.g * 255));
        leds[i * 3 + 2] = std::uint8_t(std::lround(c.b * 255));
    }
}
