#pragma once
#include "capture.hpp"
#include "gpu_reduce.hpp"
#include <thread>

enum class RunMode { Running, Paused, Stopped };
enum class CaptureMode { Idle, Dxgi, Gdi, Unavailable };

struct Metrics {
    std::uint64_t captured = 0, sent = 0, dropped = 0, missed = 0;
    double gpuMs = 0, colorMs = 0, hidMs = 0;
    DWORD hidError = ERROR_DEVICE_NOT_CONNECTED;
    CaptureMode capture = CaptureMode::Idle;
    bool highResolution = false;
};

class Pipeline {
    WinHandle stop_{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    WinHandle gpuWake_{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    WinHandle gpuAck_{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    std::thread captureThread_, gpuThread_, colorThread_, hidThread_;
    std::atomic<RunMode> mode_{RunMode::Running};
    std::atomic<bool> displayOn_{true}, hidBlack_{false}, gpuDone_{false};
    std::atomic<unsigned> epoch_{0};
    Latest<Settings> captureSettings_, colorSettings_, hidSettings_;
    Latest<ZoneFrame> gpuZones_, gdiZones_, preview_;
    Latest<LedFrame> leds_;
    std::atomic<std::uint64_t> captured_{0}, sent_{0}, dropped_{0}, missed_{0};
    std::atomic<unsigned> gpuUs_{0}, colorUs_{0}, hidUs_{0};
    std::atomic<DWORD> hidError_{ERROR_DEVICE_NOT_CONNECTED};
    std::atomic<DWORD> hidThreadId_{0};
    std::atomic<CaptureMode> captureMode_{CaptureMode::Idle};
    std::atomic<bool> highResolution_{false};

    enum class GpuCommand { None, Open, Reset };
    std::atomic<GpuCommand> command_{GpuCommand::None};
    DesktopCapture* desktop_ = nullptr;
    struct Surface {
        SharedDesktop texture;
        std::atomic<bool> free{true};
        Settings settings;
        Clock::time_point captured;
        unsigned epoch = 0;
    };
    std::array<Surface, 3> surfaces_;
    std::atomic<int> latestSurface_{-1};
    std::atomic<bool> jobOk_{false}, gpuFailed_{false};
    bool gpuCommand(GpuCommand command, DesktopCapture* desktop = nullptr);
    bool publishDesktop(DesktopCapture& desktop, ID3D11Texture2D* texture, const Settings& settings,
                        Clock::time_point captured, unsigned epoch);
    void captureLoop(Settings settings);
    void gpuLoop();
    void colorLoop(Settings settings);
    void hidLoop(Settings settings);
public:
    explicit Pipeline(Settings settings);
    ~Pipeline();
    void apply(const Settings& settings);
    void setMode(RunMode mode) { mode_.store(mode); }
    RunMode mode() const { return mode_.load(); }
    void displayOn(bool on) { displayOn_.store(on); }
    bool takePreview(ZoneFrame& frame) { return preview_.take(frame); }
    Metrics metrics() const;
    void shutdown();
};
