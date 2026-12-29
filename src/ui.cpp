#include "ui.hpp"
#include "pipeline.hpp"
#include <shellapi.h>
#include <dbt.h>
#include <cwchar>
#include <limits>
#include <stdexcept>

namespace {
constexpr UINT TrayMessage = WM_APP + 1;
constexpr UINT_PTR PreviewTimer = 1;
constexpr wchar_t AppName[] = L"Ambient Sync";
constexpr wchar_t MainClass[] = L"AmbientSync.Main";
constexpr wchar_t PreviewClass[] = L"AmbientSync.Preview";
constexpr GUID DisplayPower{0x6fe69556, 0x704a, 0x47a0, {0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47}};
enum : UINT { Start = 100, Pause, Stop, ShowSettings, Exit, Apply, Close, MonitorBox, GridBox, FirstEdit };

struct Field {
    const wchar_t* label;
    int Settings::*value;
};
constexpr Field Fields[]{
    {L"Crop left (%)", &Settings::left}, {L"Crop top (%)", &Settings::top},
    {L"Crop right (%)", &Settings::right}, {L"Crop bottom (%)", &Settings::bottom},
    {L"Brightness (%)", &Settings::brightness}, {L"Gamma (100 = 1.0)", &Settings::gamma},
    {L"Saturation (%)", &Settings::saturation}, {L"Contrast (%)", &Settings::contrast},
    {L"Attack (ms)", &Settings::attack}, {L"Release (ms)", &Settings::release},
    {L"HID FPS (28–30)", &Settings::fps},
    {L"Black strength (%)", &Settings::blackStrength},
};

const wchar_t* captureName(CaptureMode mode) {
    switch (mode) {
        case CaptureMode::Dxgi: return L"DXGI";
        case CaptureMode::Gdi: return L"GDI fallback";
        case CaptureMode::Unavailable: return L"Unavailable";
        default: return L"Idle";
    }
}

class App {
    HINSTANCE instance_;
    Settings settings_ = loadSettings();
    Pipeline pipeline_{settings_};
    HWND window_ = nullptr, monitor_ = nullptr, grid_ = nullptr, preview_ = nullptr, status_ = nullptr;
    std::array<HWND, std::size(Fields)> edits_{};
    std::vector<Monitor> monitors_;
    ZoneFrame frame_;
    NOTIFYICONDATAW icon_{};
    UINT taskbarCreated_ = RegisterWindowMessageW(L"TaskbarCreated");
    HPOWERNOTIFY powerNotification_ = nullptr;
    Metrics previous_{};
    Clock::time_point sampled_{};
    double captureFps_ = 0, sendFps_ = 0;
    int dpi_ = 96;

    int px(int size) const { return MulDiv(size, dpi_, 96); }

    HWND control(const wchar_t* type, const wchar_t* name, DWORD style, UINT id,
                 int x, int y, int width, int height, DWORD ex = 0) const {
        auto hwnd = CreateWindowExW(ex, type, name, WS_CHILD | WS_VISIBLE | style, px(x), px(y),
            px(width), px(height), window_, reinterpret_cast<HMENU>(UINT_PTR(id)), instance_, nullptr);
        SendMessageW(hwnd, WM_SETFONT, WPARAM(GetStockObject(DEFAULT_GUI_FONT)), FALSE);
        return hwnd;
    }

    void refreshMonitors() {
        wchar_t wanted[32]{};
        const auto old = SendMessageW(monitor_, CB_GETCURSEL, 0, 0);
        if (old > 0 && size_t(old) <= monitors_.size()) {
            lstrcpynW(wanted, monitors_[old - 1].id.c_str(), int(std::size(wanted)));
        } else if (old == CB_ERR) {
            lstrcpynW(wanted, settings_.monitor, int(std::size(wanted)));
        }
        monitors_ = monitors();
        if (wanted[0] && std::none_of(monitors_.begin(), monitors_.end(), [&](const Monitor& m) { return m.id == wanted; })) {
            monitors_.push_back({wanted, {}, false});
        }
        SendMessageW(monitor_, CB_RESETCONTENT, 0, 0);
        SendMessageW(monitor_, CB_ADDSTRING, 0, LPARAM(L"Primary (automatic)"));
        size_t selected = 0;
        for (size_t i = 0; i < monitors_.size(); ++i) {
            const auto& m = monitors_[i];
            const auto width = m.rect.right - m.rect.left;
            const auto height = m.rect.bottom - m.rect.top;
            const auto label = m.id + (width ? L"   " + std::to_wstring(width) + L"×" + std::to_wstring(height) : L"   (disconnected)");
            SendMessageW(monitor_, CB_ADDSTRING, 0, LPARAM(label.c_str()));
            if (m.id == wanted) selected = i + 1;
        }
        SendMessageW(monitor_, CB_SETCURSEL, selected, 0);
    }

    void showValues() {
        SendMessageW(monitor_, CB_SETCURSEL, -1, 0);
        refreshMonitors();
        SendMessageW(grid_, CB_SETCURSEL, settings_.grid, 0);
        for (size_t i = 0; i < edits_.size(); ++i) {
            SetWindowTextW(edits_[i], std::to_wstring(settings_.*Fields[i].value).c_str());
        }
    }

    void applySettings() {
        Settings next = settings_;
        const auto selected = SendMessageW(monitor_, CB_GETCURSEL, 0, 0);
        next.monitor[0] = 0;
        if (selected > 0 && size_t(selected) <= monitors_.size()) {
            lstrcpynW(next.monitor, monitors_[selected - 1].id.c_str(), int(std::size(next.monitor)));
        }
        next.grid = int(SendMessageW(grid_, CB_GETCURSEL, 0, 0));
        for (size_t i = 0; i < edits_.size(); ++i) {
            BOOL valid = FALSE;
            const auto value = GetDlgItemInt(window_, FirstEdit + UINT(i), &valid, FALSE);
            if (!valid || value > UINT(std::numeric_limits<int>::max())) {
                const std::wstring message = std::wstring(L"Enter a non-negative integer for ") + Fields[i].label + L".";
                MessageBoxW(window_, message.c_str(), AppName, MB_OK | MB_ICONWARNING);
                SetFocus(edits_[i]);
                return;
            }
            next.*Fields[i].value = int(value);
        }
        next.normalize();
        if (next.left != settings_.left || next.top != settings_.top ||
            next.right != settings_.right || next.bottom != settings_.bottom ||
            std::wcscmp(settings_.monitor, next.monitor) != 0) ++next.captureRevision;
        DWORD error = 0;
        if (!saveSettings(next, error)) {
            const auto text = L"Could not save settings.json (Windows error " + std::to_wstring(error) + L").";
            MessageBoxW(window_, text.c_str(), AppName, MB_OK | MB_ICONERROR);
            return;
        }
        settings_ = next;
        pipeline_.apply(settings_);
        showValues();
    }

    void addIcon() {
        icon_.cbSize = sizeof(icon_);
        icon_.hWnd = window_;
        icon_.uID = 1;
        icon_.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        icon_.uCallbackMessage = TrayMessage;
        icon_.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
        lstrcpynW(icon_.szTip, AppName, int(std::size(icon_.szTip)));
        Shell_NotifyIconW(NIM_ADD, &icon_);
    }

    void showMenu() {
        const auto menu = CreatePopupMenu();
        if (!menu) return;
        AppendMenuW(menu, MF_STRING, Start, L"Start");
        AppendMenuW(menu, MF_STRING, Pause, L"Pause");
        AppendMenuW(menu, MF_STRING, Stop, L"Stop");
        const auto mode = pipeline_.mode();
        CheckMenuRadioItem(menu, Start, Stop, mode == RunMode::Running ? Start : mode == RunMode::Paused ? Pause : Stop, MF_BYCOMMAND);
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, ShowSettings, L"Settings");
        AppendMenuW(menu, MF_STRING, Exit, L"Exit");
        POINT pt{};
        GetCursorPos(&pt);
        SetForegroundWindow(window_);
        const UINT choice = TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_RETURNCMD, pt.x, pt.y, 0, window_, nullptr);
        DestroyMenu(menu);
        PostMessageW(window_, WM_NULL, 0, 0);
        if (choice) command(choice);
    }

    void command(UINT id) {
        switch (id) {
            case Start: pipeline_.setMode(RunMode::Running); break;
            case Pause: pipeline_.setMode(RunMode::Paused); break;
            case Stop: pipeline_.setMode(RunMode::Stopped); break;
            case ShowSettings: showValues(); ShowWindow(window_, SW_SHOWNORMAL); SetForegroundWindow(window_); break;
            case Close: ShowWindow(window_, SW_HIDE); break;
            case Apply: applySettings(); break;
            case Exit: DestroyWindow(window_); break;
        }
    }

    void makeControls() {
        dpi_ = int(GetDpiForWindow(window_));
        if (!dpi_) dpi_ = 96;
        control(L"STATIC", L"Monitor", 0, 0, 15, 15, 115, 18);
        monitor_ = control(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, MonitorBox, 136, 12, 263, 210);
        control(L"STATIC", L"Preview grid", 0, 0, 15, 44, 115, 18);
        grid_ = control(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, GridBox, 136, 41, 263, 120);
        for (const auto* name : {L"21 × 6", L"18 × 7", L"16 × 8"}) SendMessageW(grid_, CB_ADDSTRING, 0, LPARAM(name));
        for (size_t i = 0; i < edits_.size(); ++i) {
            const int x = i < 6 ? 15 : 221;
            const int y = 76 + int(i < 6 ? i : i - 6) * 26;
            control(L"STATIC", Fields[i].label, 0, 0, x, y + 3, 126, 18);
            edits_[i] = control(L"EDIT", L"", ES_NUMBER | WS_TABSTOP, FirstEdit + UINT(i), x + 126, y, 52, 22, WS_EX_CLIENTEDGE);
            SendMessageW(edits_[i], EM_SETLIMITTEXT, 9, 0);
        }
        control(L"STATIC", L"Live zone preview", 0, 0, 15, 237, 220, 18);
        preview_ = control(PreviewClass, L"", WS_BORDER, 0, 15, 258, 384, 113);
        status_ = control(L"STATIC", L"", 0, 0, 15, 381, 384, 69);
        control(L"BUTTON", L"Apply & save", BS_PUSHBUTTON | WS_TABSTOP, Apply, 204, 458, 112, 27);
        control(L"BUTTON", L"Close", BS_PUSHBUTTON | WS_TABSTOP, Close, 325, 458, 74, 27);
        showValues();
    }

    void tick() {
        if (!IsWindowVisible(window_)) return;
        if (pipeline_.takePreview(frame_)) InvalidateRect(preview_, nullptr, FALSE);
        const auto now = Clock::now();
        const auto elapsed = std::chrono::duration<double>(now - sampled_).count();
        if (sampled_ != Clock::time_point{} && elapsed < 1.0) return;
        const auto stats = pipeline_.metrics();
        if (sampled_ != Clock::time_point{}) {
            captureFps_ = (stats.captured - previous_.captured) / elapsed;
            sendFps_ = (stats.sent - previous_.sent) / elapsed;
        }
        previous_ = stats;
        sampled_ = now;
        wchar_t text[384]{};
        std::swprintf(text, std::size(text),
            L"%ls: %.1f FPS   |   HID: %.1f FPS (error %lu)\r\n"
            L"GPU %.2f ms   |   Color %.2f ms   |   HID write %.2f ms\r\n"
            L"Dropped: %llu   |   Missed HID ticks: %llu\r\nTimer: %ls",
            captureName(stats.capture), captureFps_, sendFps_, stats.hidError, stats.gpuMs, stats.colorMs, stats.hidMs,
            static_cast<unsigned long long>(stats.dropped), static_cast<unsigned long long>(stats.missed),
            stats.highResolution ? L"high resolution" : L"standard resolution");
        SetWindowTextW(status_, text);
    }

    void paint(HWND window) const {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(window, &ps);
        RECT rect{};
        GetClientRect(window, &rect);
        if (!frame_.width || !frame_.height) FillRect(dc, &rect, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        const auto brush = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
        for (int y = 0; y < frame_.height; ++y) {
            for (int x = 0; x < frame_.width; ++x) {
                RECT cell{x * rect.right / frame_.width, y * rect.bottom / frame_.height,
                    (x + 1) * rect.right / frame_.width, (y + 1) * rect.bottom / frame_.height};
                const auto c = frame_.colors[y * frame_.width + x];
                SetDCBrushColor(dc, RGB(int(c.r * 255), int(c.g * 255), int(c.b * 255)));
                FillRect(dc, &cell, brush);
            }
        }
        EndPaint(window, &ps);
    }

    LRESULT dispatch(HWND hwnd, UINT message, WPARAM w, LPARAM l) {
        if (message == taskbarCreated_) { addIcon(); return 0; }
        switch (message) {
            case WM_CREATE:
                makeControls();
                addIcon();
                powerNotification_ = RegisterPowerSettingNotification(hwnd, &DisplayPower, DEVICE_NOTIFY_WINDOW_HANDLE);
                SetTimer(hwnd, PreviewTimer, 33, nullptr);
                return 0;
            case WM_COMMAND: if (HIWORD(w) == 0) command(LOWORD(w)); return 0;
            case WM_TIMER: if (w == PreviewTimer) tick(); return 0;
            case WM_DISPLAYCHANGE:
                ++settings_.captureRevision;
                pipeline_.apply(settings_);
                if (monitor_) refreshMonitors();
                return 0;
            case WM_DEVICECHANGE:
                if (monitor_) refreshMonitors();
                return TRUE;
            case WM_POWERBROADCAST:
                if (w == PBT_POWERSETTINGCHANGE && l) {
                    const auto* setting = reinterpret_cast<const POWERBROADCAST_SETTING*>(l);
                    if (IsEqualGUID(setting->PowerSetting, DisplayPower) && setting->DataLength >= sizeof(DWORD)) {
                        pipeline_.displayOn(setting->Data[0] != 0);
                    }
                } else if (w == PBT_APMSUSPEND) pipeline_.displayOn(false);
                else if (w == PBT_APMRESUMEAUTOMATIC) pipeline_.displayOn(true);
                return TRUE;
            case TrayMessage:
                if (l == WM_RBUTTONUP || l == WM_CONTEXTMENU) showMenu();
                else if (l == WM_LBUTTONDBLCLK) command(ShowSettings);
                return 0;
            case WM_CLOSE: command(Close); return 0;
            case WM_ENDSESSION: if (w) pipeline_.shutdown(); return 0;
            case WM_DESTROY:
                KillTimer(hwnd, PreviewTimer);
                if (powerNotification_) UnregisterPowerSettingNotification(powerNotification_);
                Shell_NotifyIconW(NIM_DELETE, &icon_);
                PostQuitMessage(0);
                return 0;
        }
        return DefWindowProcW(hwnd, message, w, l);
    }

    static LRESULT CALLBACK windowProc(HWND hwnd, UINT message, WPARAM w, LPARAM l) {
        if (message == WM_NCCREATE) {
            auto* app = static_cast<App*>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);
            app->window_ = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, LONG_PTR(app));
        }
        auto* app = reinterpret_cast<App*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        return app ? app->dispatch(hwnd, message, w, l) : DefWindowProcW(hwnd, message, w, l);
    }

    static LRESULT CALLBACK previewProc(HWND hwnd, UINT message, WPARAM w, LPARAM l) {
        if (message == WM_PAINT) {
            auto* app = reinterpret_cast<App*>(GetWindowLongPtrW(GetParent(hwnd), GWLP_USERDATA));
            if (app) { app->paint(hwnd); return 0; }
        }
        if (message == WM_ERASEBKGND) return TRUE;
        return DefWindowProcW(hwnd, message, w, l);
    }

public:
    explicit App(HINSTANCE instance) : instance_(instance) {}
    int run() {
        WNDCLASSW wc{};
        wc.hInstance = instance_;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
        wc.lpfnWndProc = windowProc;
        wc.lpszClassName = MainClass;
        if (!RegisterClassW(&wc)) return 1;
        wc.lpfnWndProc = previewProc;
        wc.lpszClassName = PreviewClass;
        if (!RegisterClassW(&wc)) return 1;
        constexpr DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
        RECT bounds{0, 0, 414, 498};
        UINT dpi = GetDpiForSystem();
        if (!dpi) dpi = 96;
        bounds.right = MulDiv(bounds.right, dpi, 96);
        bounds.bottom = MulDiv(bounds.bottom, dpi, 96);
        AdjustWindowRectExForDpi(&bounds, style, FALSE, WS_EX_TOOLWINDOW, dpi);
        if (!CreateWindowExW(WS_EX_TOOLWINDOW, MainClass, AppName, style, CW_USEDEFAULT, CW_USEDEFAULT,
                bounds.right - bounds.left, bounds.bottom - bounds.top, nullptr, nullptr, instance_, this)) return 1;
        MSG msg{};
        BOOL status;
        while ((status = GetMessageW(&msg, nullptr, 0, 0)) > 0) {
            if (IsWindowVisible(window_) && IsDialogMessageW(window_, &msg)) continue;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        return status < 0 ? 1 : int(msg.wParam);
    }
};
}

int runUi(HINSTANCE instance) {
    try {
        SetLastError(ERROR_SUCCESS);
        WinHandle single(CreateMutexW(nullptr, FALSE, L"Local\\AmbientSync.258A.0049"));
        if (!single) return 1;
        if (GetLastError() == ERROR_ALREADY_EXISTS) {
            if (HWND running = FindWindowW(MainClass, AppName)) PostMessageW(running, WM_COMMAND, ShowSettings, 0);
            return 0;
        }
        return App(instance).run();
    } catch (const std::exception&) {
        MessageBoxW(nullptr, L"Could not start Ambient Sync.", AppName, MB_OK | MB_ICONERROR);
        return 1;
    }
}
