#pragma once
#include "frames.hpp"
#include "win_handles.hpp"
#include <vector>

class Keyboard {
    WinHandle handle_;
    std::vector<std::uint8_t> report_;
public:
    bool connected() const { return bool(handle_); }
    DWORD connect();
    DWORD send(const LedFrame& frame);
};

class FrameTimer {
    WinHandle handle_;
    Clock::time_point deadline_{};
    int fps_ = 0;
    unsigned tick_ = 0;
    void advance();
public:
    FrameTimer();
    bool highResolution = false;
    enum class Result { Tick, Stop, Error };
    Result wait(int fps, HANDLE stop, std::uint64_t& skipped);
};
