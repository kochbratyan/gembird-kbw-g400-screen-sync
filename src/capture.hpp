#pragma once
#include "frames.hpp"
#include "settings.hpp"
#include "win_handles.hpp"
#include <d3d11.h>
#include <dxgi1_2.h>

struct DesktopCapture {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11Device> reduceDevice;
    ComPtr<ID3D11DeviceContext> reduceContext;
    ComPtr<IDXGIOutputDuplication> duplication;
    DXGI_MODE_ROTATION rotation = DXGI_MODE_ROTATION_IDENTITY;
    bool open(const Monitor& monitor);
};

// Capture and compute own independent D3D11 immediate contexts. Keyed mutex
// acquisition is a zero-timeout GPU-surface ownership check in both threads.
struct SharedDesktop {
    ComPtr<ID3D11Texture2D> writer, reader;
    ComPtr<IDXGIKeyedMutex> writeKey, readKey;
    ComPtr<ID3D11ShaderResourceView> view;
    bool open(DesktopCapture& desktop, D3D11_TEXTURE2D_DESC desc);
};

class GdiCapture {
    HDC desktop_ = nullptr, memory_ = nullptr;
    HBITMAP bitmap_ = nullptr;
    HGDIOBJ previous_ = nullptr;
    const std::uint32_t* pixels_ = nullptr;
public:
    GdiCapture();
    ~GdiCapture();
    bool grab(const Monitor& monitor, const Settings& settings, ZoneFrame& frame);
};

RECT croppedRect(RECT rect, const Settings& settings);
