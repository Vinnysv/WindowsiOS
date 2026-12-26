// SPDX-License-Identifier: GPL-2.0-or-later
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <winhttp.h>
#include <d2d1.h>
#include <dwrite.h>
#include <shlobj.h>
#include "d3d.hpp"
using namespace gfx;

namespace {
bool smoke=false,cancelled=false;
HWND wnd;
double clickTime=0;
bool acceptingClicks=false;
vector<double> response;
std::wstring message=L"Preparing graphics tests...";
LRESULT CALLBACK handler(HWND w,UINT msg,WPARAM wp,LPARAM lp){
    if(msg==WM_CLOSE || (msg==WM_KEYDOWN && wp==VK_ESCAPE)){cancelled=true;return 0;}
    if(msg==WM_LBUTTONDOWN && acceptingClicks && !clickTime){clickTime=now();return 0;}
    if(msg==WM_PAINT){
        PAINTSTRUCT ps{};HDC dc=BeginPaint(w,&ps);RECT rc{};GetClientRect(w,&rc);
        auto b=CreateSolidBrush(RGB(16,29,47));FillRect(dc,&rc,b);DeleteObject(b);
        SetBkMode(dc,TRANSPARENT);SetTextColor(dc,RGB(100,236,201));
        auto font=CreateFontW(-22,0,0,0,FW_SEMIBOLD,0,0,0,0,0,0,CLEARTYPE_QUALITY,0,L"Segoe UI");
        auto old=SelectObject(dc,font);
        DrawTextW(dc,message.c_str(),-1,&rc,DT_CENTER|DT_VCENTER|DT_SINGLELINE);
        SelectObject(dc,old);DeleteObject(font);
        EndPaint(w,&ps);return 0;
    }
    return DefWindowProcW(w,msg,wp,lp);
}
void pump(){
    MSG m;
    while(PeekMessageW(&m,nullptr,0,0,PM_REMOVE)){TranslateMessage(&m);DispatchMessageW(&m);}
    if(cancelled)throw std::runtime_error("Stopped");
}
void status(const char* name){
    if(smoke)return;
    string s=name;message=std::wstring(s.begin(),s.end());
    SetWindowTextW(wnd,message.c_str());InvalidateRect(wnd,nullptr,FALSE);UpdateWindow(wnd);pump();
}
void window(HINSTANCE hi){
    SetProcessDPIAware();
    INITCOMMONCONTROLSEX common{sizeof(common),ICC_LISTVIEW_CLASSES};InitCommonControlsEx(&common);
    WNDCLASSW wc{};wc.lpfnWndProc=handler;wc.lpszClassName=L"GraphicsBenchWindow";
    wc.hInstance=hi;wc.hCursor=LoadCursor(nullptr,IDC_ARROW);RegisterClassW(&wc);
    DWORD style=WS_CAPTION|WS_SYSMENU|WS_CLIPCHILDREN;
    RECT r{0,0,640,360};AdjustWindowRect(&r,style,FALSE);
    int width=r.right-r.left,height=r.bottom-r.top;
    wnd=CreateWindowW(wc.lpszClassName,L"GraphicsBench",style,std::max(0,(GetSystemMetrics(SM_CXSCREEN)-width)/2),
          std::max(0,(GetSystemMetrics(SM_CYSCREEN)-height)/2),width,height,nullptr,nullptr,hi,nullptr);
    if(!wnd)throw std::runtime_error("Window unavailable");
    if(!smoke){ShowWindow(wnd,SW_SHOW);UpdateWindow(wnd);}
}
struct TextPanel {
    ComPtr<ID2D1Factory> factory;
    ComPtr<IDWriteFactory> write;
    ComPtr<IDWriteTextFormat> style;
    ComPtr<ID2D1RenderTarget> canvas;
    ComPtr<ID2D1SolidColorBrush> brush;
    TextPanel(ID3D11Texture2D *target){
        ok(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED,factory.GetAddressOf()),"Direct2D");
        ok(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED,__uuidof(IDWriteFactory),
            reinterpret_cast<IUnknown**>(write.GetAddressOf())),"DirectWrite");
        ok(write->CreateTextFormat(L"Segoe UI",nullptr,DWRITE_FONT_WEIGHT_NORMAL,DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL,15,L"en-US",&style),"Text style");
        ComPtr<IDXGISurface> surface;ok(target->QueryInterface(IID_PPV_ARGS(&surface)),"DXGI surface");
        auto props=D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,D2D1_ALPHA_MODE_IGNORE),96,96);
        ok(factory->CreateDxgiSurfaceRenderTarget(surface.Get(),&props,&canvas),"Direct2D surface");
        ok(canvas->CreateSolidColorBrush(D2D1::ColorF(0xffffff),&brush),"Brush");
    }
    void draw(unsigned frame){
        canvas->BeginDraw();
        canvas->Clear(D2D1::ColorF(0x0b182a));
        for(int i=0;i<13;i++){
            float y=32.f*i-float((frame*3)%32);
            auto card=D2D1::RoundedRect(D2D1::RectF(10,y,630,y+29),6,6);
            brush->SetColor(D2D1::ColorF((i+frame*3/32)%6==0?0x245585:0x162b42));
            canvas->FillRoundedRectangle(&card,brush.Get());
            brush->SetColor(D2D1::ColorF(0x5debcb));
            canvas->FillEllipse(D2D1::Ellipse(D2D1::Point2F(29,y+14),7,7),brush.Get());
            wchar_t s[96];int n=swprintf(s,96,L"Project %04u     /     Scene resources                  %4u KiB         Ready",
                unsigned(i+frame*3/32),unsigned((i*233+frame)%4096));
            auto rect=D2D1::RectF(49,y+4,623,y+28);
            brush->SetColor(D2D1::ColorF(0xe4efff));
            canvas->DrawText(s,n,style.Get(),&rect,brush.Get(),D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
        ok(canvas->EndDraw(),"Text rendering");
    }
};
// Each timing tracks the guest's synchronized redraw. The iPhone display
// can only be timed at the host boundary, after these operations return.
template<class Fn> void paced(Report& r,const string& key,Fn draw){
    vector<double> times;
    draw(0);ok(DwmFlush(),"DWM warmup");pump();
    double start=now(),prev=start;
    for(unsigned i=1;i<=180 && now()-start<1.45;i++){
        pump();
        double accepted=clickTime;
        draw(i);ok(DwmFlush(),"DWM flush");
        double t=now();times.push_back(1000*(t-prev));prev=t;
        if(accepted){response.push_back(1000*(t-accepted));clickTime=0;}
    }
    if(times.size()<2)throw std::runtime_error("Insufficient redraws");
    r.timings(key,times);r.num(key+"_rate",times.size()/(prev-start),"frames/s");
}
void listview(Report& r){
    status("Windows controls / scrolling file list");
    auto child=CreateWindowExW(0,WC_LISTVIEWW,L"",WS_CHILD|LVS_REPORT|LVS_SINGLESEL,
                              0,0,640,360,wnd,nullptr,GetModuleHandleW(nullptr),nullptr);
    if(!child)throw std::runtime_error("List control unavailable");
    try {
        SendMessageW(child,WM_SETFONT,(WPARAM)GetStockObject(DEFAULT_GUI_FONT),TRUE);
        ListView_SetExtendedListViewStyle(child,LVS_EX_DOUBLEBUFFER|LVS_EX_FULLROWSELECT);
        wchar_t a[]=L"Name",b[]=L"Type",c[]=L"Size";
        wchar_t *names[]={a,b,c};
        for(int i=0;i<3;i++){
            LVCOLUMNW col{};col.mask=LVCF_TEXT|LVCF_WIDTH;col.cx=i?150:300;col.pszText=names[i];
            ListView_InsertColumn(child,i,&col);
        }
        for(int i=0;i<900;i++){
            wchar_t name[40],size[20],type[]=L"Scene data";
            swprintf(name,40,L"Environment / Section %04d",i);swprintf(size,20,L"%d KiB",i*193%4096);
            LVITEMW item{};item.iItem=i;item.pszText=name;item.mask=LVIF_TEXT;
            ListView_InsertItem(child,&item);
            ListView_SetItemText(child,i,1,type);ListView_SetItemText(child,i,2,size);
        }
        ShowWindow(child,SW_SHOW);UpdateWindow(child);
        paced(r,"desktop_list",[&](unsigned i){
            ListView_Scroll(child,0,43);
            ListView_SetItemState(child,ListView_GetTopIndex(child)+int(i%7),LVIS_SELECTED,LVIS_SELECTED);
            UpdateWindow(child);
        });
    }catch(...){DestroyWindow(child);throw;}
    DestroyWindow(child);
}
void display(D3D& gpu,Report& r){
    DXGI_SWAP_CHAIN_DESC1 s{};s.Width=640;s.Height=360;s.Format=DXGI_FORMAT_B8G8R8A8_UNORM;
    s.SampleDesc.Count=1;s.BufferUsage=DXGI_USAGE_RENDER_TARGET_OUTPUT;s.BufferCount=2;
    s.SwapEffect=DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;s.Scaling=DXGI_SCALING_STRETCH;
    ComPtr<IDXGISwapChain1> chain;
    ok(gpu.factory->CreateSwapChainForHwnd(gpu.dev.Get(),wnd,&s,nullptr,nullptr,&chain),"Flip presentation");
    ComPtr<ID3D11Texture2D> front;ok(chain->GetBuffer(0,IID_PPV_ARGS(&front)),"Backbuffer");
    ComPtr<ID3D11RenderTargetView> target;
    ok(gpu.dev->CreateRenderTargetView(front.Get(),nullptr,&target),"Window view");
    for(auto j:{Scroll,City}){
        status(j==Scroll?"2D layers  /  Tap to change direction":"3D city  /  Tap to change direction");
        acceptingClicks=true;
        bool reverse=false;
        paced(r,j==Scroll?"display_scroll":"display_city",[&](unsigned i){
            if(clickTime)reverse=!reverse;
            gpu.encode(j,reverse?600-i:i,target.Get());
            HRESULT hr=chain->Present(1,0);ok(hr,"Present");
            if(hr==DXGI_STATUS_OCCLUDED)throw std::runtime_error("Window obscured");
        });
        acceptingClicks=false; clickTime=0;
    }
    if(!response.empty())r.timings("guest_click_to_flush",response);
    gpu.ctx->OMSetRenderTargets(0,nullptr,nullptr);
    TextPanel panel(front.Get());
    status("Windows / DirectWrite and Direct2D");
    paced(r,"desktop_text",[&](unsigned i){
        panel.draw(i);HRESULT hr=chain->Present(1,0);ok(hr,"Text present");
        if(hr==DXGI_STATUS_OCCLUDED)throw std::runtime_error("Window obscured");
    });
}
[[maybe_unused]] bool share(const std::wstring& file,const string& body){
    HINTERNET s=WinHttpOpen(L"GraphicsBench/1",WINHTTP_ACCESS_TYPE_NO_PROXY,nullptr,nullptr,0);
    if(!s)return false;
    WinHttpSetTimeouts(s,2000,2000,3000,3000);
    auto c=WinHttpConnect(s,L"10.0.2.4",80,0);
    auto q=c?WinHttpOpenRequest(c,L"PUT",(L"/"+file).c_str(),nullptr,nullptr,nullptr,0):nullptr;
    DWORD disable=WINHTTP_DISABLE_REDIRECTS|WINHTTP_DISABLE_COOKIES,code=0,n=sizeof(code);
    bool good=q && WinHttpSetOption(q,WINHTTP_OPTION_DISABLE_FEATURE,&disable,sizeof(disable)) &&
              WinHttpSendRequest(q,L"If-None-Match: *\r\n",DWORD(-1),(void*)body.data(),DWORD(body.size()),DWORD(body.size()),0)
              && WinHttpReceiveResponse(q,nullptr) &&
              WinHttpQueryHeaders(q,WINHTTP_QUERY_STATUS_CODE|WINHTTP_QUERY_FLAG_NUMBER,nullptr,&code,&n,nullptr)&&code==201;
    if(q)WinHttpCloseHandle(q);if(c)WinHttpCloseHandle(c);WinHttpCloseHandle(s);return good;
}
}
int WINAPI wWinMain(HINSTANCE hi,HINSTANCE,PWSTR args,int){
    smoke=wcsstr(args,L"--smoke")!=nullptr;
    Report report;
    report.info("platform",smoke?"PC smoke":"Windows ARM64 guest");
    report.info("benchmark","Graphics-1");
    int failed=0;
    double start=now();
    try{
        window(hi);
        D3D gpu(report,smoke);
        report.num("screen_width",GetSystemMetrics(SM_CXSCREEN),"px");
        report.num("screen_height",GetSystemMetrics(SM_CYSCREEN),"px");
        for(int p=1;p<=(smoke?1:2);p++){
            report.pass=p;report.summary.clear();
            for(int i=0;i<Count;++i){
                Job j=Job(i);if(j==Compute&&!gpu.cs)continue;
                status((string("Graphics   /   ")+std::to_string(p)+" of 2   /   "+scenes[j].label).c_str());
                if(p==1)gpu.validate(j);
                measure(report,j,[&](unsigned frame,unsigned count){
                    pump();for(unsigned k=0;k<count;k++)gpu.encode(j,frame+k);gpu.finish();
                },smoke);
            }
        }
        report.pass=0;
        if(smoke){
            gpu.ctx->OMSetRenderTargets(0,nullptr,nullptr);
            TextPanel panel(gpu.color[0].Get());panel.draw(1);gpu.finish();
        }else{
            try{listview(report);}catch(const std::exception& e){report.info("list_error",e.what());}
            try{display(gpu,report);}catch(const std::exception& e){report.info("display_error",e.what());}
            if(cancelled)return 2;
        }
    }catch(const std::exception& e){
        if(cancelled)return 2;
        report.info("error",e.what());report.summary+=e.what();failed=1;
    }
    report.pass=0;
    report.num("suite_elapsed",now()-start,"seconds");report.num("failed_checks",failed,"count");
    if(smoke){
        FILE *out=_wfopen(L"graphics-smoke.csv",L"wb");
        if(!out)return 3;
        fwrite(report.rows.data(),1,report.rows.size(),out);fclose(out);
        return failed;
    }
    SYSTEMTIME t{};GetSystemTime(&t);wchar_t name[128];
    swprintf(name,128,L"Graphics-%04u%02u%02u-%02u%02u%02u-%03u-%lu.csv",t.wYear,t.wMonth,t.wDay,
             t.wHour,t.wMinute,t.wSecond,t.wMilliseconds,GetCurrentProcessId());
    wchar_t path[MAX_PATH]={};bool saved=false;
    if(SUCCEEDED(SHGetFolderPathW(nullptr,CSIDL_PERSONAL,nullptr,0,path))){
        FILE *out=_wfopen((std::wstring(path)+L"\\"+name).c_str(),L"wb");
        if(out){saved=fwrite(report.rows.data(),1,report.rows.size(),out)==report.rows.size();fclose(out);}
    }
    bool sent=false;
#ifdef __aarch64__
    sent=share(name,report.rows);
#endif
    if(wnd)ShowWindow(wnd,SW_HIDE);
    auto s=report.summary;
    s+=sent?"\nSaved to Windows iOS Shared":saved?"\nSaved to Documents only":"\nCould not save report";
    if(report.rows.find("_error,")!=string::npos)s+="\nA desktop test was unavailable";
    MessageBoxA(nullptr,s.c_str(),failed?"Graphics test incomplete":"Graphics / second pass",MB_OK|(failed?MB_ICONWARNING:MB_ICONINFORMATION));
    return failed;
}
