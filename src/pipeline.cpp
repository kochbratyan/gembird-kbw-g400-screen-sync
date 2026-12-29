#include "pipeline.hpp"
#include "color.hpp"
#include "hid.hpp"
#include <stdexcept>

using namespace std::chrono_literals;

namespace {
unsigned micros(Clock::duration elapsed) {
    return unsigned(std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count());
}
}

Pipeline::Pipeline(Settings settings) {
    if (!stop_ || !gpuWake_ || !gpuAck_) throw std::runtime_error("Unable to create pipeline events");
    try {
        gpuThread_ = std::thread(&Pipeline::gpuLoop, this);
        captureThread_ = std::thread(&Pipeline::captureLoop, this, settings);
        colorThread_ = std::thread(&Pipeline::colorLoop, this, settings);
        hidThread_ = std::thread(&Pipeline::hidLoop, this, settings);
    } catch (...) {
        shutdown();
        throw;
    }
}

Pipeline::~Pipeline() { shutdown(); }

void Pipeline::shutdown() {
    if (!gpuThread_.joinable()) return;
    setMode(RunMode::Stopped);
    const auto end = Clock::now() + 700ms;
    while (hidThread_.joinable() && !hidBlack_.load() && Clock::now() < end) Sleep(10);
    SetEvent(stop_.get());
    if (const DWORD id = hidThreadId_.load()) {
        WinHandle thread(OpenThread(THREAD_TERMINATE, FALSE, id));
        if (thread) CancelSynchronousIo(thread.get());
    }
    if (captureThread_.joinable()) captureThread_.join();
    gpuDone_.store(true);
    SetEvent(gpuWake_.get());
    gpuThread_.join();
    if (colorThread_.joinable()) colorThread_.join();
    if (hidThread_.joinable()) hidThread_.join();
}

void Pipeline::apply(const Settings& s) {
    captureSettings_.publish(s);
    colorSettings_.publish(s);
    hidSettings_.publish(s);
}

Metrics Pipeline::metrics() const {
    return {captured_.load(), sent_.load(), dropped_.load(), missed_.load(), gpuUs_.load() / 1000.,
        colorUs_.load() / 1000., hidUs_.load() / 1000., hidError_.load(), captureMode_.load(),
        highResolution_.load()};
}

bool Pipeline::gpuCommand(GpuCommand command, DesktopCapture* desktop) {
    desktop_ = desktop;
    command_.store(command, std::memory_order_release);
    SetEvent(gpuWake_.get());
    WaitForSingleObject(gpuAck_.get(), INFINITE);
    return jobOk_.load(std::memory_order_acquire);
}

bool Pipeline::publishDesktop(DesktopCapture& desktop, ID3D11Texture2D* texture, const Settings& settings,
                              Clock::time_point captured, unsigned epoch) {
    if (FAILED(desktop.device->GetDeviceRemovedReason())) return false;
    for (int i = 0; i < int(surfaces_.size()); ++i) {
        auto& slot = surfaces_[i];
        if (!slot.free.load(std::memory_order_acquire)) continue;
        slot.free.store(false, std::memory_order_relaxed);
        if (!slot.texture.writer) {
            D3D11_TEXTURE2D_DESC desc{};
            texture->GetDesc(&desc);
            if (!slot.texture.open(desktop, desc)) return false;
        }
        const HRESULT acquired = slot.texture.writeKey->AcquireSync(0, 0);
        if (acquired == WAIT_TIMEOUT) {
            slot.free.store(true, std::memory_order_release);
            continue;
        }
        if (acquired != S_OK) return false;
        desktop.context->CopyResource(slot.texture.writer.get(), texture);
        desktop.context->Flush();
        if (FAILED(slot.texture.writeKey->ReleaseSync(0))) return false;
        slot.settings = settings;
        slot.captured = captured;
        slot.epoch = epoch;
        const int superseded = latestSurface_.exchange(i, std::memory_order_acq_rel);
        if (superseded >= 0) {
            surfaces_[superseded].free.store(true, std::memory_order_release);
            dropped_.fetch_add(1, std::memory_order_relaxed);
        }
        SetEvent(gpuWake_.get());
        return true;
    }
    dropped_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void Pipeline::captureLoop(Settings s) {
    unsigned generation = 0;
    while (WaitForSingleObject(stop_.get(), 0) == WAIT_TIMEOUT) {
        captureSettings_.take(s);
        if (mode() != RunMode::Running || !displayOn_.load()) {
            captureMode_.store(CaptureMode::Idle);
            WaitForSingleObject(stop_.get(), 25);
            continue;
        }
        const auto available = monitors();
        auto selected = std::find_if(available.begin(), available.end(), [&](const Monitor& m) {
            return s.monitor[0] ? m.id == s.monitor : m.primary;
        });
        if (selected == available.end()) {
            captureMode_.store(CaptureMode::Unavailable);
            WaitForSingleObject(stop_.get(), 400);
            continue;
        }
        epoch_.store(++generation);
        const auto revision = s.captureRevision;
        const auto active = [&] {
            captureSettings_.take(s);
            return s.captureRevision == revision && mode() == RunMode::Running && displayOn_.load() &&
                   WaitForSingleObject(stop_.get(), 0) == WAIT_TIMEOUT;
        };
        DesktopCapture desktop;
        if (desktop.open(*selected) && gpuCommand(GpuCommand::Open, &desktop)) {
            captureMode_.store(CaptureMode::Dxgi);
            FrameTimer pace;
            std::uint64_t unused = 0;
            bool first = true;
            bool gpuOk = true;
            while (active() && !gpuFailed_.load()) {
                DXGI_OUTDUPL_FRAME_INFO info{};
                ComPtr<IDXGIResource> resource;
                const auto result = desktop.duplication->AcquireNextFrame(20, &info, resource.put());
                if (result == DXGI_ERROR_WAIT_TIMEOUT) continue;
                if (FAILED(result)) break;
                const bool changed = first || info.LastPresentTime.QuadPart != 0;
                if (changed) {
                    captured_.fetch_add(1, std::memory_order_relaxed);
                    ComPtr<ID3D11Texture2D> texture;
                    gpuOk = SUCCEEDED(resource->QueryInterface(IID_ID3D11Texture2D, reinterpret_cast<void**>(texture.put()))) &&
                        publishDesktop(desktop, texture.get(), s, Clock::now(), generation);
                    first = false;
                }
                if (info.AccumulatedFrames > 1) dropped_.fetch_add(info.AccumulatedFrames - 1, std::memory_order_relaxed);
                resource.reset();
                const auto released = desktop.duplication->ReleaseFrame();
                if (!gpuOk || FAILED(released)) break;
                // Let DXGI accumulate high-refresh updates so the final update
                // of a burst is still acquired, even if the desktop goes static.
                if (changed && pace.wait(60, stop_.get(), unused) == FrameTimer::Result::Stop) break;
            }
            epoch_.store(++generation);
            gpuCommand(GpuCommand::Reset);
            if (gpuOk && !gpuFailed_.load()) {
                if (active()) {
                    captureMode_.store(CaptureMode::Unavailable);
                    WaitForSingleObject(stop_.get(), 100);
                }
                continue;
            }
        } else {
            gpuCommand(GpuCommand::Reset);
        }
        desktop = DesktopCapture{};
        // GDI is a bounded fallback. Re-open DXGI periodically and re-enumerate displays.
        GdiCapture gdi;
        FrameTimer timer;
        std::uint64_t unused = 0;
        const auto retry = Clock::now() + 2s;
        while (active() && Clock::now() < retry) {
            ZoneFrame frame;
            frame.epoch = generation;
            if (gdi.grab(*selected, s, frame)) {
                captureMode_.store(CaptureMode::Gdi);
                captured_.fetch_add(1, std::memory_order_relaxed);
                if (gdiZones_.publish(frame)) dropped_.fetch_add(1, std::memory_order_relaxed);
            } else {
                captureMode_.store(CaptureMode::Unavailable);
                epoch_.store(++generation);
                break;
            }
            if (timer.wait(30, stop_.get(), unused) != FrameTimer::Result::Tick) break;
        }
        if (captureMode_.load() == CaptureMode::Unavailable) WaitForSingleObject(stop_.get(), 250);
    }
}

void Pipeline::gpuLoop() {
    GpuReduce reducer;
    DXGI_MODE_ROTATION rotation = DXGI_MODE_ROTATION_IDENTITY;
    while (!gpuDone_.load()) {
        WaitForSingleObject(gpuWake_.get(), reducer.pending() || latestSurface_.load() >= 0 ? 2 : INFINITE);
        unsigned discarded = 0;
        double gpuMs = 0;
        ZoneFrame frame;
        if (reducer.collect(frame, gpuMs, discarded)) {
            gpuUs_.store(unsigned(gpuMs * 1000));
            if (gpuZones_.publish(frame)) ++discarded;
        }
        const auto cmd = command_.exchange(GpuCommand::None, std::memory_order_acq_rel);
        if (cmd != GpuCommand::None) {
            bool ok = true;
            switch (cmd) {
                case GpuCommand::Open:
                    gpuFailed_.store(false);
                    rotation = desktop_->rotation;
                    ok = reducer.open(desktop_->reduceDevice.get(), desktop_->reduceContext.get());
                    break;
                case GpuCommand::Reset:
                    reducer = GpuReduce{};
                    if (latestSurface_.exchange(-1, std::memory_order_acq_rel) >= 0) ++discarded;
                    for (auto& slot : surfaces_) {
                        slot.texture = SharedDesktop{};
                        slot.free.store(true, std::memory_order_release);
                    }
                    break;
                case GpuCommand::None: break;
            }
            jobOk_.store(ok, std::memory_order_release);
            SetEvent(gpuAck_.get());
        }
        if (cmd == GpuCommand::None && reducer.canSubmit()) {
            const int index = latestSurface_.exchange(-1, std::memory_order_acq_rel);
            if (index >= 0) {
                auto& slot = surfaces_[index];
                const HRESULT acquired = slot.texture.readKey->AcquireSync(0, 0);
                bool recycle = true;
                if (acquired == S_OK) {
                    D3D11_TEXTURE2D_DESC desc{};
                    slot.texture.reader->GetDesc(&desc);
                    const auto status = reducer.submit(slot.texture.view.get(), desc.Width, desc.Height, rotation,
                        slot.settings, slot.captured, slot.epoch);
                    if (FAILED(slot.texture.readKey->ReleaseSync(0)) || status == GpuReduce::Submit::Error) gpuFailed_.store(true);
                    if (status != GpuReduce::Submit::Accepted) ++discarded;
                } else if (acquired == WAIT_TIMEOUT) {
                    int empty = -1;
                    recycle = !latestSurface_.compare_exchange_strong(empty, index, std::memory_order_acq_rel);
                    if (recycle) ++discarded;
                } else {
                    gpuFailed_.store(true);
                    ++discarded;
                }
                if (recycle) slot.free.store(true, std::memory_order_release);
            }
        }
        if (discarded) dropped_.fetch_add(discarded, std::memory_order_relaxed);
    }
}

void Pipeline::colorLoop(Settings s) {
    ColorFilter filter;
    FrameTimer timer;
    std::uint64_t unused = 0;
    ZoneFrame latest, frame, preview;
    LedFrame leds{};
    auto previous = Clock::now();
    while (timer.wait(100, stop_.get(), unused) == FrameTimer::Result::Tick) {
        const auto now = Clock::now();
        const auto dt = std::chrono::duration<float>(now - previous).count();
        previous = now;
        colorSettings_.take(s);
        const auto accept = [&] {
            if (frame.epoch > latest.epoch || (frame.epoch == latest.epoch && frame.captured > latest.captured)) latest = frame;
        };
        if (gpuZones_.take(frame)) accept();
        if (gdiZones_.take(frame)) accept();
        const bool visible = mode() == RunMode::Running && displayOn_.load() && latest.width &&
            latest.revision == s.captureRevision && latest.epoch == epoch_.load();
        filter.update(latest, s, visible, dt, preview, leds);
        preview_.publish(preview);
        leds_.publish(leds);
        colorUs_.store(micros(Clock::now() - now));
    }
}

void Pipeline::hidLoop(Settings s) {
    hidThreadId_.store(GetCurrentThreadId());
    Keyboard keyboard;
    FrameTimer timer;
    highResolution_.store(timer.highResolution);
    Clock::time_point retry{};
    LedFrame frame{};
    for (;;) {
        hidSettings_.take(s);
        std::uint64_t skipped = 0;
        if (timer.wait(s.fps, stop_.get(), skipped) != FrameTimer::Result::Tick) break;
        if (skipped) missed_.fetch_add(skipped, std::memory_order_relaxed);
        leds_.take(frame);
        const bool black = std::all_of(frame.begin(), frame.end(), [](auto value) { return value == 0; });
        const auto now = Clock::now();
        if (!keyboard.connected() && now >= retry) {
            hidError_.store(keyboard.connect());
            if (keyboard.connected()) hidBlack_.store(false);
            retry = Clock::now() + 750ms;
            // SetupAPI can run past a tick; resume on the next deadline.
            continue;
        }
        if (!keyboard.connected()) { hidBlack_.store(true); continue; }
        if (WaitForSingleObject(stop_.get(), 0) != WAIT_TIMEOUT) break;
        if (black && mode() != RunMode::Running && hidBlack_.load()) continue;
        const auto error = keyboard.send(frame);
        hidUs_.store(micros(Clock::now() - now));
        hidError_.store(error);
        hidBlack_.store(error != ERROR_SUCCESS || black);
        if (error == ERROR_SUCCESS) sent_.fetch_add(1, std::memory_order_relaxed);
    }
    hidThreadId_.store(0);
}
