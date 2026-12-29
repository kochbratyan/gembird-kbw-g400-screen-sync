#include "pipeline.hpp"
#include "ui.hpp"
#include <cstdio>
#include <cwchar>
#include <shellapi.h>

namespace {
std::atomic<bool> exiting{false};
BOOL WINAPI onConsole(DWORD event) {
    if (event != CTRL_C_EVENT && event != CTRL_BREAK_EVENT) return FALSE;
    exiting.store(true);
    return TRUE;
}
}

int runDiagnostics() {
    if (!AttachConsole(ATTACH_PARENT_PROCESS)) AllocConsole();
    std::freopen("CONOUT$", "w", stdout);
    std::freopen("CONOUT$", "w", stderr);
    SetConsoleCtrlHandler(onConsole, TRUE);
    try {
        Pipeline pipeline(loadSettings());
        auto previous = pipeline.metrics();
        auto last = Clock::now();
        while (!exiting.load()) {
            Sleep(100);
            const auto now = Clock::now();
            const auto dt = std::chrono::duration<double>(now - last).count();
            if (dt < 1) continue;
            const auto sample = pipeline.metrics();
            std::printf("Capture %.1f fps (%d) | HID %.1f fps (error %lu) | GPU %.2f ms | Color %.2f ms | HID-write %.2f ms | drops %llu | missed %llu\n",
                (sample.captured - previous.captured) / dt, int(sample.capture),
                (sample.sent - previous.sent) / dt, sample.hidError, sample.gpuMs, sample.colorMs, sample.hidMs,
                static_cast<unsigned long long>(sample.dropped), static_cast<unsigned long long>(sample.missed));
            last = now;
            previous = sample;
        }
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    if (!SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_SYSTEM_AWARE)) SetProcessDPIAware();
    int count = 0;
    auto args = CommandLineToArgvW(GetCommandLineW(), &count);
    const bool diagnostics = args && count > 1 && std::wcscmp(args[1], L"--diagnostics") == 0;
    if (args) LocalFree(args);
    return diagnostics ? runDiagnostics() : runUi(instance);
}
