// SPDX-License-Identifier: GPL-2.0-or-later
// Offscreen D3D11.1 copy, preserve and repaint check. No access to the desktop.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11_1.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <vector>
using Microsoft::WRL::ComPtr;
#define OK(step) do { HRESULT hr = (step); if (FAILED(hr)) {printf("line %d HRESULT %08lx\n",__LINE__,(unsigned long)hr);return 2;} } while(0)
constexpr UINT width=256, height=64;
int main(int argc,char **argv) {
    bool use_warp=argc>1 && !strcmp(argv[1],"--warp");
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> start;
    ComPtr<ID3D11DeviceContext1> ctx;
    D3D_FEATURE_LEVEL level{};
    OK(D3D11CreateDevice(nullptr,use_warp?D3D_DRIVER_TYPE_WARP:D3D_DRIVER_TYPE_HARDWARE,nullptr,
                         D3D11_CREATE_DEVICE_BGRA_SUPPORT,nullptr,0,D3D11_SDK_VERSION,&device,&level,&start));
    OK(start.As(&ctx));
    D3D11_FEATURE_DATA_D3D11_OPTIONS caps{};
    OK(device->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS,&caps,sizeof(caps)));
    printf("driver %s, overlap %d, rectangle clears %d\n",use_warp?"WARP":"default",caps.CopyWithOverlap,caps.ClearView);
    if (!caps.CopyWithOverlap || !caps.ClearView) return 3;
    unsigned passes=0;
    for (auto fmt:{DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM}) {
        D3D11_TEXTURE2D_DESC d{};
        d.Width=width; d.Height=height; d.MipLevels=1; d.ArraySize=1; d.SampleDesc.Count=1;
        d.Format=fmt; d.Usage=D3D11_USAGE_DEFAULT; d.BindFlags=D3D11_BIND_RENDER_TARGET|D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> color, readback;
        ComPtr<ID3D11RenderTargetView> target;
        OK(device->CreateTexture2D(&d,nullptr,&color));
        OK(device->CreateRenderTargetView(color.Get(),nullptr,&target));
        d.BindFlags=0; d.CPUAccessFlags=D3D11_CPU_ACCESS_READ; d.Usage=D3D11_USAGE_STAGING;
        OK(device->CreateTexture2D(&d,nullptr,&readback));
        std::vector<uint32_t> original(width*height);
        for(unsigned j=0;j<original.size();j++) original[j]=0xff000000u | (j*0x12653u&0xffffffu);
        for (int dx:{-25,-3,0,3,25,90}) for(int dy:{-7,0,7}) {
            auto expected=original;
            ctx->UpdateSubresource(color.Get(),0,nullptr,original.data(),width*4,0);
            D3D11_BOX box{31,10,0,148,54,1};
            const UINT left=UINT(int(box.left)+dx), top=UINT(int(box.top)+dy);
            ctx->CopySubresourceRegion1(color.Get(),0,left,top,0,color.Get(),0,&box,0);
            for(UINT y=0;y<box.bottom-box.top;y++) {
                memcpy(&expected[(top+y)*width+left],&original[(box.top+y)*width+box.left],(box.right-box.left)*4);
            }
            // Updating one tile must preserve every other pixel.
            float green[4]={0,1,0,1};
            D3D11_RECT damage={182,11,200,42};
            ctx->ClearView(target.Get(),green,&damage,1);
            for(int y=damage.top;y<damage.bottom;y++)for(int x=damage.left;x<damage.right;x++)
                expected[y*width+x]=0xff00ff00;
            ctx->CopyResource(readback.Get(),color.Get());
            D3D11_MAPPED_SUBRESOURCE m{};
            OK(ctx->Map(readback.Get(),0,D3D11_MAP_READ,0,&m));
            unsigned wrong=0;
            for(UINT y=0;y<height;y++) {
                auto row=(const uint32_t*)((const uint8_t*)m.pData+y*m.RowPitch);
                for(UINT x=0;x<width;x++) wrong+=expected[y*width+x]!=row[x];
            }
            ctx->Unmap(readback.Get(),0);
            if(wrong){printf("Mismatch format %u delta %d %d: %u pixels\n",(unsigned)fmt,dx,dy,wrong);return 1;}
            passes++;
        }
    }
    printf("%u overlapping copy and partial clear cases passed, %u pixels\n",passes,passes*width*height);
    return 0;
}
