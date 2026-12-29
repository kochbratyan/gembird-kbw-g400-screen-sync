#include "hid.hpp"
#include <setupapi.h>
extern "C" {
#include <hidsdi.h>
}
#include <algorithm>
#include <cwctype>
#include <string>
#include <vector>

namespace {
WinHandle openCollection(const wchar_t* path) {
    return WinHandle(CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, 0, nullptr));
}

USHORT featureLength(HANDLE handle) {
    PHIDP_PREPARSED_DATA data = nullptr;
    if (!HidD_GetPreparsedData(handle, &data)) return 0;
    HIDP_CAPS caps{};
    const auto status = HidP_GetCaps(data, &caps);
    HidD_FreePreparsedData(data);
    return status == HIDP_STATUS_SUCCESS ? caps.FeatureReportByteLength : 0;
}

DWORD enablePcMode(const std::wstring& col05, const std::wstring& col06) {
    auto command = openCollection(col05.c_str());
    if (!command) return GetLastError();
    auto config = openCollection(col06.c_str());
    if (!config) return GetLastError();

    constexpr size_t Header = 8, LiveBytes = 254;
    constexpr size_t UseCustom = 20, Effect = 21;
    constexpr std::uint8_t PcEffect = 0x04;
    const auto commandLength = featureLength(command.get());
    const auto configLength = featureLength(config.get());
    if (commandLength < 6 || configLength != 1032) return ERROR_BAD_LENGTH;
    std::vector<std::uint8_t> request(commandLength, 0);
    request[0] = 0x05;
    request[1] = 0x83;
    request[2] = 0xB6;
    std::vector<std::uint8_t> report(configLength, 0);

    const auto announce = [&] {
        return HidD_SetFeature(command.get(), request.data(), ULONG(request.size())) != FALSE;
    };
    const auto read = [&]() -> DWORD {
        if (!announce()) return GetLastError();
        Sleep(30);
        report[0] = 0x06;
        if (!HidD_GetFeature(config.get(), report.data(), ULONG(report.size()))) return GetLastError();
        if (report[0] != 0x06 || report[1] != 0x83 || report[2] != 0xB6 || report[3] != 0 ||
            report[14] != 0x5A || report[15] != 0xA5) return ERROR_INVALID_DATA;
        return ERROR_SUCCESS;
    };
    DWORD error = read();
    if (error || (report[UseCustom] == 0 && report[Effect] == PcEffect)) return error;

    // The live page exposes 254 bytes; the remaining write report is padding.
    // Preserve all returned settings except the two mode fields.
    std::fill(report.begin() + Header + LiveBytes, report.end(), 0);
    report[1] = 0x03; // write the live page; 0x83 is the read/announce command
    report[UseCustom] = 0;
    report[Effect] = PcEffect;
    if (!announce()) return GetLastError();
    Sleep(20);
    if (!HidD_SetFeature(config.get(), report.data(), ULONG(report.size()))) return GetLastError();
    Sleep(80);
    error = read();
    if (error) return error;
    return report[UseCustom] == 0 && report[Effect] == PcEffect ? ERROR_SUCCESS : ERROR_INVALID_DATA;
}

struct Collections {
    std::wstring instance;
    std::wstring command, config, stream;
};
}

DWORD Keyboard::connect() {
    GUID guid{};
    HidD_GetHidGuid(&guid);
    const HDEVINFO devices = SetupDiGetClassDevsW(&guid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (devices == INVALID_HANDLE_VALUE) return GetLastError();
    std::vector<Collections> keyboards;
    for (DWORD index = 0; ; ++index) {
        SP_DEVICE_INTERFACE_DATA iface{};
        iface.cbSize = sizeof(iface);
        if (!SetupDiEnumDeviceInterfaces(devices, nullptr, &guid, index, &iface)) break;
        DWORD size = 0;
        SetupDiGetDeviceInterfaceDetailW(devices, &iface, nullptr, 0, &size, nullptr);
        if (size < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)) continue;
        std::vector<unsigned char> storage(size);
        auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(storage.data());
        detail->cbSize = sizeof(*detail);
        if (!SetupDiGetDeviceInterfaceDetailW(devices, &iface, detail, size, nullptr, nullptr)) continue;
        std::wstring path = detail->DevicePath;
        std::transform(path.begin(), path.end(), path.begin(), [](wchar_t c) { return wchar_t(std::towlower(c)); });
        if (path.find(L"vid_258a&pid_0049") == path.npos) continue;
        const auto collection = path.find(L"&col0");
        if (collection == path.npos || collection + 6 >= path.size() || path[collection + 6] != L'#') continue;
        const wchar_t number = path[collection + 5];
        if (number != L'5' && number != L'6' && number != L'8') continue;
        const auto end = path.find(L'#', collection + 7);
        if (end == path.npos) continue;
        // The last component of the HID instance differs per collection.
        const auto instanceEnd = path.rfind(L'&', end);
        if (instanceEnd == path.npos || instanceEnd <= collection + 6) continue;
        const auto instance = path.substr(0, collection) + path.substr(collection + 6, instanceEnd - collection - 6);
        auto found = std::find_if(keyboards.begin(), keyboards.end(), [&](const auto& k) { return k.instance == instance; });
        if (found == keyboards.end()) {
            keyboards.push_back({instance, {}, {}, {}});
            found = keyboards.end() - 1;
        }
        auto& target = number == L'5' ? found->command : number == L'6' ? found->config : found->stream;
        target = detail->DevicePath;
    }
    SetupDiDestroyDeviceInfoList(devices);

    DWORD error = ERROR_DEVICE_NOT_CONNECTED;
    for (const auto& keyboard : keyboards) {
        if (keyboard.stream.empty()) continue;
        if (keyboard.command.empty() || keyboard.config.empty()) { error = ERROR_NOT_FOUND; continue; }
        auto device = openCollection(keyboard.stream.c_str());
        if (!device) { error = GetLastError(); continue; }
        const auto length = featureLength(device.get());
        if (length < 4 + LedCount * 3) {
            error = ERROR_BAD_LENGTH;
            continue;
        }
        error = enablePcMode(keyboard.command, keyboard.config);
        if (error != ERROR_SUCCESS) continue;
        report_.assign(length, 0);
        const std::uint8_t header[]{0x08, 0x0A, 0x7A, 0x01};
        std::copy(std::begin(header), std::end(header), report_.begin());
        handle_ = std::move(device);
        break;
    }
    return error;
}

DWORD Keyboard::send(const LedFrame& frame) {
    std::copy(frame.begin(), frame.end(), report_.begin() + 4);
    if (HidD_SetFeature(handle_.get(), report_.data(), ULONG(report_.size()))) return ERROR_SUCCESS;
    const DWORD error = GetLastError();
    handle_.reset();
    return error ? error : ERROR_WRITE_FAULT;
}

FrameTimer::FrameTimer() {
    constexpr DWORD HighResolution = 0x00000002; // CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
    handle_.reset(CreateWaitableTimerExW(nullptr, nullptr, HighResolution, TIMER_ALL_ACCESS));
    highResolution = bool(handle_);
    if (!handle_) handle_.reset(CreateWaitableTimerW(nullptr, FALSE, nullptr));
}

void FrameTimer::advance() {
    const auto q = 1'000'000'000 / fps_;
    const auto r = 1'000'000'000 % fps_;
    tick_ += unsigned(r);
    const bool extra = tick_ >= unsigned(fps_);
    if (extra) tick_ -= unsigned(fps_);
    deadline_ += std::chrono::nanoseconds(q + extra);
}

FrameTimer::Result FrameTimer::wait(int fps, HANDLE stop, std::uint64_t& skipped) {
    if (!handle_) return Result::Error;
    const auto now = Clock::now();
    if (fps != fps_) {
        fps_ = fps;
        tick_ = 0;
        deadline_ = now;
        advance();
    }
    // Skip missed deadlines. A long suspend must not loop through every tick.
    const auto period = std::chrono::nanoseconds(1'000'000'000 / fps);
    if (now - deadline_ > period * 2) {
        const auto missed = (now - deadline_) / period;
        skipped += missed;
        deadline_ += missed * period;
    }
    while (deadline_ <= now) { advance(); ++skipped; }
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline_ - now).count();
    LARGE_INTEGER due{};
    due.QuadPart = -std::max<LONGLONG>(1, (ns + 99) / 100);
    if (!SetWaitableTimer(handle_.get(), &due, 0, nullptr, nullptr, FALSE)) return Result::Error;
    const HANDLE handles[]{stop, handle_.get()};
    switch (WaitForMultipleObjects(2, handles, FALSE, INFINITE)) {
        case WAIT_OBJECT_0: return Result::Stop;
        case WAIT_OBJECT_0 + 1: advance(); return Result::Tick;
        default: return Result::Error;
    }
}
