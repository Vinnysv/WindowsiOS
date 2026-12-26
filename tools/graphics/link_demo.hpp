// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "link_scene.hpp"
#include "link_content.hpp"
#include <windows.h>
#include <windowsx.h>
#include <atomic>
#include <exception>
#include <memory>
#include <mutex>
#include <thread>

namespace linkgpu {
namespace interactive {

// The window thread owns all UI and gesture state. A single worker owns
// the transport until the demo ends, with at most one draw in flight.
struct View {
    static constexpr UINT changed = WM_APP + 213;
    static constexpr int bar = 53;
    static constexpr const wchar_t *property = L"WindowsIOS.MetalBench.View";
    HWND wnd;
    WNDPROC previous{};
    LONG_PTR style{};
    RECT original{};
    bool fullscreen=false, down=false, dragged=false;
    int x=0,y=0;
    std::atomic<bool> stop{false}, ended{false};
    std::exception_ptr failure;
    std::mutex lock;
    bool world=true, play=true, direct=false;
    float angle=-.16f, pan=0;
    struct Image {
        uint32_t w,h;
        std::vector<uint8_t> pixels;
    };
    std::shared_ptr<Image> current;
    explicit View(HWND w):wnd(w) {}

    void set_fullscreen(bool enable) {
        if(enable==fullscreen || !IsWindow(wnd))return;
        fullscreen=enable;
        // Keep touches inside the guest client while the native preview
        // replaces its image. The iOS exit badge restores the window.
        RECT rect=original;
        if(enable){
            MONITORINFO monitor{};
            monitor.cbSize=sizeof(monitor);
            if(GetMonitorInfoW(MonitorFromWindow(wnd,MONITOR_DEFAULTTONEAREST),&monitor))
                rect=monitor.rcMonitor;
        }
        SetWindowLongPtrW(wnd,GWL_STYLE,enable ? (style & ~WS_OVERLAPPEDWINDOW)|WS_POPUP : style);
        SetWindowPos(wnd,nullptr,rect.left,rect.top,rect.right-rect.left,rect.bottom-rect.top,
                     SWP_NOZORDER|SWP_NOACTIVATE|SWP_FRAMECHANGED);
    }

    void paint(){
        PAINTSTRUCT ps{};
        HDC dc=BeginPaint(wnd,&ps);
        RECT rc{};GetClientRect(wnd,&rc);
        auto background=CreateSolidBrush(RGB(7,18,30));
        auto active=CreateSolidBrush(RGB(96,235,195));
        auto idle=CreateSolidBrush(RGB(27,50,73));
        bool worldMode, playing;
        std::shared_ptr<Image> image;
        {
            std::lock_guard<std::mutex> g(lock);
            image=current;
            worldMode=world;
            playing=play;
        }
        int height=std::max(1L,rc.bottom-bar);
        SetBkMode(dc,TRANSPARENT);
        SetTextColor(dc,RGB(230,243,255));
        auto old=SelectObject(dc,GetStockObject(DEFAULT_GUI_FONT));
        if(image){
            BITMAPINFO info{};
            auto& h=info.bmiHeader;
            h.biSize=sizeof(h);h.biWidth=LONG(image->w);h.biHeight=-LONG(image->h);
            h.biPlanes=1;h.biBitCount=32;h.biCompression=BI_RGB;
            int width=std::min<int>(rc.right,height*16/9);
            RECT box{(rc.right-width)/2,0,(rc.right+width)/2,height};
            RECT left{0,0,box.left,height},right{box.right,0,rc.right,height};
            FillRect(dc,&left,background);FillRect(dc,&right,background);
            SetStretchBltMode(dc,COLORONCOLOR);
            StretchDIBits(dc,box.left,0,width,height,0,0,h.biWidth,-h.biHeight,
                          image->pixels.data(),&info,DIB_RGB_COLORS,SRCCOPY);
        }else {
            FillRect(dc,&rc,background);
            DrawTextW(dc,fullscreen ? L"Metal preview active" : L"Preparing Metal scenes…",
                      -1,&rc,DT_CENTER|DT_VCENTER|DT_SINGLELINE);
        }
        if(!fullscreen){
            RECT footer{0,height,rc.right,rc.bottom};
            FillRect(dc,&footer,background);
            const wchar_t* titles[]={L"3D  /  Orbit",L"2D  /  Panorama",playing?L"Pause":L"Play",L"Done"};
            for(int i=0;i<4;i++){
                RECT b{rc.right*i/4+4,height+4,rc.right*(i+1)/4-4,rc.bottom-4};
                bool chosen=i==(worldMode?0:1);
                FillRect(dc,&b,chosen?active:idle);
                SetTextColor(dc,chosen?RGB(10,27,45):RGB(230,243,255));
                DrawTextW(dc,titles[i],-1,&b,DT_CENTER|DT_VCENTER|DT_SINGLELINE);
            }
        }
        SelectObject(dc,old);
        DeleteObject(background);DeleteObject(active);DeleteObject(idle);
        EndPaint(wnd,&ps);
    }

    LRESULT event(UINT msg, WPARAM wp, LPARAM lp){
        switch(msg){
        case WM_CLOSE: stop=true;return 0;
        case WM_ACTIVATE: if(LOWORD(wp)==WA_INACTIVE)stop=true;break;
        case WM_KILLFOCUS: case WM_DESTROY: stop=true;break;
        case WM_SIZE: if(wp==SIZE_MINIMIZED)stop=true;break;
        case WM_ERASEBKGND:return 1;
        case WM_PAINT:paint();return 0;
        case changed:{
            bool show;
            {std::lock_guard<std::mutex> g(lock);show=direct;}
            if(!stop)set_fullscreen(show);
            InvalidateRect(wnd,nullptr,FALSE);
            return 0;
        }
        case WM_KEYDOWN:{
            std::lock_guard<std::mutex> g(lock);
            if(wp==VK_ESCAPE)stop=true;
            if(wp=='2'||wp=='3')world=wp=='3';
            if(wp==VK_SPACE)play=!play;
            InvalidateRect(wnd,nullptr,FALSE);
            return 0;
        }
        case WM_LBUTTONDOWN:{
            RECT rc{};GetClientRect(wnd,&rc);
            x=GET_X_LPARAM(lp);y=GET_Y_LPARAM(lp);
            if(!fullscreen && y>=rc.bottom-bar && rc.right>0){
                std::lock_guard<std::mutex> g(lock);
                switch(x*4/rc.right){
                case 0:world=true;break;
                case 1:world=false;break;
                case 2:play=!play;break;
                case 3:stop=true;break;
                }
                InvalidateRect(wnd,nullptr,FALSE);return 0;
            }
            down=true;dragged=false;SetCapture(wnd);return 0;
        }
        case WM_MOUSEMOVE:
            if(down){
                int u=GET_X_LPARAM(lp),v=GET_Y_LPARAM(lp);
                if(!dragged && std::abs(u-x)+std::abs(v-y)<4)return 0;
                std::lock_guard<std::mutex> g(lock);
                dragged=true;
                if(world)angle+=(u-x)*.012f;
                else pan=std::clamp(pan+(y-v)*.005f,-.55f,.55f);
                x=u;y=v;
            }
            return 0;
        case WM_LBUTTONUP:
            if(down){
                down=false;ReleaseCapture();
                if(!dragged){
                    std::lock_guard<std::mutex> g(lock);
                    world=!world;
                }
                InvalidateRect(wnd,nullptr,FALSE);
            }
            return 0;
        case WM_CAPTURECHANGED: down=false;return 0;
        }
        return CallWindowProcW(previous,wnd,msg,wp,lp);
    }
    static LRESULT CALLBACK proc(HWND w,UINT msg,WPARAM wp,LPARAM lp){
        auto state=static_cast<View*>(GetPropW(w,property));
        return state?state->event(msg,wp,lp):DefWindowProcW(w,msg,wp,lp);
    }

    void run(Client& client,Scenes& scenes) {
        enum : uint32_t { worldSlot=6, layerSlot=7, atlasSlot=8 };
        unsigned uploaded=0;
        try {
            Content art;
            auto upload=[&](uint32_t slot,const std::vector<gfx::Vertex>& vertices){
                client.send(GL_VERTEX,slot,uint32_t(vertices.size()),0,vertices.data(),
                            vertices.size()*sizeof(gfx::Vertex));
                ++uploaded;
            };
            upload(worldSlot,art.world);upload(layerSlot,art.layers);
            GLImage dims{art.side,art.side};
            std::vector<uint8_t> packet(sizeof(dims)+art.pixels.size()*4);
            std::memcpy(packet.data(),&dims,sizeof(dims));
            std::memcpy(packet.data()+sizeof(dims),art.pixels.data(),art.pixels.size()*4);
            client.send(GL_TEXTURE,atlasSlot,0,0,packet.data(),packet.size());
            ++uploaded;
            client.set_timeout(1500);
            double last=gfx::now();
            float motion=1;
            while(!stop){
                const double start=gfx::now();
                float dt=float(std::clamp(start-last,0.,.1));last=start;
                bool mesh,pausing,preview;
                float heading,offset;
                {
                    std::lock_guard<std::mutex> g(lock);
                    mesh=world;pausing=!play;preview=direct;
                    if(!pausing){
                        if(world)angle+=dt*.43f;
                        else{
                            pan=std::clamp(pan+motion*dt*.16f,-.55f,.55f);
                            if(pan<=-.55f||pan>=.55f)motion=-motion;
                        }
                    }
                    heading=angle;offset=pan;
                }
                GLPass p{mesh?uint32_t(GL_WORLD):uint32_t(GL_QUADS),
                         preview?1280u:480u,preview?720u:270u,
                         mesh?worldSlot:layerSlot,atlasSlot,1,0,0,
                         {std::cos(heading),std::sin(heading),mesh?0.f:1.f,offset},
                         {.027f,.069f,.117f,1}};
                GLRange range{0,uint32_t(mesh?art.world.size():art.layers.size())};
                auto reply=scenes.draw(p,&range,true);
                bool shown=reply.flags&GL_SHOW;
                if(stop)break;
                std::shared_ptr<Image> frame;
                if(!shown && !preview){
                    frame=std::make_shared<Image>();
                    frame->w=p.width;frame->h=p.height;
                    frame->pixels=client.read(GL_READ_COLOR);
                    if(frame->pixels.size()!=size_t(p.width)*p.height*4)
                        throw std::runtime_error("Unexpected Metal readback size");
                }
                {
                    std::lock_guard<std::mutex> g(lock);
                    current=std::move(frame);direct=shown;
                }
                if(!shown||!preview)PostMessageW(wnd,changed,0,0);
                // Direct preview retains the texture entirely on the GPU.
                // Limit the slower window path to 15 full BGRA copies/s.
                double delay=1./(shown?60:15)-(gfx::now()-start);
                if(delay>0)std::this_thread::sleep_for(std::chrono::duration<double>(delay));
            }
        }catch(...){failure=std::current_exception();}
        try{
            client.send(GL_HIDE);
            while(uploaded)client.send(GL_RELEASE,worldSlot+--uploaded);
        }catch(...){if(!failure && !stop)failure=std::current_exception();}
        ended=true;PostMessageW(wnd,changed,0,0);
    }
};
} // namespace interactive

inline void demo(HWND wnd,Client& client,Scenes& scenes){
    using interactive::View;
    if(GetForegroundWindow()!=wnd || IsIconic(wnd))return;
    View state(wnd);
    state.style=GetWindowLongPtrW(wnd,GWL_STYLE);
    GetWindowRect(wnd,&state.original);
    if(!SetPropW(wnd,View::property,&state))throw std::runtime_error("Demo context unavailable");
    state.previous=reinterpret_cast<WNDPROC>(SetWindowLongPtrW(wnd,GWLP_WNDPROC,reinterpret_cast<LONG_PTR>(&View::proc)));
    if(!state.previous){
        RemovePropW(wnd,View::property);
        throw std::runtime_error("Demo window unavailable");
    }
    auto restore=[&]{
        if(GetCapture()==wnd)ReleaseCapture();
        state.set_fullscreen(false);
        if(IsWindow(wnd)){
            SetWindowLongPtrW(wnd,GWLP_WNDPROC,reinterpret_cast<LONG_PTR>(state.previous));
            RemovePropW(wnd,View::property);
        }
    };
    SetWindowTextW(wnd,L"Metal scenes   /   Tap to switch   ·   Drag to rotate or scroll");
    InvalidateRect(wnd,nullptr,FALSE);
    try{
        std::thread worker([&]{state.run(client,scenes);});
        while(!state.ended){
            MSG msg;
            while(PeekMessageW(&msg,nullptr,0,0,PM_REMOVE)){
                if(msg.message==WM_QUIT){state.stop=true;break;}
                TranslateMessage(&msg);DispatchMessageW(&msg);
            }
            MsgWaitForMultipleObjectsEx(0,nullptr,60,QS_ALLINPUT,MWMO_INPUTAVAILABLE);
        }
        worker.join();
    }catch(...){restore();throw;}
    restore();
    if(state.failure)std::rethrow_exception(state.failure);
}
} // namespace linkgpu
