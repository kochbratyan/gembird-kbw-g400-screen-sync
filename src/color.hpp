#pragma once
#include "frames.hpp"
#include "settings.hpp"

class ColorFilter {
    ZoneFrame smooth_;
    float visibility_ = 0;
public:
    void update(const ZoneFrame& source, const Settings& settings, bool visible, float dt,
                ZoneFrame& preview, LedFrame& leds);
    bool dark() const { return visibility_ == 0; }
};
