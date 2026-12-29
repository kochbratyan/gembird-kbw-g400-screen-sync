#include "capture.hpp"

bool DesktopCapture::open(const Monitor& monitor) {
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_IDXGIFactory1, reinterpret_cast<void**>(factory.put())))) return false;
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT a = 0; SUCCEEDED(factory->EnumAdapters1(a, adapter.put())); ++a) {
        ComPtr<IDXGIOutput> output;
        for (UINT o = 0; SUCCEEDED(adapter->EnumOutputs(o, output.put())); ++o) {
            DXGI_OUTPUT_DESC desc{};
            if (FAILED(output->GetDesc(&desc)) || !desc.AttachedToDesktop || monitor.id != desc.DeviceName) continue;
            rotation = desc.Rotation;
            const D3D_FEATURE_LEVEL feature = D3D_FEATURE_LEVEL_11_0;
            if (FAILED(D3D11CreateDevice(adapter.get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                    D3D11_CREATE_DEVICE_BGRA_SUPPORT, &feature, 1, D3D11_SDK_VERSION,
                    device.put(), nullptr, context.put()))) return false;
            ComPtr<IDXGIOutput1> output1;
            return SUCCEEDED(output->QueryInterface(IID_IDXGIOutput1, reinterpret_cast<void**>(output1.put()))) &&
                   SUCCEEDED(output1->DuplicateOutput(device.get(), duplication.put())) &&
                   SUCCEEDED(D3D11CreateDevice(adapter.get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                       D3D11_CREATE_DEVICE_BGRA_SUPPORT, &feature, 1, D3D11_SDK_VERSION,
                       reduceDevice.put(), nullptr, reduceContext.put()));
        }
    }
    return false;
}

bool SharedDesktop::open(DesktopCapture& desktop, D3D11_TEXTURE2D_DESC desc) {
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.CPUAccessFlags = 0;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
    ComPtr<IDXGIResource> resource;
    HANDLE shared = nullptr;
    return SUCCEEDED(desktop.device->CreateTexture2D(&desc, nullptr, writer.put())) &&
        SUCCEEDED(writer->QueryInterface(IID_IDXGIResource, reinterpret_cast<void**>(resource.put()))) &&
        SUCCEEDED(resource->GetSharedHandle(&shared)) &&
        SUCCEEDED(desktop.reduceDevice->OpenSharedResource(shared, IID_ID3D11Texture2D, reinterpret_cast<void**>(reader.put()))) &&
        SUCCEEDED(writer->QueryInterface(IID_IDXGIKeyedMutex, reinterpret_cast<void**>(writeKey.put()))) &&
        SUCCEEDED(reader->QueryInterface(IID_IDXGIKeyedMutex, reinterpret_cast<void**>(readKey.put()))) &&
        SUCCEEDED(desktop.reduceDevice->CreateShaderResourceView(reader.get(), nullptr, view.put()));
}

RECT croppedRect(RECT rect, const Settings& s) {
    const LONG width = rect.right - rect.left;
    const LONG height = rect.bottom - rect.top;
    const LONG left = rect.left + width * s.left / 100;
    const LONG top = rect.top + height * s.top / 100;
    return {left, top, std::max(left + 1, rect.left + width * s.right / 100),
        std::max(top + 1, rect.top + height * s.bottom / 100)};
}

GdiCapture::GdiCapture() {
    desktop_ = GetDC(nullptr);
    if (!desktop_) return;
    memory_ = CreateCompatibleDC(desktop_);
    if (!memory_) return;
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = SampleColumns;
    info.bmiHeader.biHeight = -SampleRows;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    void* bits = nullptr;
    bitmap_ = CreateDIBSection(memory_, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (bitmap_) {
        previous_ = SelectObject(memory_, bitmap_);
        if (previous_ && previous_ != HGDI_ERROR) pixels_ = static_cast<const std::uint32_t*>(bits);
    }
    SetStretchBltMode(memory_, HALFTONE);
    SetBrushOrgEx(memory_, 0, 0, nullptr);
}

GdiCapture::~GdiCapture() {
    if (pixels_) SelectObject(memory_, previous_);
    if (bitmap_) DeleteObject(bitmap_);
    if (memory_) DeleteDC(memory_);
    if (desktop_) ReleaseDC(nullptr, desktop_);
}

bool GdiCapture::grab(const Monitor& monitor, const Settings& s, ZoneFrame& frame) {
    const RECT area = croppedRect(monitor.rect, s);
    if (!pixels_ || !StretchBlt(memory_, 0, 0, SampleColumns, SampleRows, desktop_, area.left, area.top,
            area.right - area.left, area.bottom - area.top, SRCCOPY | CAPTUREBLT)) return false;
    GdiFlush();
    frame.width = SampleColumns;
    frame.height = SampleRows;
    frame.revision = s.captureRevision;
    frame.captured = Clock::now();
    for (int y = 0; y < frame.height; ++y) {
        for (int x = 0; x < frame.width; ++x) {
            const auto p = pixels_[y * frame.width + x];
            frame.colors[y * frame.width + x] = {
                float((p >> 16) & 255) / 255, float((p >> 8) & 255) / 255, float(p & 255) / 255};
        }
    }
    return true;
}
