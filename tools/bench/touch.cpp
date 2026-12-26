// SPDX-License-Identifier: GPL-2.0-or-later
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <algorithm>
#include <string>
#include <vector>
using namespace std;
struct Choice { const wchar_t *title, *args; };
static const Choice tests[]={
    {L"Quick run",L""},{L"Deep x3",L"--deep"},{L"Install + launch",L"--only install"},
    {L"CPU",L"--only cpu"},{L"Graphics",L"--only graphics"},{L"RAM",L"--only ram"},
    {L"Disk",L"--only disk"},{L"Local network",L"--only network"},{L"Web 8 MiB",L"--internet"},
    {L"Java 25",L"java"},{L"7-Zip",L"seven"},{L"Close",L""}
};
static HWND keys[12], logbox, heading, paging[2];
static HFONT font, mono;
static HANDLE job, reader;
static int selected;
static bool smoke;
static HBRUSH dark;
constexpr int first=100;

static void state(const wstring& s){ SetWindowTextW(heading,s.c_str()); }
static void textLog(string s) {
    string fixed;
    for(char c:s) {
        if(c=='\r') continue;
        if(c=='\n') fixed+='\r';
        fixed+=c;
    }
    SetWindowTextA(logbox,fixed.c_str());
}
static void start(HWND wnd,int idx) {
    if(job) return;
    if(idx==11){DestroyWindow(wnd);return;}
    selected=idx;
    bool extra=idx==9||idx==10;
    wstring exe=L"C:\\BenchTools\\QuickBench.exe";
    if(smoke) {
        wchar_t path[MAX_PATH]; GetModuleFileNameW(nullptr,path,MAX_PATH);
        exe=wstring(path); exe=exe.substr(0,exe.rfind(L'\\')+1)+L"HostTest.exe";
    }
    wstring line=L"\""+exe+L"\" --unattended "+tests[idx].args;
    if(smoke) line+=L" --host";
    if(extra) {
        wchar_t d[MAX_PATH]; GetSystemDirectoryW(d,MAX_PATH);
        exe=wstring(d)+L"\\cmd.exe";
        line=L"cmd.exe /d /c C:\\BenchTools\\Extra.cmd "+wstring(tests[idx].args);
    }
    SECURITY_ATTRIBUTES sa={sizeof(sa),nullptr,TRUE};
    HANDLE writer=nullptr;
    if(!CreatePipe(&reader,&writer,&sa,65536)) {state(L"Cannot create output pipe");return;}
    SetHandleInformation(reader,HANDLE_FLAG_INHERIT,0);
    STARTUPINFOW si={}; si.cb=sizeof(si); si.dwFlags=STARTF_USESTDHANDLES;
    si.hStdOutput=si.hStdError=writer;
    si.hStdInput=CreateFileW(L"NUL",GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE,&sa,OPEN_EXISTING,0,nullptr);
    PROCESS_INFORMATION pi={};
    BOOL ok=CreateProcessW(exe.c_str(),line.data(),nullptr,nullptr,TRUE,CREATE_NO_WINDOW,
                           nullptr,nullptr,&si,&pi);
    CloseHandle(si.hStdInput); CloseHandle(writer);
    if(!ok) {
        CloseHandle(reader); state(L"Launch failed"); textLog("Check C:\\BenchTools in Windows.");
        if(smoke) PostQuitMessage(2);
        return;
    }
    CloseHandle(pi.hThread); job=pi.hProcess;
    for(auto button:keys) EnableWindow(button,FALSE);
    state(wstring(tests[idx].title)+L"   /   Running");
    textLog("Keep the phone awake and Windows in the foreground.\nResults will appear here.");
    SetTimer(wnd,1,200,nullptr);
}
static void poll(HWND wnd) {
    if(!job) return;
    static string output;
    DWORD available=0, n=0;
    char data[4096];
    bool done=WaitForSingleObject(job,0)==WAIT_OBJECT_0;
    while(PeekNamedPipe(reader,nullptr,0,nullptr,&available,nullptr)&&available>0) {
        if(!ReadFile(reader,data,min(available,DWORD(sizeof data)),&n,nullptr)||!n) break;
        if(output.size()<100000) output.append(data,n);
    }
    if(!done) return;
    KillTimer(wnd,1);
    DWORD exit=1; GetExitCodeProcess(job,&exit);
    CloseHandle(reader); CloseHandle(job); job=nullptr;
    state(wstring(tests[selected].title)+(exit?L"   /   Check report":L"   /   Complete"));
    size_t medians=output.find("Medians of all three");
    if(medians!=string::npos) output=output.substr(medians);
    textLog(output.empty()?"No report returned. Check C:\\BenchTools.":output);
    output.clear();
    for(auto button:keys) EnableWindow(button,TRUE);
    if(smoke) PostQuitMessage(int(exit));
}
static LRESULT CALLBACK handle(HWND w,UINT msg,WPARAM wp,LPARAM lp) {
    switch(msg) {
    case WM_CREATE: {
        RECT rc; GetClientRect(w,&rc);
        int width=rc.right, height=rc.bottom;
        const int pad=max(5,width/135), banner=height/10, left=width*48/100;
        const int bw=(left-pad*4)/3, bh=(height-banner-pad*5)/4;
        int fs=min(bw/8,height/25);
        font=CreateFontW(-fs,0,0,0,FW_SEMIBOLD,0,0,0,DEFAULT_CHARSET,0,0,5,0,L"Segoe UI");
        mono=CreateFontW(-max(12,(width-left)/35),0,0,0,FW_NORMAL,0,0,0,DEFAULT_CHARSET,0,0,5,0,L"Consolas");
        auto control=[&](const wchar_t *type,const wchar_t *label,DWORD style,int id,int x,int y,int a,int b,HFONT f) {
            HWND child=CreateWindowW(type,label,WS_CHILD|WS_VISIBLE|style,x,y,a,b,w,(HMENU)(INT_PTR)id,GetModuleHandle(nullptr),nullptr);
            SendMessageW(child,WM_SETFONT,(WPARAM)f,TRUE);return child;
        };
        heading=control(L"STATIC",L"Windows iOS    /    TouchBench",SS_CENTERIMAGE,0,pad*2,0,width-pad*3,banner,font);
        for(int i=0;i<12;i++) keys[i]=control(L"BUTTON",tests[i].title,BS_OWNERDRAW,
            first+i,pad+i%3*(bw+pad),banner+pad+i/3*(bh+pad),bw,bh,font);
        logbox=control(L"EDIT",L"",ES_READONLY|ES_MULTILINE|ES_AUTOVSCROLL|WS_VSCROLL,
            20,left+pad,banner+pad,width-left-2*pad,height-2*banner-pad*3,mono);
        for(int i=0;i<2;i++) paging[i]=control(L"BUTTON",i?L"Page down":L"Page up",BS_OWNERDRAW,30+i,
            left+pad+i*((width-left-pad)/2),height-banner-pad,(width-left-3*pad)/2,banner,font);
        textLog("\n Start with Quick run.\n\n Choose a single test to check a change.\n Deep x3 reports medians.\n\n Local network tests Windows to iOS.\n Web downloads 8 MiB from Cloudflare.\n\n Java and 7-Zip are optional.\n\n Find reports in Windows iOS > Shared.");
        return 0;
    }
    case WM_CTLCOLORSTATIC:
        SetBkColor((HDC)wp,RGB(17,26,38)); SetTextColor((HDC)wp,RGB(224,235,247));
        return (LRESULT)dark;
    case WM_DRAWITEM: {
        auto d=(DRAWITEMSTRUCT*)lp;
        int id=d->CtlID;
        bool bright=id==first && !job;
        COLORREF bg=bright?RGB(75,222,196):id==first+11?RGB(78,48,59):RGB(38,57,78);
        if(d->itemState&ODS_SELECTED) bg=RGB(68,112,140);
        HBRUSH b=CreateSolidBrush(bg); FillRect(d->hDC,&d->rcItem,b); DeleteObject(b);
        SetTextColor(d->hDC,bright?RGB(10,29,33):d->itemState&ODS_DISABLED?RGB(144,160,174):RGB(246,250,253));
        SetBkMode(d->hDC,TRANSPARENT);
        wchar_t label[64]; GetWindowTextW(d->hwndItem,label,64);
        SelectObject(d->hDC,font);
        DrawTextW(d->hDC,label,-1,&d->rcItem,DT_CENTER|DT_VCENTER|DT_SINGLELINE);
        return TRUE;
    }
    case WM_COMMAND: {
        unsigned id=LOWORD(wp);
        if(id>=first && id<first+12) start(w,id-first);
        if(id==30||id==31) SendMessageW(logbox,WM_VSCROLL,id==30?SB_PAGEUP:SB_PAGEDOWN,0);
        return 0;
    }
    case WM_TIMER: poll(w);return 0;
    case WM_CLOSE: if(!job) DestroyWindow(w);return 0;
    case WM_DESTROY: PostQuitMessage(0);return 0;
    }
    return DefWindowProcW(w,msg,wp,lp);
}
int WINAPI wWinMain(HINSTANCE app,HINSTANCE,LPWSTR args,int) {
#ifndef __aarch64__
    smoke=wstring(args)==L"--smoke";
#else
    (void)args;
#endif
    SetProcessDPIAware();
    dark=CreateSolidBrush(RGB(17,26,38));
    WNDCLASSW cls={}; cls.lpfnWndProc=handle; cls.hInstance=app;
    cls.hCursor=LoadCursor(nullptr,IDC_ARROW); cls.hbrBackground=dark;
    cls.lpszClassName=L"TouchBench";
    RegisterClassW(&cls);
    HWND w=CreateWindowW(cls.lpszClassName,L"TouchBench",WS_POPUP|WS_CLIPCHILDREN,
        0,0,GetSystemMetrics(SM_CXSCREEN),GetSystemMetrics(SM_CYSCREEN),nullptr,nullptr,app,nullptr);
    if(!w) return 2;
    if(smoke) PostMessageW(w,WM_COMMAND,first+3,0);
    else ShowWindow(w,SW_SHOW);
    MSG msg={}; while(GetMessageW(&msg,nullptr,0,0)>0) {TranslateMessage(&msg);DispatchMessageW(&msg);}
    DeleteObject(font);DeleteObject(mono);DeleteObject(dark);
    return int(msg.wParam);
}
