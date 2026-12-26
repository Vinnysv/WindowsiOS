// SPDX-License-Identifier: GPL-2.0-or-later
// Standard Windows APIs only. This client deliberately has no MetalBench link.
// Adapter names and aggregate capabilities are exported, never machine IDs,
// user names, LUIDs, UUIDs, serials, paths, or the contents of the screen.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shlobj.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_3.h>
#include <wrl/client.h>
#include <winhttp.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <cstddef>
#include <string>

namespace {
using Microsoft::WRL::ComPtr;
using std::string;
using std::to_string;
using std::wstring;
#ifdef __aarch64__
constexpr auto arch = L"arm64";
constexpr auto platform = "Windows ARM64 guest";
#else
constexpr auto arch = L"x64";
constexpr auto platform = "Windows x64 guest";
#endif
constexpr uint64_t MiB = 1ull << 20;
constexpr UINT W = 512, H = 256;
constexpr unsigned maxItems = 16;

struct Report {
    string bytes = "sample,metric,value,unit\n";
    void text(const string& key, const string& value) {
        bytes += "0," + key + "," + value + ",text\n";
    }
    void value(const string& key, uint64_t n, const string& unit="count") {
        bytes += "0," + key + "," + to_string(n) + "," + unit + "\n";
    }
};
template<class C, size_t N> string safeName(const C (&name)[N]) {
    string out;
    for (C c : name) {
        if (!c || out.size() == 120) break;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            (c > 0 && c < 127 && std::strchr(" ._-()/+", int(c)))) out += char(c);
        else out += '_';
    }
    if (out.empty()) return "Unknown adapter";
    if (out[0]=='-' || out[0]=='+' || out[0]==' ') out[0]='_';
    return out;
}
wstring wide(const string& s) { return wstring(s.begin(),s.end()); }

struct Device {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL level{};
    HRESULT open(IDXGIAdapter *adapter, bool warp) {
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
                                           D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
        const auto type = adapter ? D3D_DRIVER_TYPE_UNKNOWN :
                          warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE;
        return D3D11CreateDevice(adapter,type,nullptr,D3D11_CREATE_DEVICE_BGRA_SUPPORT,levels,
                                 ARRAYSIZE(levels),D3D11_SDK_VERSION,&dev,&level,&ctx);
    }
    unsigned version() const { return 10u * (unsigned(level)>>12) + ((unsigned(level)>>8)&15); }
};

bool software(const DXGI_ADAPTER_DESC1& d) {
    // The Basic Render Driver can report no software flag on a display-only VM.
    return (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) || (d.VendorId==0x1414 && d.DeviceId==0x008c);
}

struct Triangle {
    ComPtr<ID3DBlob> vs, ps;
    bool compile() {
        constexpr char source[] =
            "float4 vs(uint id: SV_VertexID): SV_POSITION {"
            "float2 pos[3]={float2(-.8,-.8),float2(0,.8),float2(.8,-.8)};"
            "return float4(pos[id],0,1);}"
            "float4 ps(): SV_Target {return float4(.125,.875,.5,1);}";
        return SUCCEEDED(D3DCompile(source,sizeof(source)-1,nullptr,nullptr,nullptr,"vs","vs_4_0",
                                    0,0,&vs,nullptr)) &&
               SUCCEEDED(D3DCompile(source,sizeof(source)-1,nullptr,nullptr,nullptr,"ps","ps_4_0",
                                    0,0,&ps,nullptr));
    }
    bool render(Device& gpu, HWND wnd, bool& presented) const {
        if (!vs || !ps) return false;
        ComPtr<ID3D11VertexShader> v;
        ComPtr<ID3D11PixelShader> p;
        auto *d = gpu.dev.Get();
        auto *c = gpu.ctx.Get();
        if (FAILED(d->CreateVertexShader(vs->GetBufferPointer(),vs->GetBufferSize(),nullptr,&v)) ||
            FAILED(d->CreatePixelShader(ps->GetBufferPointer(),ps->GetBufferSize(),nullptr,&p))) return false;
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width=W; desc.Height=H; desc.Format=DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.ArraySize=desc.MipLevels=desc.SampleDesc.Count=1;
        desc.BindFlags=D3D11_BIND_RENDER_TARGET;
        ComPtr<ID3D11Texture2D> target, readback;
        ComPtr<ID3D11RenderTargetView> view;
        if (FAILED(d->CreateTexture2D(&desc,nullptr,&target)) ||
            FAILED(d->CreateRenderTargetView(target.Get(),nullptr,&view))) return false;
        desc.Usage=D3D11_USAGE_STAGING; desc.CPUAccessFlags=D3D11_CPU_ACCESS_READ; desc.BindFlags=0;
        if (FAILED(d->CreateTexture2D(&desc,nullptr,&readback))) return false;
        const float clear[] = {0,0,0,1};
        D3D11_VIEWPORT viewport{0,0,float(W),float(H),0,1};
        c->ClearRenderTargetView(view.Get(),clear);
        c->OMSetRenderTargets(1,view.GetAddressOf(),nullptr);
        c->RSSetViewports(1,&viewport);
        c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        c->VSSetShader(v.Get(),nullptr,0);
        c->PSSetShader(p.Get(),nullptr,0);
        c->Draw(3,0);
        c->OMSetRenderTargets(0,nullptr,nullptr);
        c->CopyResource(readback.Get(),target.Get());
        D3D11_MAPPED_SUBRESOURCE mapping{};
        if (FAILED(c->Map(readback.Get(),0,D3D11_MAP_READ,0,&mapping))) return false;
        const auto *a = static_cast<const uint8_t*>(mapping.pData);
        const auto *b = a + (H/2)*mapping.RowPitch + W/2*4;
        bool correct = !a[0] && !a[1] && !a[2] && a[3]==255 &&
                       b[0]>=127 && b[0]<=128 && b[1]>=222 && b[1]<=224 &&
                       b[2]>=31 && b[2]<=33 && b[3]==255;
        c->Unmap(readback.Get(),0);
        if (!correct || !wnd) return correct;
        ComPtr<IDXGIDevice> dx;
        ComPtr<IDXGIAdapter> adapter;
        ComPtr<IDXGIFactory2> factory;
        ComPtr<IDXGISwapChain1> chain;
        ComPtr<ID3D11Texture2D> frame;
        DXGI_SWAP_CHAIN_DESC1 sc{};
        sc.Width=W; sc.Height=H; sc.Format=desc.Format; sc.SampleDesc.Count=1;
        sc.BufferCount=2; sc.BufferUsage=DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sc.SwapEffect=DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        if (SUCCEEDED(gpu.dev.As(&dx)) && SUCCEEDED(dx->GetAdapter(&adapter)) &&
            SUCCEEDED(adapter->GetParent(IID_PPV_ARGS(&factory))) &&
            SUCCEEDED(factory->CreateSwapChainForHwnd(d,wnd,&sc,nullptr,nullptr,&chain)) &&
            SUCCEEDED(chain->GetBuffer(0,IID_PPV_ARGS(&frame)))) {
            c->CopyResource(frame.Get(),target.Get());
            presented=chain->Present(1,0)==S_OK;
        }
        return correct;
    }
};

void displays(Report& r) {
    unsigned n=0;
    for (DWORD i=0;n<maxItems;i++) {
        DISPLAY_DEVICEW item{}; item.cb=sizeof(item);
        if (!EnumDisplayDevicesW(nullptr,i,&item,0)) break;
        if (!(item.StateFlags&DISPLAY_DEVICE_ATTACHED_TO_DESKTOP)) continue;
        DEVMODEW mode{}; mode.dmSize=sizeof(mode);
        if (!EnumDisplaySettingsW(item.DeviceName,ENUM_CURRENT_SETTINGS,&mode)) continue;
        string key="display_"+to_string(n++)+"_";
        r.value(key+"width",mode.dmPelsWidth,"px");
        r.value(key+"height",mode.dmPelsHeight,"px");
        r.value(key+"hz",mode.dmDisplayFrequency,"Hz");
        r.value(key+"primary",!!(item.StateFlags&DISPLAY_DEVICE_PRIMARY_DEVICE),"bool");
    }
    r.value("display_count",n);
}

void adapters(Report& r, const Triangle& probe) {
    ComPtr<IDXGIFactory1> factory;
    unsigned n=0;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        while (n<maxItems) {
            ComPtr<IDXGIAdapter1> adapter;
            if (FAILED(factory->EnumAdapters1(n,&adapter))) break;
            DXGI_ADAPTER_DESC1 desc{};
            if (FAILED(adapter->GetDesc1(&desc))) break;
            const auto key="dxgi_"+to_string(n++)+"_";
            r.text(key+"name",safeName(desc.Description));
            r.value(key+"software",software(desc),"bool");
            r.value(key+"dedicated",desc.DedicatedVideoMemory/MiB,"MiB");
            r.value(key+"shared",desc.SharedSystemMemory/MiB,"MiB");
            unsigned outputs=0;
            while (outputs<maxItems) {
                ComPtr<IDXGIOutput> output;
                if (FAILED(adapter->EnumOutputs(outputs,&output))) break;
                ++outputs;
            }
            r.value(key+"outputs",outputs);
            Device gpu;
            HRESULT hr=gpu.open(adapter.Get(),false);
            r.value(key+"hr",uint32_t(hr),"code");
            if (SUCCEEDED(hr)) {
                bool unused=false;
                r.value(key+"feature_level",gpu.version(),"version");
                r.value(key+"triangle_ok",probe.render(gpu,nullptr,unused),"bool");
            }
        }
    }
    r.value("dxgi_count",n);
}

// Minimal 64-bit Vulkan ABI, loaded only from System32. Querying the loader
// alone cannot establish a usable GPU. Report each physical device's API.
namespace vk {
struct InstanceInfo {
    uint32_t type; const void* next; uint32_t flags; const void* app;
    uint32_t layers; const char* const* layerNames;
    uint32_t extensions; const char* const* extensionNames;
};
// Only use the stable prefix of VkPhysicalDeviceProperties. Reserve more
// than its complete 824-byte 64-bit size for all remaining fields.
struct alignas(8) Properties {
    uint32_t api,driver,vendor,device,type;
    char name[256];
    uint8_t padding[1024];
};
static_assert(sizeof(InstanceInfo)==64 && offsetof(Properties,name)==20 && sizeof(Properties)>=824);
template<class F> F lookup(HMODULE lib,const char *name) {
    auto symbol=GetProcAddress(lib,name);
    F function{};
    static_assert(sizeof(symbol)==sizeof(function));
    std::memcpy(&function,&symbol,sizeof(symbol));
    return function;
}
unsigned scan(Report& r,HMODULE lib){
    auto version=lookup<int(WINAPI*)(uint32_t*)>(lib,"vkEnumerateInstanceVersion");
    auto create=lookup<int(WINAPI*)(const InstanceInfo*,const void*,void**)>(lib,"vkCreateInstance");
    auto enumerate=lookup<int(WINAPI*)(void*,uint32_t*,void**)>(lib,"vkEnumeratePhysicalDevices");
    auto describe=lookup<void(WINAPI*)(void*,Properties*)>(lib,"vkGetPhysicalDeviceProperties");
    auto destroy=lookup<void(WINAPI*)(void*,const void*)>(lib,"vkDestroyInstance");
    if (!create||!enumerate||!describe||!destroy) return 0;
    uint32_t api=1u<<22;
    if (!version || !version(&api)) r.value("vk_loader_version",api,"version");
    InstanceInfo info{};info.type=1;
    void* instance=nullptr;
    if (create(&info,nullptr,&instance)!=0 || !instance) return 0;
    std::array<void*,maxItems> devs{};
    uint32_t n=uint32_t(devs.size());
    int code=enumerate(instance,&n,devs.data());
    if ((code!=0 && code!=5) || n>maxItems) n=0;
    for(unsigned i=0;i<n;i++){
        Properties props{};
        describe(devs[i],&props);
        string key="vk_"+to_string(i)+"_";
        r.text(key+"name",safeName(props.name));
        r.value(key+"api",props.api,"version");
        r.value(key+"type",props.type,"code");
    }
    destroy(instance,nullptr);
    return n;
}
unsigned probe(Report& r) {
    auto lib=LoadLibraryExW(L"vulkan-1.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
    r.value("vk_loader",lib!=nullptr,"bool");
    unsigned n=0;
    if (lib) {
        n=scan(r,lib);
        FreeLibrary(lib);
    }
    r.value("vk_count",n);
    return n;
}
} // namespace vk

void memory(Report& r){
    MEMORYSTATUSEX s{};s.dwLength=sizeof(s);
    if (GlobalMemoryStatusEx(&s)) {
        r.value("ram_total",s.ullTotalPhys/MiB,"MiB");
        r.value("ram_available",s.ullAvailPhys/MiB,"MiB");
    }
    wchar_t dir[MAX_PATH]; ULARGE_INTEGER free{};
    UINT n=GetWindowsDirectoryW(dir,MAX_PATH);
    if (n && n<MAX_PATH && GetDiskFreeSpaceExW(dir,&free,nullptr,nullptr))
        r.value("disk_free",free.QuadPart/MiB,"MiB");
}

bool save(const wstring& name,const string& body) {
    wchar_t dir[MAX_PATH]{};
    if (FAILED(SHGetFolderPathW(nullptr,CSIDL_PERSONAL,nullptr,0,dir)))return false;
    HANDLE f=CreateFileW((wstring(dir)+L"\\"+name).c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,
                         FILE_ATTRIBUTE_NORMAL,nullptr);
    if (f==INVALID_HANDLE_VALUE) return false;
    DWORD bytes=0;
    bool ok=WriteFile(f,body.data(),DWORD(body.size()),&bytes,nullptr)&&bytes==body.size();
    return CloseHandle(f)&&ok;
}
bool share(const wstring& name,const string& body) {
    auto s=WinHttpOpen(L"AdapterProbe/1",WINHTTP_ACCESS_TYPE_NO_PROXY,nullptr,nullptr,0);
    if(!s)return false;
    WinHttpSetTimeouts(s,2000,2000,3000,3000);
    auto c=WinHttpConnect(s,L"10.0.2.4",80,0);
    auto q=c?WinHttpOpenRequest(c,L"PUT",(L"/"+name).c_str(),nullptr,nullptr,nullptr,0):nullptr;
    DWORD disable=WINHTTP_DISABLE_REDIRECTS|WINHTTP_DISABLE_COOKIES,code=0,len=sizeof(code);
    bool sent=q&&WinHttpSetOption(q,WINHTTP_OPTION_DISABLE_FEATURE,&disable,sizeof(disable))
       &&WinHttpSendRequest(q,L"If-None-Match: *\r\n",DWORD(-1),const_cast<char*>(body.data()),
                            DWORD(body.size()),DWORD(body.size()),0)
       &&WinHttpReceiveResponse(q,nullptr)
       &&WinHttpQueryHeaders(q,WINHTTP_QUERY_STATUS_CODE|WINHTTP_QUERY_FLAG_NUMBER,
                             nullptr,&code,&len,nullptr)&&code==201;
    if(q)WinHttpCloseHandle(q);
    if(c)WinHttpCloseHandle(c);
    WinHttpCloseHandle(s);
    return sent;
}

HWND window(HINSTANCE instance) {
    SetProcessDPIAware();
    WNDCLASSW wc{};wc.hInstance=instance;wc.lpfnWndProc=DefWindowProcW;
    wc.hCursor=LoadCursorW(nullptr,MAKEINTRESOURCEW(32512));
    wc.hbrBackground=(HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName=L"GPUAdapterProbe";
    if(!RegisterClassW(&wc))return nullptr;
    constexpr DWORD style=WS_CAPTION;
    RECT rect{0,0,W,H};
    AdjustWindowRect(&rect,style,FALSE);
    const int w=rect.right-rect.left,h=rect.bottom-rect.top;
    HWND wnd=CreateWindowW(wc.lpszClassName,L"Checking Windows graphics...",style,
        std::max(0,(GetSystemMetrics(SM_CXSCREEN)-w)/2),std::max(0,(GetSystemMetrics(SM_CYSCREEN)-h)/2),
        w,h,nullptr,nullptr,instance,nullptr);
    if(wnd){ShowWindow(wnd,SW_SHOW);UpdateWindow(wnd);}
    return wnd;
}
} // namespace

int WINAPI wWinMain(HINSTANCE instance,HINSTANCE,PWSTR args,int){
    using namespace std::chrono;
    const bool smoke=std::wcscmp(args,L"--smoke")==0;
    if(*args && !smoke)return 2;
    const auto start=steady_clock::now();
    HWND wnd=smoke?nullptr:window(instance);
    Report report;
    report.text("benchmark","Adapter-1");report.text("platform",platform);
    memory(report);displays(report);
    Triangle triangle;
    bool compiled=triangle.compile();
    Device gpu;
    HRESULT hr=gpu.open(nullptr,smoke);
    report.value("default_hr",uint32_t(hr),"code");
    string adapterName="Unknown adapter";
    bool soft=false,known=false,rendered=false,presented=false;
    if (SUCCEEDED(hr)) {
        ComPtr<IDXGIDevice> dx;
        ComPtr<IDXGIAdapter> adapter;
        ComPtr<IDXGIAdapter1> one;
        DXGI_ADAPTER_DESC1 d{};
        if (SUCCEEDED(gpu.dev.As(&dx)) && SUCCEEDED(dx->GetAdapter(&adapter)) &&
            SUCCEEDED(adapter.As(&one)) && SUCCEEDED(one->GetDesc1(&d))) {
            soft=software(d);known=true;adapterName=safeName(d.Description);
            report.text("default_adapter",adapterName);
            report.value("default_software",soft,"bool");
        }
        report.value("default_feature_level",gpu.version(),"version");
        rendered=compiled && triangle.render(gpu,wnd,presented);
    }
    if(smoke)return rendered && known && soft ? 0 : 1;
    report.value("default_triangle_ok",rendered,"bool");
    report.value("default_present_ok",presented,"bool");
    adapters(report,triangle);
    unsigned vkCount=vk::probe(report);
    report.value("suite_elapsed",duration_cast<milliseconds>(steady_clock::now()-start).count(),"ms");
    report.value("failed_checks",unsigned(!rendered)+unsigned(!presented));
    const auto ms=duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
    const auto name=L"Adapter-"+std::to_wstring(ms)+L"-"+arch+L".csv";
    const bool local=save(name,report.bytes);
    const bool sent=share(name,report.bytes);
    if(wnd)DestroyWindow(wnd);
    wstring text=wide(adapterName)+L"\n";
    text+=!known?L"Adapter type unknown":soft?L"Software renderer":L"Driver adapter";
    text+=L"\nD3D11 triangle readback  ";text+=rendered?L"PASS":L"FAILED";
    text+=L"\nWindow presentation  ";text+=presented?L"PASS":L"FAILED";
    text+=L"\nVulkan devices found  "+std::to_wstring(vkCount);
    text+=sent?L"\n\nSaved in Windows iOS Shared Files":local?L"\n\nSaved in Documents only":L"\n\nReport could not be saved";
    MessageBoxW(nullptr,text.c_str(),(wstring(L"Windows graphics / ")+arch).c_str(),
                MB_OK|((!rendered||!presented||soft||!known||!sent)?MB_ICONWARNING:MB_ICONINFORMATION));
    return (local || sent) && rendered && presented ? 0 : 1;
}
