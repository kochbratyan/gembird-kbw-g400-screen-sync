#include "gpu_reduce.hpp"
#include <d3dcompiler.h>

namespace {
constexpr UINT ResultBytes = MaxZones * 4 * sizeof(float);
struct Layout {
    UINT width, height, columns, rows;
    UINT left, top, right, bottom;
    UINT rotation, padding[3];
};
}

bool GpuReduce::open(ID3D11Device* device, ID3D11DeviceContext* context) {
    auto module = GetModuleHandleW(nullptr);
    const auto resource = FindResourceW(module, MAKEINTRESOURCEW(101), RT_RCDATA);
    if (!resource) return false;
    const auto data = LoadResource(module, resource);
    if (!data) return false;
    ComPtr<ID3DBlob> compiled, errors;
    if (FAILED(D3DCompile(LockResource(data), SizeofResource(module, resource), "downscale.hlsl",
            nullptr, nullptr, "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
            compiled.put(), errors.put()))) {
        if (errors) OutputDebugStringA(static_cast<const char*>(errors->GetBufferPointer()));
        return false;
    }
    device->AddRef();
    *device_.put() = device;
    context->AddRef();
    *context_.put() = context;
    if (FAILED(device->CreateComputeShader(compiled->GetBufferPointer(), compiled->GetBufferSize(),
            nullptr, shader_.put()))) return false;

    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth = ResultBytes;
    desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    desc.StructureByteStride = 4 * sizeof(float);
    D3D11_UNORDERED_ACCESS_VIEW_DESC view{};
    view.Format = DXGI_FORMAT_UNKNOWN;
    view.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    view.Buffer.NumElements = MaxZones;
    if (FAILED(device->CreateBuffer(&desc, nullptr, result_.put())) ||
        FAILED(device->CreateUnorderedAccessView(result_.get(), &view, output_.put()))) return false;
    desc = {};
    desc.ByteWidth = ResultBytes;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    for (auto& stage : stages_) {
        if (FAILED(device->CreateBuffer(&desc, nullptr, stage.buffer.put()))) return false;
    }
    desc = {};
    desc.ByteWidth = sizeof(Layout);
    desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    return SUCCEEDED(device->CreateBuffer(&desc, nullptr, constants_.put()));
}

GpuReduce::Submit GpuReduce::submit(ID3D11ShaderResourceView* input, UINT width, UINT height, DXGI_MODE_ROTATION rotation,
                                   const Settings& settings, Clock::time_point captured, unsigned epoch) {
    if (FAILED(device_->GetDeviceRemovedReason())) return Submit::Error;
    auto stage = std::find_if(stages_.begin(), stages_.end(), [](const auto& s) { return !s.serial; });
    if (stage == stages_.end()) return Submit::Busy;
    const bool turned = rotation == DXGI_MODE_ROTATION_ROTATE90 || rotation == DXGI_MODE_ROTATION_ROTATE270;
    const RECT crop = croppedRect({0, 0, LONG(turned ? height : width), LONG(turned ? width : height)}, settings);
    const Layout layout{width, height, SampleColumns, SampleRows,
        UINT(crop.left), UINT(crop.top), UINT(crop.right), UINT(crop.bottom), UINT(rotation), {}};
    stage->frame.width = SampleColumns;
    stage->frame.height = SampleRows;
    stage->frame.revision = settings.captureRevision;
    stage->frame.epoch = epoch;
    stage->frame.captured = captured;
    stage->submitted = Clock::now();
    stage->serial = ++serial_;

    context_->UpdateSubresource(constants_.get(), 0, nullptr, &layout, 0, 0);
    auto* output = output_.get();
    auto* constants = constants_.get();
    context_->CSSetShader(shader_.get(), nullptr, 0);
    context_->CSSetShaderResources(0, 1, &input);
    context_->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
    context_->CSSetConstantBuffers(0, 1, &constants);
    context_->Dispatch(layout.columns, layout.rows, 1);
    input = nullptr;
    output = nullptr;
    context_->CSSetShaderResources(0, 1, &input);
    context_->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
    context_->CopyResource(stage->buffer.get(), result_.get());
    context_->Flush();
    return Submit::Accepted;
}

bool GpuReduce::pending() const {
    return std::any_of(stages_.begin(), stages_.end(), [](const auto& s) { return s.serial != 0; });
}

bool GpuReduce::canSubmit() const {
    return std::any_of(stages_.begin(), stages_.end(), [](const auto& s) { return s.serial == 0; });
}

bool GpuReduce::collect(ZoneFrame& frame, double& gpuMs, unsigned& dropped) {
    const auto previous = delivered_;
    for (auto& stage : stages_) {
        if (!stage.serial) continue;
        D3D11_MAPPED_SUBRESOURCE map{};
        const HRESULT status = context_->Map(stage.buffer.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &map);
        if (status == DXGI_ERROR_WAS_STILL_DRAWING) continue;
        if (SUCCEEDED(status)) {
            if (stage.serial > delivered_) {
                frame = stage.frame;
                const auto* pixels = static_cast<const float*>(map.pData);
                for (int i = 0; i < frame.width * frame.height; ++i) {
                    frame.colors[i] = {pixels[4 * i], pixels[4 * i + 1], pixels[4 * i + 2]};
                }
                if (delivered_ != previous) ++dropped;
                gpuMs = std::chrono::duration<double, std::milli>(Clock::now() - stage.submitted).count();
                delivered_ = stage.serial;
            } else {
                ++dropped;
            }
            context_->Unmap(stage.buffer.get(), 0);
        } else {
            ++dropped;
        }
        stage.serial = 0;
    }
    return delivered_ != previous;
}
