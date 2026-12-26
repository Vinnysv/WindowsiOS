// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <d3d11.h>
#include <dxgi1_3.h>
#include <wrl/client.h>
#include "scene.hpp"
#include "graphics.inc"

namespace gfx {
using Microsoft::WRL::ComPtr;
inline string utf8(const wchar_t* s){
    int n=WideCharToMultiByte(CP_UTF8,0,s,-1,nullptr,0,nullptr,nullptr);
    if(n<=1)return {};
    string r(n,0);WideCharToMultiByte(CP_UTF8,0,s,-1,r.data(),n,nullptr,nullptr);
    r.pop_back();return r;
}
inline void ok(HRESULT hr,const char *at){
    if(FAILED(hr)){
        char text[192];std::snprintf(text,sizeof(text),"%s (0x%08x)",at,(unsigned)hr);
        throw std::runtime_error(text);
    }
}
struct D3D {
    Data data;
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<IDXGIFactory2> factory;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11ComputeShader> cs;
    ComPtr<ID3D11InputLayout> layout;
    ComPtr<ID3D11Buffer> vertices[3],paramsBuffer,input,output;
    ComPtr<ID3D11ShaderResourceView> texView,inputView;
    ComPtr<ID3D11UnorderedAccessView> outputView;
    ComPtr<ID3D11SamplerState> sampler;
    ComPtr<ID3D11Texture2D> color[2],tex,upload;
    ComPtr<ID3D11RenderTargetView> rtv[2];
    ComPtr<ID3D11DepthStencilView> depth[2];
    ComPtr<ID3D11RasterizerState> raster;
    ComPtr<ID3D11BlendState> alpha;
    ComPtr<ID3D11Query> finished;
    D3D_FEATURE_LEVEL level{};
    string adapter;
    bool software=false;
    ComPtr<ID3D11Buffer> buffer(const void* initial,UINT bytes,UINT bind,bool structured=false){
        D3D11_BUFFER_DESC d{};d.ByteWidth=bytes;d.BindFlags=bind;
        if(structured){d.StructureByteStride=sizeof(V4);d.MiscFlags=D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;}
        D3D11_SUBRESOURCE_DATA s{initial,0,0};
        ComPtr<ID3D11Buffer> b;ok(dev->CreateBuffer(&d,initial?&s:nullptr,&b),"CreateBuffer");return b;
    }
    ComPtr<ID3D11Texture2D> image(unsigned w,unsigned h,DXGI_FORMAT fmt,UINT flags){
        D3D11_TEXTURE2D_DESC d{};
        d.Width=w;d.Height=h;d.MipLevels=d.ArraySize=d.SampleDesc.Count=1;
        d.Format=fmt;d.BindFlags=flags;
        ComPtr<ID3D11Texture2D> t;ok(dev->CreateTexture2D(&d,nullptr,&t),"CreateTexture2D");return t;
    }
    explicit D3D(Report& r,bool warp){
        auto create=[&](D3D_DRIVER_TYPE type){
            return D3D11CreateDevice(nullptr,type,nullptr,D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                     nullptr,0,D3D11_SDK_VERSION,&dev,&level,&ctx);
        };
        if(!warp) {
            HRESULT hr=create(D3D_DRIVER_TYPE_HARDWARE);
            warp=FAILED(hr);r.info("default_device",warp?"failed":"available");
        }
        if(warp)ok(create(D3D_DRIVER_TYPE_WARP),"WARP");
        ComPtr<IDXGIDevice1> dx;ok(dev.As(&dx),"DXGI");
        ComPtr<IDXGIAdapter> base;ok(dx->GetAdapter(&base),"GetAdapter");
        ComPtr<IDXGIAdapter1> ad;ok(base.As(&ad),"DXGI adapter");
        DXGI_ADAPTER_DESC1 desc{};ok(ad->GetDesc1(&desc),"Adapter description");
        adapter=utf8(desc.Description);
        software=warp||(desc.Flags&DXGI_ADAPTER_FLAG_SOFTWARE)||(desc.VendorId==0x1414&&desc.DeviceId==0x8c);
        r.info("adapter",adapter);
        r.info("device_mode",warp?"WARP":software?"Software adapter":"Default adapter");
        r.num("software_flag",!!(desc.Flags&DXGI_ADAPTER_FLAG_SOFTWARE),"bool");
        r.num("vendor",desc.VendorId,"id");r.num("device",desc.DeviceId,"id");
        r.num("dedicated_reported",double(desc.DedicatedVideoMemory)/1048576.,"MiB");
        r.num("shared_reported",double(desc.SharedSystemMemory)/1048576.,"MiB");
        char fl[16];std::snprintf(fl,sizeof(fl),"%u.%u",unsigned(level)>>12,(unsigned(level)>>8)&15u);
        r.info("feature_level",fl);
        if(level<D3D_FEATURE_LEVEL_10_0)throw std::runtime_error("Requires feature level 10.0");
        ok(ad->GetParent(IID_PPV_ARGS(&factory)),"Factory");
        dx->SetMaximumFrameLatency(1);
        ok(dev->CreateVertexShader(vsCode,sizeof(vsCode),nullptr,&vs),"Vertex shader");
        ok(dev->CreatePixelShader(psCode,sizeof(psCode),nullptr,&ps),"Pixel shader");
        D3D11_INPUT_ELEMENT_DESC fields[]={
            {"POSITION",0,DXGI_FORMAT_R32G32B32A32_FLOAT,0,0,D3D11_INPUT_PER_VERTEX_DATA,0},
            {"NORMAL",0,DXGI_FORMAT_R32G32B32A32_FLOAT,0,16,D3D11_INPUT_PER_VERTEX_DATA,0},
            {"COLOR",0,DXGI_FORMAT_R32G32B32A32_FLOAT,0,32,D3D11_INPUT_PER_VERTEX_DATA,0}};
        ok(dev->CreateInputLayout(fields,3,vsCode,sizeof(vsCode),&layout),"Input layout");
        if(level>=D3D_FEATURE_LEVEL_11_0){
            ok(dev->CreateComputeShader(simulateCode,sizeof(simulateCode),nullptr,&cs),"Compute shader");
            input=buffer(data.states.data(),sizeof(V4)*cells,D3D11_BIND_SHADER_RESOURCE,true);
            output=buffer(nullptr,sizeof(V4)*cells,D3D11_BIND_UNORDERED_ACCESS,true);
            ok(dev->CreateShaderResourceView(input.Get(),nullptr,&inputView),"Compute input");
            ok(dev->CreateUnorderedAccessView(output.Get(),nullptr,&outputView),"Compute output");
        }
        r.info("compute_support",cs?"SM 5.0":"Unavailable");
        paramsBuffer=buffer(nullptr,sizeof(V4),D3D11_BIND_CONSTANT_BUFFER);
        int index=0;
        for(auto v:{&data.scroll,&data.city,&data.fill})
            vertices[index++]=buffer(v->data(),UINT(v->size()*sizeof(Vertex)),D3D11_BIND_VERTEX_BUFFER);
        tex=image(side,side,DXGI_FORMAT_R8G8B8A8_UNORM,D3D11_BIND_SHADER_RESOURCE);
        upload=image(side,side,DXGI_FORMAT_R8G8B8A8_UNORM,D3D11_BIND_SHADER_RESOURCE);
        ctx->UpdateSubresource(tex.Get(),0,nullptr,data.pixels.data(),4*side,0);
        ok(dev->CreateShaderResourceView(tex.Get(),nullptr,&texView),"Texture view");
        for(int i=0;i<2;i++){
            color[i]=image(640u<<i,360u<<i,DXGI_FORMAT_B8G8R8A8_UNORM,D3D11_BIND_RENDER_TARGET);
            ok(dev->CreateRenderTargetView(color[i].Get(),nullptr,&rtv[i]),"Render target");
            auto z=image(640u<<i,360u<<i,DXGI_FORMAT_D32_FLOAT,D3D11_BIND_DEPTH_STENCIL);
            ok(dev->CreateDepthStencilView(z.Get(),nullptr,&depth[i]),"Depth surface");
        }
        D3D11_RASTERIZER_DESC rs{};rs.FillMode=D3D11_FILL_SOLID;rs.CullMode=D3D11_CULL_NONE;rs.DepthClipEnable=TRUE;
        ok(dev->CreateRasterizerState(&rs,&raster),"Rasterizer");
        D3D11_BLEND_DESC blend{};
        auto& a=blend.RenderTarget[0];
        a.BlendEnable=TRUE;a.SrcBlend=D3D11_BLEND_SRC_ALPHA;a.DestBlend=D3D11_BLEND_INV_SRC_ALPHA;a.BlendOp=D3D11_BLEND_OP_ADD;
        a.SrcBlendAlpha=D3D11_BLEND_ONE;a.DestBlendAlpha=D3D11_BLEND_INV_SRC_ALPHA;a.BlendOpAlpha=D3D11_BLEND_OP_ADD;
        a.RenderTargetWriteMask=D3D11_COLOR_WRITE_ENABLE_ALL;
        ok(dev->CreateBlendState(&blend,&alpha),"Blend state");
        D3D11_SAMPLER_DESC sd{};sd.Filter=D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU=sd.AddressV=sd.AddressW=D3D11_TEXTURE_ADDRESS_CLAMP;sd.MaxLOD=D3D11_FLOAT32_MAX;
        sd.ComparisonFunc=D3D11_COMPARISON_NEVER;sd.MaxAnisotropy=1;
        ok(dev->CreateSamplerState(&sd,&sampler),"Sampler");
        D3D11_QUERY_DESC q{D3D11_QUERY_EVENT,0};ok(dev->CreateQuery(&q,&finished),"Completion query");
    }
    void finish(){
        ctx->End(finished.Get());ctx->Flush();
        double deadline=now()+5;
        for(;;){
            HRESULT hr=ctx->GetData(finished.Get(),nullptr,0,D3D11_ASYNC_GETDATA_DONOTFLUSH);
            ok(hr,"Render completion");
            if(hr==S_OK)return;
            if(now()>deadline)throw std::runtime_error("Render timeout");
            SwitchToThread();
        }
    }
    void encode(Job j,unsigned frame,ID3D11RenderTargetView *screen=nullptr){
        if(j==Upload){ctx->UpdateSubresource(upload.Get(),0,nullptr,data.pixels.data(),side*4,0);return;}
        if(j==Compute){
            ctx->CSSetShader(cs.Get(),nullptr,0);
            ctx->CSSetShaderResources(0,1,inputView.GetAddressOf());
            ctx->CSSetUnorderedAccessViews(0,1,outputView.GetAddressOf(),nullptr);
            ctx->Dispatch(cells/64,1,1);
            return;
        }
        bool world=j==City||j==HD||j==Calls; int hd=j==HD||j==Fill;
        auto dest=screen?screen:rtv[hd].Get();
        auto z=world?depth[hd].Get():nullptr;
        ctx->OMSetRenderTargets(1,&dest,z);
        FLOAT bg[]={.035f,.064f,.115f,1};
        ctx->ClearRenderTargetView(dest,bg);
        if(world)ctx->ClearDepthStencilView(z,D3D11_CLEAR_DEPTH,1,0);
        ctx->OMSetBlendState(world?nullptr:alpha.Get(),nullptr,~0u);
        D3D11_VIEWPORT view{0,0,float(scenes[j].width),float(scenes[j].height),0,1};
        ctx->RSSetViewports(1,&view);ctx->RSSetState(raster.Get());
        UINT stride=sizeof(Vertex),off=0;
        ctx->IASetInputLayout(layout.Get());
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->IASetVertexBuffers(0,1,vertices[world?1:j==Scroll?0:2].GetAddressOf(),&stride,&off);
        ctx->VSSetShader(vs.Get(),nullptr,0);ctx->PSSetShader(ps.Get(),nullptr,0);
        auto t=params(j,frame);ctx->UpdateSubresource(paramsBuffer.Get(),0,nullptr,&t,0,0);
        ctx->VSSetConstantBuffers(0,1,paramsBuffer.GetAddressOf());
        ctx->PSSetShaderResources(0,1,texView.GetAddressOf());ctx->PSSetSamplers(0,1,sampler.GetAddressOf());
        UINT step=j==Calls?36u:(world?data.city.size():j==Scroll?data.scroll.size():data.fill.size());
        for(unsigned k=0;k<(j==Calls?towers:1);k++)ctx->Draw(step,k*step);
    }
    void validate(Job j){
        encode(j,0);finish();
        if(j==Compute){
            D3D11_BUFFER_DESC d{};d.ByteWidth=cells*sizeof(V4);d.Usage=D3D11_USAGE_STAGING;d.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
            ComPtr<ID3D11Buffer> copy;ok(dev->CreateBuffer(&d,nullptr,&copy),"Compute readback");
            ctx->CopyResource(copy.Get(),output.Get());
            D3D11_MAPPED_SUBRESOURCE m{};ok(ctx->Map(copy.Get(),0,D3D11_MAP_READ,0,&m),"Map compute");
            bool good=true;
            for(unsigned k=0;k<cells;k+=181){
                auto a=iterate(data.states[k]),b=((V4*)m.pData)[k];
                good&=fabs(a.x-b.x)+fabs(a.y-b.y)+fabs(a.z-b.z)+fabs(a.w-b.w)<.001;
            }
            ctx->Unmap(copy.Get(),0);
            if(!good)throw std::runtime_error("Compute result mismatch");
            return;
        }
        auto original=j==Upload?upload.Get():color[j==HD||j==Fill].Get();
        D3D11_TEXTURE2D_DESC d{};original->GetDesc(&d);
        d.BindFlags=0;d.Usage=D3D11_USAGE_STAGING;d.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> copy;ok(dev->CreateTexture2D(&d,nullptr,&copy),"Texture readback");
        ctx->CopyResource(copy.Get(),original);
        D3D11_MAPPED_SUBRESOURCE m{};ok(ctx->Map(copy.Get(),0,D3D11_MAP_READ,0,&m),"Map texture");
        unsigned changes=0;bool good=true;
        for(UINT y=0;y<d.Height;y++){
            auto row=(unsigned*)((unsigned char*)m.pData+y*m.RowPitch);
            if(j==Upload)good&=memcmp(row,data.pixels.data()+side*y,4*side)==0;
            else for(UINT x=0;x<d.Width;x+=43)changes+=row[x]!=*(unsigned*)m.pData;
        }
        ctx->Unmap(copy.Get(),0);
        if(!good || (j!=Upload&&changes<=8))throw std::runtime_error("Invalid rendered pixels");
    }
};
} // namespace gfx
