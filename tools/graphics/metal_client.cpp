// SPDX-License-Identifier: GPL-2.0-or-later
// Windows ARM64 frontend. Every successful trial waits for the device and
// validates readback. No D3D fallback can be reported as a Metal result.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <windows.h>
#include <shlobj.h>
#include <winhttp.h>
#include <cwchar>
#include <memory>
#include <stdexcept>
#include "link_measure.hpp"
#include "link_demo.hpp"

namespace {
HWND windowHandle;
bool stopped;
std::wstring stage=L"Connecting to the iPhone GPU";
constexpr RECT stopButton{246,260,394,318};

std::wstring wide(const std::string& text) {
    int n=MultiByteToWideChar(CP_UTF8,0,text.c_str(),-1,nullptr,0);
    if(n<1)return L"";
    std::wstring ret(n,L'\0');
    MultiByteToWideChar(CP_UTF8,0,text.c_str(),-1,ret.data(),n);
    ret.pop_back();
    return ret;
}

void label(HDC dc,RECT bounds,LPCWSTR text,int size,COLORREF color,int weight=FW_NORMAL) {
    HFONT font=CreateFontW(-size,0,0,0,weight,FALSE,FALSE,FALSE,DEFAULT_CHARSET,
                           0,0,CLEARTYPE_QUALITY,0,L"Segoe UI");
    auto old=SelectObject(dc,font);
    SetTextColor(dc,color);
    DrawTextW(dc,text,-1,&bounds,DT_CENTER|DT_VCENTER|DT_SINGLELINE|DT_END_ELLIPSIS|DT_NOPREFIX);
    SelectObject(dc,old);DeleteObject(font);
}
LRESULT CALLBACK handle(HWND w,UINT msg,WPARAM wp,LPARAM lp) {
    if(msg==WM_CLOSE || (msg==WM_KEYDOWN && wp==VK_ESCAPE)) {
        stopped=true;
        return 0;
    }
    if(msg==WM_LBUTTONUP && PtInRect(&stopButton,POINT{short(LOWORD(lp)),short(HIWORD(lp))})) {
        stopped=true;
        return 0;
    }
    if(msg==WM_ERASEBKGND)return 1;
    if(msg==WM_PAINT){
        PAINTSTRUCT ps{};HDC dc=BeginPaint(w,&ps);
        RECT box{};GetClientRect(w,&box);
        auto fill=[&](const RECT& rect,COLORREF c) {
            auto b=CreateSolidBrush(c);FillRect(dc,&rect,b);DeleteObject(b);
        };
        fill(box,RGB(13,25,42));SetBkMode(dc,TRANSPARENT);
        label(dc,{0,44,640,82},L"METALBENCH   /   WINDOWS ARM64",16,RGB(91,224,200),FW_SEMIBOLD);
        label(dc,{18,103,622,162},stage.c_str(),27,RGB(244,248,255),FW_SEMIBOLD);
        label(dc,{0,173,640,213},L"Keep Windows open. The interactive demo follows the test.",17,RGB(181,204,227));
        fill(stopButton,RGB(38,60,84));
        label(dc,stopButton,L"Stop",21,RGB(236,244,252),FW_SEMIBOLD);
        EndPaint(w,&ps);
        return 0;
    }
    return DefWindowProcW(w,msg,wp,lp);
}
void createWindow(HINSTANCE instance) {
    SetProcessDPIAware();
    WNDCLASSW wc{};wc.hInstance=instance;wc.lpfnWndProc=handle;
    wc.hCursor=LoadCursorW(nullptr,MAKEINTRESOURCEW(32512));
    wc.lpszClassName=L"WindowsMetalBench";
    if(!RegisterClassW(&wc))throw std::runtime_error("Cannot register window");
    DWORD style=WS_CAPTION|WS_SYSMENU|WS_CLIPCHILDREN;
    RECT box{0,0,640,360};AdjustWindowRect(&box,style,FALSE);
    int w=box.right-box.left,h=box.bottom-box.top;
    windowHandle=CreateWindowW(wc.lpszClassName,L"MetalBench",style,
        std::max(0,(GetSystemMetrics(SM_CXSCREEN)-w)/2),std::max(0,(GetSystemMetrics(SM_CYSCREEN)-h)/2),
        w,h,nullptr,nullptr,instance,nullptr);
    if(!windowHandle)throw std::runtime_error("Cannot create window");
    ShowWindow(windowHandle,SW_SHOW);UpdateWindow(windowHandle);
}
void pump(const char* text) {
    if(!windowHandle)return;
    MSG msg{};
    while(PeekMessageW(&msg,nullptr,0,0,PM_REMOVE)){
        if(msg.message==WM_QUIT)stopped=true;
        else {TranslateMessage(&msg);DispatchMessageW(&msg);}
    }
    if(stopped)throw std::runtime_error("Stopped by user");
    if(text && *text){
        stage=wide(text);
        InvalidateRect(windowHandle,nullptr,FALSE);
        UpdateWindow(windowHandle);
    }
}

std::wstring filename() {
    SYSTEMTIME t{};GetSystemTime(&t);
    wchar_t name[128]{};
    swprintf(name,128,L"Bridge-Graphics-%04u%02u%02u-%02u%02u%02u-%03u-%lu.csv",
        t.wYear,t.wMonth,t.wDay,t.wHour,t.wMinute,t.wSecond,t.wMilliseconds,GetCurrentProcessId());
    return name;
}
bool save(const std::wstring& name,const std::string& data) {
    wchar_t dir[MAX_PATH]{};
    if(FAILED(SHGetFolderPathW(nullptr,CSIDL_PERSONAL,nullptr,0,dir)))return false;
    HANDLE file=CreateFileW((std::wstring(dir)+L"\\"+name).c_str(),GENERIC_WRITE,0,
        nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
    if(file==INVALID_HANDLE_VALUE)return false;
    DWORD n=0;
    bool written=WriteFile(file,data.data(),DWORD(data.size()),&n,nullptr)&&n==data.size();
    return CloseHandle(file)&&written;
}
bool share(const std::wstring& name,const std::string& data) {
#ifdef __aarch64__
    auto s=WinHttpOpen(L"MetalBench/1",WINHTTP_ACCESS_TYPE_NO_PROXY,nullptr,nullptr,0);
    if(!s)return false;
    WinHttpSetTimeouts(s,2000,2000,3000,3000);
    auto c=WinHttpConnect(s,L"10.0.2.4",80,0);
    auto q=c?WinHttpOpenRequest(c,L"PUT",(L"/"+name).c_str(),nullptr,nullptr,nullptr,0):nullptr;
    DWORD disable=WINHTTP_DISABLE_REDIRECTS|WINHTTP_DISABLE_COOKIES,code=0,len=sizeof(code);
    bool ok=q&&WinHttpSetOption(q,WINHTTP_OPTION_DISABLE_FEATURE,&disable,sizeof(disable))
        &&WinHttpSendRequest(q,L"If-None-Match: *\r\n",DWORD(-1),
            const_cast<char*>(data.data()),DWORD(data.size()),DWORD(data.size()),0)
        &&WinHttpReceiveResponse(q,nullptr)
        &&WinHttpQueryHeaders(q,WINHTTP_QUERY_STATUS_CODE|WINHTTP_QUERY_FLAG_NUMBER,
                              nullptr,&code,&len,nullptr)&&code==201;
    if(q)WinHttpCloseHandle(q);
    if(c)WinHttpCloseHandle(c);
    WinHttpCloseHandle(s);
    return ok;
#else
    (void)name;(void)data;
    return false;
#endif
}
} // namespace

int WINAPI wWinMain(HINSTANCE instance,HINSTANCE,PWSTR args,int) {
    unsigned long port=0;
    if(*args){
        if(std::wcsncmp(args,L"--smoke ",8))return 2;
        wchar_t* end=nullptr;
        port=std::wcstoul(args+8,&end,10);
        if(!port||port>65535||*end)return 2;
    }
#ifndef __aarch64__
    if(!port)return 2;
#endif
    gfx::Report report;
    report.info("platform",port?"PC bridge test":"Windows Metal bridge");
    report.info("benchmark","Graphics-1");
    report.info("variant","MetalBench-1");
    report.info("backend","Metal");
    std::unique_ptr<linkgpu::Client> client;
    std::unique_ptr<linkgpu::Scenes> scenes;
    std::string problem;
    double start=gfx::now();
    bool passed=false;
    try{
        if(!port)createWindow(instance);
        report.num("screen_width",GetSystemMetrics(SM_CXSCREEN),"px");
        report.num("screen_height",GetSystemMetrics(SM_CYSCREEN),"px");
        client=port?std::make_unique<linkgpu::Client>(uint16_t(port)):std::make_unique<linkgpu::Client>();
        pump("Uploading geometry and textures");
        scenes=std::make_unique<linkgpu::Scenes>(*client);
        report.num("setup_ms",(gfx::now()-start)*1000,"ms");
        linkgpu::benchmark(*scenes,report,pump);
        pump("Saving results");
        passed=true;
    }catch(const std::exception& e){
        problem=e.what();
    }
    if(port)return passed?0:1;
    report.pass=0;
    if(!passed)report.info("error",problem);
    report.num("failed_checks",passed?0:1,"count");
    report.num("suite_elapsed",gfx::now()-start,"seconds");
    auto name=filename();
    bool saved=save(name,report.rows);
    bool sent=share(name,report.rows);
    // The optional demo can be closed or interrupted without losing results.
    if(passed && !stopped){
        try{
            pump(nullptr);
            linkgpu::demo(windowHandle,*client,*scenes);
        }catch(const std::exception& e){
            if(!stopped)problem=std::string("Demo stopped. ")+e.what();
        }
    }
    scenes.reset();client.reset();
    if(windowHandle&&IsWindow(windowHandle))DestroyWindow(windowHandle);
    if(!stopped){
        std::wstring summary=passed?wide(report.summary):L"Check that this Windows iOS build supports MetalBench.\n";
        if(!problem.empty())summary+=L"\n"+wide(problem)+L"\n";
        summary+=sent?L"\nSaved to Windows iOS Shared Files.":saved?L"\nSaved to Documents only.":L"\nReport could not be saved.";
        MessageBoxW(nullptr,summary.c_str(),passed?L"MetalBench results":L"MetalBench incomplete",
                    MB_OK|(passed&&sent&&problem.empty()?MB_ICONINFORMATION:MB_ICONWARNING));
    }
    return passed&&(saved||sent)?0:1;
}
