#pragma once
#include "capture.hpp"

class GpuReduce {
    struct Readback {
        ComPtr<ID3D11Buffer> buffer;
        ZoneFrame frame;
        Clock::time_point submitted;
        std::uint64_t serial = 0;
    };
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11ComputeShader> shader_;
    ComPtr<ID3D11Buffer> result_, constants_;
    ComPtr<ID3D11UnorderedAccessView> output_;
    std::array<Readback, 3> stages_;
    std::uint64_t serial_ = 0, delivered_ = 0;
public:
    bool open(ID3D11Device* device, ID3D11DeviceContext* context);
    enum class Submit { Accepted, Busy, Error };
    Submit submit(ID3D11ShaderResourceView* view, UINT width, UINT height, DXGI_MODE_ROTATION rotation,
                  const Settings& settings, Clock::time_point captured, unsigned epoch);
    bool pending() const;
    bool canSubmit() const;
    bool collect(ZoneFrame& frame, double& gpuMs, unsigned& dropped);
};
