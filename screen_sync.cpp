#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <setupapi.h>
#include <hidsdi.h>
#include <dxgi1_2.h>
#include <d3d11.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "d3d11")
#pragma comment(lib, "dxgi")
#pragma comment(lib, "d3dcompiler")

namespace {
using Clock = std::chrono::steady_clock;
constexpr UINT kZones = 126;
constexpr UINT kReportBytes = 382;
constexpr UINT kFeatureReportBytes = 381;
constexpr UINT kConfigBytes = 1032;
constexpr UINT kTrayMessage = WM_APP + 1;
constexpr UINT kTimerId = 1;
constexpr wchar_t kWindowClass[] = L"ScreenSyncWindow";

template<class T> void release(T*& p) { if (p) { p->Release(); p = nullptr; } }

struct Settings {
    UINT columns = 21;
    UINT rows = 6;
    double brightness = 1.0;
    double gamma = 1.0;
    double saturation = 1.0;
    double attack = 0.055;
    double release = 0.20;
    UINT fps = 30;
    double cropLeft = 0.0, cropTop = 0.0, cropRight = 1.0, cropBottom = 1.0;
    UINT monitor = 0;
};

struct Metrics {
    std::atomic<uint64_t> captured{0}, sent{0}, dropped{0};
    std::atomic<double> processMs{0.0}, hidMs{0.0};
    std::atomic<double> captureFps{0.0}, sendFps{0.0};
};

struct FrameSlot {
    ID3D11Texture2D* texture = nullptr;
    std::atomic<int> state{0}; // 0 free, 1 capture writing, 2 ready, 3 processing
    std::atomic<uint64_t> serial{0};
    Clock::time_point capturedAt{};
};

struct ZoneSlot {
    std::array<uint32_t, kZones> rgb{};
    std::atomic<uint64_t> serial{0};
};

struct HidPaths { std::wstring col05, col06, col08; };

struct MonitorInfo { HMONITOR handle{}; RECT rect{}; std::wstring name; };

std::atomic<bool> g_running{false};
std::atomic<bool> g_paused{true};
std::atomic<bool> g_quit{false};
std::atomic<bool> g_stopRequested{false};
std::atomic<uint64_t> g_latestFrame{0};
std::atomic<uint64_t> g_latestZones{0};
std::atomic<bool> g_deviceReady{false};
ID3D11Device* g_sharedDevice = nullptr;
std::array<FrameSlot, 3> g_frames;
std::array<ZoneSlot, 2> g_zoneBuffers;
std::array<uint8_t, kReportBytes> g_packet{};
std::array<uint32_t, kZones> g_smoothed{};
Settings g_settings;
Metrics g_metrics;
std::thread g_captureThread, g_processThread, g_sendThread;
HWND g_hwnd{};
NOTIFYICONDATAW g_tray{};
std::wstring g_status = L"Paused";
std::mutex g_settingsMutex;

void log_line(const std::wstring& message);

bool succeeded(HRESULT hr) { return SUCCEEDED(hr); }

std::wstring exe_directory() {
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring value(path);
    const auto slash = value.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"." : value.substr(0, slash);
}

void log_line(const std::wstring& message) {
    std::wofstream file(std::filesystem::path(exe_directory()) / L"screen_sync.log", std::ios::app);
    if (file) file << message << L'\n';
}

void load_settings() {
    std::ifstream file(std::string(exe_directory().begin(), exe_directory().end()) + "\\screen_sync.json");
    if (!file) return;
    std::string text((std::istreambuf_iterator<char>(file)), {});
    auto read_num = [&](const char* key, double fallback) {
        const std::string token = std::string("\"") + key + "\"";
        size_t p = text.find(token);
        if (p == std::string::npos || (p = text.find(':', p)) == std::string::npos) return fallback;
        try { return std::stod(text.substr(p + 1)); } catch (...) { return fallback; }
    };
    g_settings.columns = (UINT)read_num("columns", 21);
    g_settings.rows = (UINT)read_num("rows", 6);
    g_settings.brightness = read_num("brightness", 1.0);
    g_settings.gamma = read_num("gamma", 1.0);
    g_settings.saturation = read_num("saturation", 1.0);
    g_settings.attack = read_num("attack", 0.055);
    g_settings.release = read_num("release", 0.20);
    g_settings.fps = (UINT)read_num("fps", 30);
    g_settings.monitor = (UINT)read_num("monitor", 0);
}

void save_settings() {
    std::ofstream file(std::string(exe_directory().begin(), exe_directory().end()) + "\\screen_sync.json");
    if (!file) return;
    file << "{\n  \"columns\": " << g_settings.columns << ",\n  \"rows\": " << g_settings.rows
         << ",\n  \"brightness\": " << g_settings.brightness << ",\n  \"gamma\": " << g_settings.gamma
         << ",\n  \"saturation\": " << g_settings.saturation << ",\n  \"attack\": " << g_settings.attack
         << ",\n  \"release\": " << g_settings.release << ",\n  \"fps\": " << g_settings.fps
         << ",\n  \"monitor\": " << g_settings.monitor << "\n}\n";
}

BOOL CALLBACK enum_monitor_proc(HMONITOR monitor, HDC, LPRECT rect, LPARAM data) {
    auto* monitors = reinterpret_cast<std::vector<MonitorInfo>*>(data);
    MONITORINFOEXW info{}; info.cbSize = sizeof(info);
    if (GetMonitorInfoW(monitor, &info)) monitors->push_back({monitor, *rect, info.szDevice});
    return TRUE;
}

std::vector<MonitorInfo> monitors() {
    std::vector<MonitorInfo> result;
    EnumDisplayMonitors(nullptr, nullptr, enum_monitor_proc, reinterpret_cast<LPARAM>(&result));
    return result;
}

struct Duplication {
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    IDXGIOutputDuplication* duplication = nullptr;
    UINT width = 0, height = 0;
    UINT adapterIndex = 0;

    ~Duplication() { reset(); }
    void reset() { release(duplication); release(context); release(device); width = height = 0; }

    bool init(UINT target) {
        reset();
        IDXGIFactory1* factory = nullptr;
        if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&factory))) return false;
        auto list = monitors();
        if (list.empty()) { release(factory); return false; }
        target %= (UINT)list.size();
        IDXGIAdapter1* adapter = nullptr;
        IDXGIOutput* output = nullptr;
        UINT foundIndex = 0;
        bool located = false;
        for (UINT ai = 0; !located && factory->EnumAdapters1(ai, &adapter) != DXGI_ERROR_NOT_FOUND; ++ai) {
            for (UINT oi = 0; adapter->EnumOutputs(oi, &output) != DXGI_ERROR_NOT_FOUND; ++oi) {
                DXGI_OUTPUT_DESC desc{};
                output->GetDesc(&desc);
                if (desc.Monitor == list[target].handle) { adapterIndex = ai; located = true; break; }
                release(output);
            }
            if (!located) release(adapter);
        }
        release(factory);
        if (!located) { release(adapter); release(output); return false; }
        D3D_FEATURE_LEVEL level{};
        HRESULT hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &device, &level, &context);
        release(adapter);
        if (FAILED(hr)) { release(output); reset(); return false; }
        IDXGIOutput1* output1 = nullptr;
        hr = output->QueryInterface(__uuidof(IDXGIOutput1), (void**)&output1);
        release(output);
        if (FAILED(hr)) { reset(); return false; }
        hr = output1->DuplicateOutput(device, &duplication);
        release(output1);
        if (FAILED(hr)) { reset(); return false; }
        DXGI_OUTDUPL_DESC dd{}; duplication->GetDesc(&dd);
        width = dd.ModeDesc.Width; height = dd.ModeDesc.Height;
        return width > 0 && height > 0;
    }
};

const char* kComputeShader = R"(
Texture2D<float4> sourceTexture : register(t0);
RWStructuredBuffer<uint> zoneColors : register(u0);
cbuffer Params : register(b0) { uint width; uint height; uint cols; uint rows; float leftCrop; float topCrop; float rightCrop; float bottomCrop; };
groupshared uint red[64]; groupshared uint green[64]; groupshared uint blue[64]; groupshared uint counts[64];
[numthreads(8,8,1)] void main(uint3 group : SV_GroupID, uint3 tid : SV_GroupThreadID, uint gi : SV_GroupIndex) {
    uint zoneX=group.x, zoneY=group.y;
    uint x0=(uint)(width*leftCrop)+(uint)((width*(rightCrop-leftCrop))*zoneX/cols);
    uint x1=(uint)(width*leftCrop)+(uint)((width*(rightCrop-leftCrop))*(zoneX+1)/cols);
    uint y0=(uint)(height*topCrop)+(uint)((height*(bottomCrop-topCrop))*zoneY/rows);
    uint y1=(uint)(height*topCrop)+(uint)((height*(bottomCrop-topCrop))*(zoneY+1)/rows);
    uint r=0,g=0,b=0,n=0;
    for(uint y=y0+tid.y;y<y1;y+=8) for(uint x=x0+tid.x;x<x1;x+=8) {
       float3 c=saturate(sourceTexture.Load(int3(x,y,0)).rgb);
       r+=(uint)(c.r*255.0+0.5); g+=(uint)(c.g*255.0+0.5); b+=(uint)(c.b*255.0+0.5); n++;
    }
    red[gi]=r; green[gi]=g; blue[gi]=b; counts[gi]=n; GroupMemoryBarrierWithGroupSync();
    for(uint stride=32;stride>0;stride>>=1) { if(gi<stride) { red[gi]+=red[gi+stride]; green[gi]+=green[gi+stride]; blue[gi]+=blue[gi+stride]; counts[gi]+=counts[gi+stride]; } GroupMemoryBarrierWithGroupSync(); }
    if(gi==0) { uint count=max(counts[0],1); zoneColors[zoneY*cols+zoneX]=((red[0]/count)&255)|(((green[0]/count)&255)<<8)|(((blue[0]/count)&255)<<16); }
})";

struct GpuProcessor {
    ID3D11ComputeShader* shader = nullptr;
    ID3D11Buffer* output = nullptr;
    ID3D11UnorderedAccessView* outputUav = nullptr;
    ID3D11Buffer* params = nullptr;
    ID3D11Buffer* staging[3]{};
    ID3D11ShaderResourceView* source = nullptr;
    ID3D11Texture2D* sourceTexture = nullptr;
    ID3DBlob* bytecode = nullptr;
    UINT stageIndex = 0;
    UINT width = 0, height = 0;

    ~GpuProcessor() { reset(); }
    void reset() {
        release(source); release(sourceTexture); release(shader); release(outputUav); release(output); release(params); release(bytecode);
        for (auto& s : staging) release(s);
        width = height = 0;
    }
    bool init(ID3D11Device* device, UINT w, UINT h) {
        reset(); width = w; height = h;
        ID3DBlob* errors = nullptr;
        if (FAILED(D3DCompile(kComputeShader, strlen(kComputeShader), nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &bytecode, &errors))) { release(errors); return false; }
        release(errors);
        if (FAILED(device->CreateComputeShader(bytecode->GetBufferPointer(), bytecode->GetBufferSize(), nullptr, &shader))) return false;
        D3D11_BUFFER_DESC bd{}; bd.ByteWidth = kZones * 4; bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        if (FAILED(device->CreateBuffer(&bd, nullptr, &output))) return false;
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud{}; ud.Format = DXGI_FORMAT_UNKNOWN; ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; ud.Buffer.NumElements = kZones;
        if (FAILED(device->CreateUnorderedAccessView(output, &ud, &outputUav))) return false;
        bd = {}; bd.ByteWidth = 32; bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        if (FAILED(device->CreateBuffer(&bd, nullptr, &params))) return false;
        for (auto& s : staging) { bd = {}; bd.ByteWidth = kZones * 4; bd.Usage = D3D11_USAGE_STAGING; bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; if (FAILED(device->CreateBuffer(&bd, nullptr, &s))) return false; }
        D3D11_TEXTURE2D_DESC td{}; td.Width=w; td.Height=h; td.MipLevels=1; td.ArraySize=1; td.Format=DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count=1; td.Usage=D3D11_USAGE_DEFAULT; td.BindFlags=D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(device->CreateTexture2D(&td, nullptr, &sourceTexture))) return false;
        return SUCCEEDED(device->CreateShaderResourceView(sourceTexture, nullptr, &source));
    }

    bool process(ID3D11DeviceContext* ctx, ID3D11Texture2D* frame, const Settings& s, std::array<uint32_t,kZones>& result, double& elapsed) {
        auto begin=Clock::now();
        if (!sourceTexture || width==0 || height==0) return false;
        ctx->CopyResource(sourceTexture,frame);
        struct P { UINT w,h,c,r; float l,t,rr,b; } p{width,height,s.columns,s.rows,(float)s.cropLeft,(float)s.cropTop,(float)s.cropRight,(float)s.cropBottom};
        ctx->UpdateSubresource(params,0,nullptr,&p,0,0);
        ctx->CSSetShader(shader,nullptr,0); ctx->CSSetShaderResources(0,1,&source); ctx->CSSetUnorderedAccessViews(0,1,&outputUav,nullptr); ctx->CSSetConstantBuffers(0,1,&params);
        ctx->Dispatch(s.columns,s.rows,1);
        UINT index=stageIndex++%3; ctx->CopyResource(staging[index],output);
        ID3D11UnorderedAccessView* nullUav=nullptr; ID3D11ShaderResourceView* nullSrv=nullptr;
        ctx->CSSetUnorderedAccessViews(0,1,&nullUav,nullptr); ctx->CSSetShaderResources(0,1,&nullSrv);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if(FAILED(ctx->Map(staging[index],0,D3D11_MAP_READ,0,&mapped))) return false;
        memcpy(result.data(),mapped.pData,kZones*4); ctx->Unmap(staging[index],0);
        elapsed=std::chrono::duration<double,std::milli>(Clock::now()-begin).count(); return true;
    }
};

bool find_keyboard(HANDLE& handle, std::wstring& selectedPath, std::wstring& status) {
    GUID guid{}; HidD_GetHidGuid(&guid);
    HDEVINFO set=SetupDiGetClassDevsW(&guid,nullptr,nullptr,DIGCF_PRESENT|DIGCF_DEVICEINTERFACE);
    if(set==INVALID_HANDLE_VALUE) { status=L"HID enumeration failed ("+std::to_wstring(GetLastError())+L")"; return false; }
    SP_DEVICE_INTERFACE_DATA data{}; data.cbSize=sizeof(data);
    for(DWORD i=0;SetupDiEnumDeviceInterfaces(set,nullptr,&guid,i,&data);++i) {
        DWORD needed=0; SetupDiGetDeviceInterfaceDetailW(set,&data,nullptr,0,&needed,nullptr);
        if(!needed) continue;
        std::vector<uint8_t> buffer(needed); auto* detail=(SP_DEVICE_INTERFACE_DETAIL_DATA_W*)buffer.data(); detail->cbSize=sizeof(*detail);
        if(!SetupDiGetDeviceInterfaceDetailW(set,&data,detail,needed,nullptr,nullptr)) continue;
        std::wstring path=detail->DevicePath, lower=path;
        std::transform(lower.begin(),lower.end(),lower.begin(),towlower);
        if(lower.find(L"vid_258a&pid_0049")==std::wstring::npos||lower.find(L"&mi_01") == std::wstring::npos||lower.find(L"&col08")==std::wstring::npos) continue;
        HANDLE h=CreateFileW(path.c_str(),GENERIC_READ|GENERIC_WRITE,FILE_SHARE_READ|FILE_SHARE_WRITE,nullptr,OPEN_EXISTING,0,nullptr);
        if(h==INVALID_HANDLE_VALUE) { status=L"Col08 found; open failed ("+std::to_wstring(GetLastError())+L")"; log_line(status+L" "+path); continue; }
        HIDD_ATTRIBUTES attributes{}; attributes.Size=sizeof(attributes);
        PHIDP_PREPARSED_DATA pp=nullptr; HIDP_CAPS caps{};
        bool valid=HidD_GetAttributes(h,&attributes)&&HidD_GetPreparsedData(h,&pp)&&HidP_GetCaps(pp,&caps)==HIDP_STATUS_SUCCESS;
        if(pp) HidD_FreePreparsedData(pp);
        if(!valid || caps.FeatureReportByteLength!=kReportBytes) {
            status=L"Col08 report length mismatch ("+(valid?std::to_wstring(caps.FeatureReportByteLength):L"unavailable")+L")";
            log_line(status+L" "+path);
            CloseHandle(h); continue;
        }
        handle=h; selectedPath=path;
        status=L"Keyboard connected · HID report "+std::to_wstring(caps.FeatureReportByteLength)+L" bytes";
        SetupDiDestroyDeviceInfoList(set); return true;
    }
    SetupDiDestroyDeviceInfoList(set);
    if (status == L"Keyboard not found") status=L"Keyboard Col08 not found";
    log_line(status);
    return false;
}

bool find_hid_paths(HidPaths& paths) {
    paths = {};
    GUID guid{}; HidD_GetHidGuid(&guid);
    HDEVINFO set=SetupDiGetClassDevsW(&guid,nullptr,nullptr,DIGCF_PRESENT|DIGCF_DEVICEINTERFACE);
    if(set==INVALID_HANDLE_VALUE) return false;
    SP_DEVICE_INTERFACE_DATA data{}; data.cbSize=sizeof(data);
    for(DWORD i=0;SetupDiEnumDeviceInterfaces(set,nullptr,&guid,i,&data);++i) {
        DWORD needed=0; SetupDiGetDeviceInterfaceDetailW(set,&data,nullptr,0,&needed,nullptr);
        if(!needed) continue;
        std::vector<uint8_t> buffer(needed); auto* detail=(SP_DEVICE_INTERFACE_DETAIL_DATA_W*)buffer.data(); detail->cbSize=sizeof(*detail);
        if(!SetupDiGetDeviceInterfaceDetailW(set,&data,detail,needed,nullptr,nullptr)) continue;
        std::wstring path=detail->DevicePath, lower=path;
        std::transform(lower.begin(),lower.end(),lower.begin(),towlower);
        if(lower.find(L"vid_258a&pid_0049")==std::wstring::npos||lower.find(L"&mi_01")==std::wstring::npos) continue;
        if(lower.find(L"&col05")!=std::wstring::npos) paths.col05=path;
        if(lower.find(L"&col06")!=std::wstring::npos) paths.col06=path;
        if(lower.find(L"&col08")!=std::wstring::npos) paths.col08=path;
    }
    SetupDiDestroyDeviceInfoList(set);
    return !paths.col05.empty()&&!paths.col06.empty()&&!paths.col08.empty();
}

bool set_feature_sized(HANDLE handle,const uint8_t* data,size_t length) {
    PHIDP_PREPARSED_DATA pp=nullptr; if(!HidD_GetPreparsedData(handle,&pp)) return false;
    HIDP_CAPS caps{}; NTSTATUS result=HidP_GetCaps(pp,&caps); HidD_FreePreparsedData(pp);
    if(result!=HIDP_STATUS_SUCCESS||caps.FeatureReportByteLength==0) return false;
    std::vector<uint8_t> report(caps.FeatureReportByteLength,0);
    memcpy(report.data(),data,std::min(length,report.size()));
    return HidD_SetFeature(handle,report.data(),caps.FeatureReportByteLength)!=FALSE;
}

bool get_config_page(HANDLE col05,HANDLE col06,std::vector<uint8_t>& config) {
    const uint8_t request[6]={0x05,0x83,0xB6,0x00,0x00,0x00};
    if(!set_feature_sized(col05,request,sizeof(request))) return false;
    Sleep(30);
    PHIDP_PREPARSED_DATA pp=nullptr; if(!HidD_GetPreparsedData(col06,&pp)) return false;
    HIDP_CAPS caps{}; NTSTATUS result=HidP_GetCaps(pp,&caps); HidD_FreePreparsedData(pp);
    if(result!=HIDP_STATUS_SUCCESS||caps.FeatureReportByteLength<8) return false;
    std::vector<uint8_t> reply(caps.FeatureReportByteLength,0); reply[0]=0x06;
    if(!HidD_GetFeature(col06,reply.data(),(ULONG)reply.size())) return false;
    size_t payloadOffset=reply.size()>=8&&reply[0]==0x06?8:7;
    if(reply.size()<payloadOffset+254) return false;
    config.assign(kConfigBytes,0);
    config[0]=0x06; config[1]=0x83; config[2]=0xB6;
    memcpy(config.data()+8,reply.data()+payloadOffset,254);
    return true;
}

bool enter_stream_mode(std::wstring& status) {
    HidPaths paths; if(!find_hid_paths(paths)) { status=L"Col05/06/08 keyboard collections not found"; return false; }
    HANDLE col05=CreateFileW(paths.col05.c_str(),GENERIC_READ|GENERIC_WRITE,FILE_SHARE_READ|FILE_SHARE_WRITE,nullptr,OPEN_EXISTING,0,nullptr);
    HANDLE col06=CreateFileW(paths.col06.c_str(),GENERIC_READ|GENERIC_WRITE,FILE_SHARE_READ|FILE_SHARE_WRITE,nullptr,OPEN_EXISTING,0,nullptr);
    if(col05==INVALID_HANDLE_VALUE||col06==INVALID_HANDLE_VALUE) { if(col05!=INVALID_HANDLE_VALUE)CloseHandle(col05);if(col06!=INVALID_HANDLE_VALUE)CloseHandle(col06);status=L"Could not open config HID collections";return false; }
    std::vector<uint8_t> config; bool ok=get_config_page(col05,col06,config);
    if(ok) { config[20]=0; config[21]=0x04; config[0]=0x06; config[1]=0x83; config[2]=0xB6; ok=set_feature_sized(col06,config.data(),config.size()); }
    CloseHandle(col05); CloseHandle(col06);
    status=ok?L"Stream mode enabled; waiting for screen frames":L"Could not enable keyboard stream mode";
    log_line(status); return ok;
}

void set_fps(Metrics& m, Clock::time_point& start, uint64_t& lastCapture, uint64_t& lastSent) {
    auto now=Clock::now(); auto seconds=std::chrono::duration<double>(now-start).count();
    if(seconds>=1.0) { uint64_t c=m.captured.load(), s=m.sent.load(); m.captureFps.store((c-lastCapture)/seconds); m.sendFps.store((s-lastSent)/seconds); lastCapture=c; lastSent=s; start=now; }
}

void capture_loop() {
    Duplication dup; uint64_t serial=0; auto fpsStart=Clock::now(); uint64_t lastC=0,lastS=0;
    while(!g_quit.load()) {
        if(g_paused.load()) { std::this_thread::sleep_for(std::chrono::milliseconds(40)); continue; }
        Settings cfg; { std::lock_guard<std::mutex> lock(g_settingsMutex); cfg=g_settings; }
        if(!dup.duplication && !dup.init(cfg.monitor)) { std::this_thread::sleep_for(std::chrono::milliseconds(500)); continue; }
        if (!g_deviceReady.load(std::memory_order_acquire)) {
            g_sharedDevice = dup.device;
            g_sharedDevice->AddRef();
            g_deviceReady.store(true, std::memory_order_release);
        }
        DXGI_OUTDUPL_FRAME_INFO info{}; IDXGIResource* resource=nullptr;
        HRESULT hr=dup.duplication->AcquireNextFrame(100,&info,&resource);
        if(hr==DXGI_ERROR_WAIT_TIMEOUT) { set_fps(g_metrics,fpsStart,lastC,lastS); continue; }
        if(hr==DXGI_ERROR_ACCESS_LOST) { log_line(L"DXGI access lost; reinitializing"); dup.reset(); g_deviceReady.store(false, std::memory_order_release); release(g_sharedDevice); continue; }
        if(FAILED(hr)) { log_line(L"DXGI AcquireNextFrame failed: "+std::to_wstring((uint32_t)hr)); std::this_thread::sleep_for(std::chrono::milliseconds(100)); continue; }
        ID3D11Texture2D* acquired=nullptr; resource->QueryInterface(__uuidof(ID3D11Texture2D),(void**)&acquired); release(resource);
        if(!acquired) { dup.duplication->ReleaseFrame(); continue; }
        int slot=-1;
        for(int i=0;i<3;++i) { int expected=0; if(g_frames[i].state.compare_exchange_strong(expected,1)) { slot=i; break; } }
        if(slot<0) {
            uint64_t oldest=UINT64_MAX; int candidate=-1;
            for(int i=0;i<3;++i) if(g_frames[i].state.load()==2 && g_frames[i].serial.load()<oldest) { oldest=g_frames[i].serial.load(); candidate=i; }
            if(candidate>=0) { int expected=2; if(g_frames[candidate].state.compare_exchange_strong(expected,1)) { slot=candidate; g_metrics.dropped.fetch_add(1); } }
        }
        if(slot>=0) {
            auto& f=g_frames[slot];
            if(!f.texture) { D3D11_TEXTURE2D_DESC d{}; acquired->GetDesc(&d); d.BindFlags=0; d.MiscFlags=0; d.Usage=D3D11_USAGE_DEFAULT; d.CPUAccessFlags=0; if(FAILED(dup.device->CreateTexture2D(&d,nullptr,&f.texture))) { f.state.store(0); slot=-1; } }
            if(slot>=0) { dup.context->CopyResource(f.texture,acquired); f.capturedAt=Clock::now(); f.serial.store(++serial); f.state.store(2,std::memory_order_release); g_latestFrame.store(serial,std::memory_order_release); g_metrics.captured.fetch_add(1); }
        } else g_metrics.dropped.fetch_add(1);
        release(acquired); dup.duplication->ReleaseFrame(); set_fps(g_metrics,fpsStart,lastC,lastS);
    }
}

void process_loop() {
    ID3D11Device* device = nullptr; ID3D11DeviceContext* context = nullptr;
    GpuProcessor gpu; uint64_t consumed=0;
    std::array<uint32_t,kZones> zones{}; uint64_t zoneSerial=0;
    while(!g_quit.load()) {
        if(g_paused.load()) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); continue; }
        uint64_t latest=g_latestFrame.load(std::memory_order_acquire);
        if(latest==consumed) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); continue; }
        int index=-1; uint64_t newest=0;
        for(int i=0;i<3;++i) if(g_frames[i].state.load(std::memory_order_acquire)==2 && g_frames[i].serial.load()>newest) { newest=g_frames[i].serial.load(); index=i; }
        if(index<0) continue;
        int expected=2; if(!g_frames[index].state.compare_exchange_strong(expected,3)) continue;
        auto& f=g_frames[index]; consumed=f.serial.load();
        if (!device && g_deviceReady.load(std::memory_order_acquire)) {
            device = g_sharedDevice;
            device->AddRef();
            device->GetImmediateContext(&context);
        }
        if(device && context && f.texture) {
            D3D11_TEXTURE2D_DESC d{}; f.texture->GetDesc(&d);
            if(!gpu.shader || gpu.width!=d.Width || gpu.height!=d.Height) gpu.init(device,d.Width,d.Height);
            Settings cfg; { std::lock_guard<std::mutex> lock(g_settingsMutex); cfg=g_settings; }
            double ms=0;
            if(gpu.shader && gpu.process(context,f.texture,cfg,zones,ms)) {
                g_metrics.processMs.store(ms);
                uint32_t target=1u-(uint32_t)(zoneSerial&1);
                g_zoneBuffers[target].rgb=zones;
                g_zoneBuffers[target].serial.store(++zoneSerial,std::memory_order_release);
                g_latestZones.store(zoneSerial,std::memory_order_release);
            }
        } else if (!device) {
            log_line(L"Waiting for shared D3D11 device");
        }
        f.state.store(0,std::memory_order_release);
    }
    release(context);
    release(device);
}

uint32_t color_correct(uint32_t packed, const Settings& s) {
    double r=(packed&255)/255.0,g=((packed>>8)&255)/255.0,b=((packed>>16)&255)/255.0;
    double y=0.2126*r+0.7152*g+0.0722*b;
    r=y+(r-y)*s.saturation; g=y+(g-y)*s.saturation; b=y+(b-y)*s.saturation;
    auto channel=[&](double v){ v=std::clamp(v*s.brightness,0.0,1.0); v=std::pow(v,1.0/std::max(0.1,s.gamma)); return (uint32_t)std::lround(v*255.0); };
    return channel(r)|(channel(g)<<8)|(channel(b)<<16);
}

void hid_loop() {
    HANDLE hid=INVALID_HANDLE_VALUE; std::wstring hidPath; std::wstring hidStatus=L"Keyboard not found";
    HANDLE timer=CreateWaitableTimerExW(nullptr,nullptr,CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,TIMER_ALL_ACCESS);
    if(!timer) timer=CreateWaitableTimerW(nullptr,FALSE,nullptr);
    uint64_t seen=0; auto last=Clock::now(); double fade=0.0; LARGE_INTEGER due{};
    g_packet[0]=0x08; g_packet[1]=0x0A; g_packet[2]=0x7A; g_packet[3]=0x01;
    while(!g_quit.load()) {
        if(g_paused.load()) { if(hid!=INVALID_HANDLE_VALUE) { CloseHandle(hid); hid=INVALID_HANDLE_VALUE; } fade=0; std::this_thread::sleep_for(std::chrono::milliseconds(30)); continue; }
        if(hid==INVALID_HANDLE_VALUE) find_keyboard(hid,hidPath,hidStatus);
        Settings cfg; { std::lock_guard<std::mutex> lock(g_settingsMutex); cfg=g_settings; }
        UINT fps=std::clamp(cfg.fps,28u,30u); LONG period=(LONG)(10000000/fps); due.QuadPart=-period;
        SetWaitableTimer(timer,&due,0,nullptr,nullptr,FALSE); WaitForSingleObject(timer,INFINITE);
        uint64_t serial=g_latestZones.load(std::memory_order_acquire);
        if(serial && serial!=seen) {
            const auto& source=g_zoneBuffers[serial&1].rgb;
            auto now=Clock::now(); double dt=std::chrono::duration<double>(now-last).count(); last=now;
            double tau=cfg.attack;
            for(UINT y=0;y<cfg.rows;++y) for(UINT x=0;x<cfg.columns;++x) {
                UINT i=y*cfg.columns+x; if(i>=kZones) continue;
                UINT sourceX = std::min(cfg.columns - 1, x * cfg.columns / 21);
                UINT sourceY = std::min(cfg.rows - 1, y * cfg.rows / 6);
                UINT sourceIndex = std::min(kZones - 1, sourceY * 21 + sourceX);
                uint32_t target=color_correct(source[sourceIndex],cfg), old=g_smoothed[i];
                auto blend=[&](UINT shift) { double a=(target&(255u<<shift))>(old&(255u<<shift))?1.0-std::exp(-dt/std::max(0.005,cfg.attack)):1.0-std::exp(-dt/std::max(0.005,cfg.release)); return (uint32_t)std::clamp(std::lround(((old>>shift)&255)+((((target>>shift)&255)-((old>>shift)&255))*a)),0l,255l); };
                uint32_t smooth=blend(0)|(blend(8)<<8)|(blend(16)<<16); g_smoothed[i]=smooth;
                UINT led=i; UINT offset=4+led*3; g_packet[offset]=(smooth>>16)&255; g_packet[offset+1]=(smooth>>8)&255; g_packet[offset+2]=smooth&255;
            }
            seen=serial;
        }
        if(hid!=INVALID_HANDLE_VALUE) { auto begin=Clock::now(); if(!HidD_SetFeature(hid,g_packet.data(),(ULONG)g_packet.size())) { hidStatus=L"HID write failed ("+std::to_wstring(GetLastError())+L")"; CloseHandle(hid); hid=INVALID_HANDLE_VALUE; } else { g_metrics.hidMs.store(std::chrono::duration<double,std::milli>(Clock::now()-begin).count()); g_metrics.sent.fetch_add(1); hidStatus=L"Keyboard connected · HID write OK"; } }
        { std::lock_guard<std::mutex> lock(g_settingsMutex); g_status=hidStatus; }
    }
    if(hid!=INVALID_HANDLE_VALUE) CloseHandle(hid); if(timer) CloseHandle(timer);
}

void update_status() {
    wchar_t text[256];
    swprintf_s(text,L"Screen Sync | capture %.1f fps | send %.1f fps | process %.2f ms | HID %.2f ms | dropped %llu",
        g_metrics.captureFps.load(),g_metrics.sendFps.load(),g_metrics.processMs.load(),g_metrics.hidMs.load(),(unsigned long long)g_metrics.dropped.load());
    if(g_tray.hWnd) { wcsncpy_s(g_tray.szTip,text,_TRUNCATE); Shell_NotifyIconW(NIM_MODIFY,&g_tray); }
    InvalidateRect(g_hwnd,nullptr,TRUE);
}

void start() {
    if(g_running.exchange(true)) return;
    g_quit.store(false); g_paused.store(false); g_stopRequested.store(false);
    g_status=L"Starting: DXGI capture and keyboard detection…";
    enter_stream_mode(g_status);
    g_captureThread=std::thread(capture_loop); g_processThread=std::thread(process_loop); g_sendThread=std::thread(hid_loop);
}
void pause() { g_paused.store(true); g_status=L"Paused"; }
void stop() { g_paused.store(true); g_status=L"Stopped"; for(auto& z:g_smoothed) z=0; }
void shutdown_threads() { g_quit.store(true); g_paused.store(true); if(g_captureThread.joinable())g_captureThread.join(); if(g_processThread.joinable())g_processThread.join(); if(g_sendThread.joinable())g_sendThread.join(); g_running.store(false); }

void settings_dialog() {
    HWND dlg=CreateWindowExW(WS_EX_DLGMODALFRAME,L"STATIC",L"Screen Sync Settings",WS_OVERLAPPED|WS_CAPTION|WS_SYSMENU|WS_VISIBLE, CW_USEDEFAULT,CW_USEDEFAULT,440,300,g_hwnd,nullptr,GetModuleHandleW(nullptr),nullptr);
    if(!dlg) return;
    CreateWindowW(L"STATIC",L"Monitor index",WS_CHILD|WS_VISIBLE,20,24,140,24,dlg,nullptr,nullptr,nullptr);
    HWND monitor=CreateWindowW(L"COMBOBOX",L"",WS_CHILD|WS_VISIBLE|CBS_DROPDOWNLIST,160,20,240,200,dlg,nullptr,nullptr,nullptr);
    auto list=monitors(); for(UINT i=0;i<list.size();++i) { std::wstring label=std::to_wstring(i+1)+L" · "+list[i].name; SendMessageW(monitor,CB_ADDSTRING,0,(LPARAM)label.c_str()); }
    SendMessageW(monitor,CB_SETCURSEL,std::min<UINT>(g_settings.monitor,(UINT)list.size()-1),0);
    CreateWindowW(L"STATIC",L"Zone grid",WS_CHILD|WS_VISIBLE,20,64,140,24,dlg,nullptr,nullptr,nullptr);
    HWND grid=CreateWindowW(L"COMBOBOX",L"",WS_CHILD|WS_VISIBLE|CBS_DROPDOWNLIST,160,60,240,120,dlg,nullptr,nullptr,nullptr);
    const wchar_t* grids[]={L"21 x 6 (126)",L"18 x 7 (126)",L"16 x 8 (128, first 126 used)"}; for(auto item:grids) SendMessageW(grid,CB_ADDSTRING,0,(LPARAM)item);
    int gridIndex=g_settings.columns==18?1:g_settings.columns==16?2:0; SendMessageW(grid,CB_SETCURSEL,gridIndex,0);
    CreateWindowW(L"STATIC",L"Brightness / gamma / saturation",WS_CHILD|WS_VISIBLE,20,104,240,24,dlg,nullptr,nullptr,nullptr);
    HWND bright=CreateWindowW(L"EDIT",std::to_wstring((int)(g_settings.brightness*100)).c_str(),WS_CHILD|WS_VISIBLE|WS_BORDER|ES_NUMBER,260,100,55,26,dlg,nullptr,nullptr,nullptr);
    HWND gamma=CreateWindowW(L"EDIT",std::to_wstring(g_settings.gamma).c_str(),WS_CHILD|WS_VISIBLE|WS_BORDER,320,100,55,26,dlg,nullptr,nullptr,nullptr);
    HWND sat=CreateWindowW(L"EDIT",std::to_wstring(g_settings.saturation).c_str(),WS_CHILD|WS_VISIBLE|WS_BORDER,380,100,40,26,dlg,nullptr,nullptr,nullptr);
    CreateWindowW(L"STATIC",L"Attack / release (ms)",WS_CHILD|WS_VISIBLE,20,144,180,24,dlg,nullptr,nullptr,nullptr);
    HWND attack=CreateWindowW(L"EDIT",std::to_wstring((int)(g_settings.attack*1000)).c_str(),WS_CHILD|WS_VISIBLE|WS_BORDER|ES_NUMBER,200,140,70,26,dlg,nullptr,nullptr,nullptr);
    HWND rel=CreateWindowW(L"EDIT",std::to_wstring((int)(g_settings.release*1000)).c_str(),WS_CHILD|WS_VISIBLE|WS_BORDER|ES_NUMBER,280,140,70,26,dlg,nullptr,nullptr,nullptr);
    CreateWindowW(L"STATIC",L"FPS (28–30)",WS_CHILD|WS_VISIBLE,20,184,150,24,dlg,nullptr,nullptr,nullptr);
    HWND fps=CreateWindowW(L"EDIT",std::to_wstring(g_settings.fps).c_str(),WS_CHILD|WS_VISIBLE|WS_BORDER|ES_NUMBER,160,180,60,26,dlg,nullptr,nullptr,nullptr);
    CreateWindowW(L"STATIC",L"Crop L/T/R/B (0..1) in screen_sync.json",WS_CHILD|WS_VISIBLE,20,214,380,22,dlg,nullptr,nullptr,nullptr);
    HWND status=CreateWindowW(L"STATIC",L"Keyboard: 258A:0049 · Col08",WS_CHILD|WS_VISIBLE,20,240,270,22,dlg,nullptr,nullptr,nullptr);
    CreateWindowW(L"BUTTON",L"Save",WS_CHILD|WS_VISIBLE|BS_DEFPUSHBUTTON,320,232,90,30,dlg,(HMENU)IDOK,nullptr,nullptr);
    MSG msg{}; while(IsWindow(dlg)&&GetMessageW(&msg,nullptr,0,0)>0) { if(msg.hwnd==dlg&&msg.message==WM_COMMAND&&LOWORD(msg.wParam)==IDOK) {
            auto get=[&](HWND h,double fallback){ wchar_t b[64]{}; GetWindowTextW(h,b,64); try{return std::stod(b);}catch(...){return fallback;} };
            std::lock_guard<std::mutex> lock(g_settingsMutex); g_settings.monitor=(UINT)std::max(0,(int)SendMessageW(monitor,CB_GETCURSEL,0,0)); gridIndex=(int)SendMessageW(grid,CB_GETCURSEL,0,0); g_settings.columns=gridIndex==1?18:gridIndex==2?16:21; g_settings.rows=gridIndex==1?7:gridIndex==2?8:6; g_settings.brightness=std::clamp(get(bright,100)/100.0,0.0,2.0); g_settings.gamma=std::clamp(get(gamma,1),0.3,3.0); g_settings.saturation=std::clamp(get(sat,1),0.0,2.0); g_settings.attack=std::clamp(get(attack,55)/1000.0,0.005,2.0); g_settings.release=std::clamp(get(rel,200)/1000.0,0.005,3.0); g_settings.fps=std::clamp((UINT)get(fps,30),28u,30u); save_settings(); DestroyWindow(dlg); break; } TranslateMessage(&msg); DispatchMessageW(&msg); }
    (void)status;
}

void show_menu() {
    HMENU menu=CreatePopupMenu(); AppendMenuW(menu,MF_STRING,1,L"Start"); AppendMenuW(menu,MF_STRING,2,L"Pause"); AppendMenuW(menu,MF_STRING,3,L"Stop"); AppendMenuW(menu,MF_STRING,4,L"Settings"); AppendMenuW(menu,MF_SEPARATOR,0,nullptr); AppendMenuW(menu,MF_STRING,5,L"Exit");
    POINT p{}; GetCursorPos(&p); SetForegroundWindow(g_hwnd); UINT cmd=TrackPopupMenu(menu,TPM_RETURNCMD|TPM_RIGHTBUTTON,p.x,p.y,0,g_hwnd,nullptr); DestroyMenu(menu);
    if(cmd==1)start(); else if(cmd==2)pause(); else if(cmd==3)stop(); else if(cmd==4)settings_dialog(); else if(cmd==5)PostMessageW(g_hwnd,WM_CLOSE,0,0);
}

LRESULT CALLBACK window_proc(HWND hwnd,UINT msg,WPARAM wp,LPARAM lp) {
    if(msg==kTrayMessage) { UINT event = g_tray.uVersion == NOTIFYICON_VERSION_4 ? HIWORD(lp) : (UINT)lp; if(event==WM_RBUTTONUP||event==WM_CONTEXTMENU)show_menu(); else if(event==WM_LBUTTONDBLCLK)settings_dialog(); return 0; }
    if(msg==WM_TIMER) { update_status(); return 0; }
    if(msg==WM_PAINT) { PAINTSTRUCT ps{}; HDC dc=BeginPaint(hwnd,&ps); RECT r{};GetClientRect(hwnd,&r); SetBkMode(dc,TRANSPARENT); std::wstring status; { std::lock_guard<std::mutex> lock(g_settingsMutex); status=g_status; } std::wstring text=status+L"\nUse Start below; the tray icon may be in the hidden icons menu."; DrawTextW(dc,text.c_str(),-1,&r,DT_CENTER|DT_VCENTER|DT_WORDBREAK); EndPaint(hwnd,&ps);return 0; }
    if(msg==WM_COMMAND) { switch(LOWORD(wp)) { case 10:start();break; case 11:pause();break; case 12:stop();break; case 13:settings_dialog();break; case 14:PostMessageW(hwnd,WM_CLOSE,0,0);break; } return 0; }
    if(msg==WM_CLOSE) { shutdown_threads(); Shell_NotifyIconW(NIM_DELETE,&g_tray); DestroyWindow(hwnd);return 0; }
    if(msg==WM_DESTROY) { PostQuitMessage(0);return 0; }
    return DefWindowProcW(hwnd,msg,wp,lp);
}
}

int WINAPI wWinMain(HINSTANCE instance,HINSTANCE,PWSTR,int show) {
    load_settings();
    WNDCLASSW wc{};wc.lpfnWndProc=window_proc;wc.hInstance=instance;wc.lpszClassName=kWindowClass;wc.hCursor=LoadCursor(nullptr,IDC_ARROW);RegisterClassW(&wc);
    g_hwnd=CreateWindowW(kWindowClass,L"Screen Sync",WS_OVERLAPPEDWINDOW,CW_USEDEFAULT,CW_USEDEFAULT,540,230,nullptr,nullptr,instance,nullptr);
    CreateWindowW(L"BUTTON",L"Start",WS_CHILD|WS_VISIBLE|BS_PUSHBUTTON,25,135,90,32,g_hwnd,(HMENU)10,instance,nullptr);
    CreateWindowW(L"BUTTON",L"Pause",WS_CHILD|WS_VISIBLE|BS_PUSHBUTTON,125,135,90,32,g_hwnd,(HMENU)11,instance,nullptr);
    CreateWindowW(L"BUTTON",L"Stop",WS_CHILD|WS_VISIBLE|BS_PUSHBUTTON,225,135,90,32,g_hwnd,(HMENU)12,instance,nullptr);
    CreateWindowW(L"BUTTON",L"Settings",WS_CHILD|WS_VISIBLE|BS_PUSHBUTTON,325,135,90,32,g_hwnd,(HMENU)13,instance,nullptr);
    CreateWindowW(L"BUTTON",L"Exit",WS_CHILD|WS_VISIBLE|BS_PUSHBUTTON,425,135,75,32,g_hwnd,(HMENU)14,instance,nullptr);
    ShowWindow(g_hwnd,SW_SHOW); UpdateWindow(g_hwnd); SetTimer(g_hwnd,kTimerId,500,nullptr);
    g_tray.cbSize=sizeof(g_tray);g_tray.hWnd=g_hwnd;g_tray.uID=1;g_tray.uFlags=NIF_MESSAGE|NIF_ICON|NIF_TIP;g_tray.uCallbackMessage=kTrayMessage;g_tray.hIcon=LoadIcon(nullptr,IDI_APPLICATION);wcscpy_s(g_tray.szTip,L"Screen Sync | Paused");Shell_NotifyIconW(NIM_ADD,&g_tray);g_tray.uVersion=NOTIFYICON_VERSION_4;Shell_NotifyIconW(NIM_SETVERSION,&g_tray);
    MSG msg{};while(GetMessageW(&msg,nullptr,0,0)>0){TranslateMessage(&msg);DispatchMessageW(&msg);}return 0;
}
