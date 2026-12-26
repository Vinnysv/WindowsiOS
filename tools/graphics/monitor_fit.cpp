// SPDX-License-Identifier: GPL-2.0-or-later
// A portable, unelevated Win32 preview for one active VirtIO display.
// No service, registry writes, startup item, scripts or downloads.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winhttp.h>
#include <cwchar>
#include <string>
#include <cstdio>
#include <vector>
#include <utility>
#include <algorithm>
using std::wstring;
using std::to_wstring;
struct Size {
    unsigned w{},h{};
    bool operator==(Size o)const{return w==o.w && h==o.h;}
    bool operator!=(Size o)const{return !(*this==o);}
    bool valid()const{return w>=640 && h>=480 && w<=3840 && h<=2160;}
    wstring name()const{return to_wstring(w)+L" × "+to_wstring(h);}
};
struct Http {
    HINTERNET h;
    explicit Http(HINTERNET v):h(v){}
    ~Http(){ if(h)WinHttpCloseHandle(h); }
};
Size monitor(){
    Http s(WinHttpOpen(L"MonitorFit/1",WINHTTP_ACCESS_TYPE_NO_PROXY,nullptr,nullptr,0));
    if(!s.h)return {};
    WinHttpSetTimeouts(s.h,1000,1000,1000,1000);
    Http c(WinHttpConnect(s.h,L"10.0.2.4",80,0));
    if(!c.h)return {};
    Http r(WinHttpOpenRequest(c.h,L"GET",L"/.henge/monitor",nullptr,nullptr,nullptr,WINHTTP_FLAG_REFRESH));
    DWORD flags=WINHTTP_DISABLE_REDIRECTS|WINHTTP_DISABLE_COOKIES|WINHTTP_DISABLE_AUTHENTICATION;
    if(!r.h || !WinHttpSetOption(r.h,WINHTTP_OPTION_DISABLE_FEATURE,&flags,sizeof flags) ||
       !WinHttpSendRequest(r.h,nullptr,0,nullptr,0,0,0) || !WinHttpReceiveResponse(r.h,nullptr))return {};
    DWORD status=0,len=sizeof status;
    if(!WinHttpQueryHeaders(r.h,WINHTTP_QUERY_STATUS_CODE|WINHTTP_QUERY_FLAG_NUMBER,nullptr,&status,&len,nullptr)||status!=200)return {};
    char b[64]={}; DWORD n=0,used=0;
    while(used<sizeof(b)-1){
        if(!WinHttpReadData(r.h,b+used,DWORD(sizeof(b)-used-1),&n))return {};
        if(!n)break;
        used+=n;
    }
    Size o;char more;
    if(used>=sizeof(b)-1 || sscanf(b,"Monitor1 %4u %4u %c",&o.w,&o.h,&more)!=2 || !o.valid())return {};
    return o;
}
wstring adapter(){
    wstring found;unsigned attached=0;
    for(DWORD i=0;i<32;i++){
        DISPLAY_DEVICEW a{};a.cb=sizeof a;
        if(!EnumDisplayDevicesW(nullptr,i,&a,0))break;
        if(!(a.StateFlags&DISPLAY_DEVICE_ATTACHED_TO_DESKTOP))continue;
        attached++;
        const wchar_t *id=L"PCI\\VEN_1AF4&DEV_1050";
        if((a.StateFlags&DISPLAY_DEVICE_PRIMARY_DEVICE)&&
           !_wcsnicmp(a.DeviceID,id,wcslen(id))&&wcsstr(a.DeviceString,L"3D"))found=a.DeviceName;
    }
    return attached==1?found:L"";
}
bool readMode(const wstring& name,DWORD index,DEVMODEW& mode){
    mode={};mode.dmSize=sizeof mode;
    return !name.empty()&&EnumDisplaySettingsW(name.c_str(),index,&mode);
}
Size sizeOf(const DEVMODEW& m){return {unsigned(m.dmPelsWidth),unsigned(m.dmPelsHeight)};}
bool selectMode(const wstring& name,Size target,DEVMODEW& best){
    if(!target.valid())return false;
    DEVMODEW m{};
    for(DWORD i=0;i<4096 && readMode(name,i,m);i++){
        if(sizeOf(m)!=target || m.dmBitsPerPel!=32 || (m.dmDisplayFlags&DM_INTERLACED))continue;
        if(m.dmDisplayFrequency!=60 && m.dmDisplayFrequency!=59)continue;
        best=m;if(m.dmDisplayFrequency==60)break;
    }
    if(sizeOf(best)!=target)return false;
    best.dmFields=DM_PELSWIDTH|DM_PELSHEIGHT|DM_BITSPERPEL|DM_DISPLAYFREQUENCY;
    return true;
}
static HWND panel,headline,detail,keep,undo,autoFit;
static HFONT titleFont,font;
static HWND tries[3];
static wstring device;
static DEVMODEW prior{};
static Size desired{},pending{},approved{},lastOutput{},original{};
static ULONGLONG deadline;
static bool testing,changing,autoEnabled;
static wstring note;
void center(){
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA,0,&work,0);
    SetWindowPos(panel,HWND_TOPMOST,(work.right+work.left-602)/2,(work.bottom+work.top-405)/2,602,405,SWP_SHOWWINDOW);
}
void refresh(){
    DEVMODEW now{};
    bool ok=readMode(device,ENUM_CURRENT_SETTINGS,now);
    wstring caption=ok?L"Windows   "+sizeOf(now).name()+L"    "+to_wstring(now.dmDisplayFrequency)+L" Hz":L"Use PC Screen Only on the VirtIO 3D adapter";
    SetWindowTextW(headline,caption.c_str());
    wstring info=desired.valid()?L"Monitor   "+desired.name():L"External mode unavailable";
    if(testing){
        auto t=GetTickCount64();
        auto left=deadline>t?(deadline-t+999)/1000:0;
        info+=L"\r\nKeep "+pending.name()+L"? Returning to the previous mode in "+to_wstring(left)+L" s.";
    }else info+=L"\r\n"+note;
    SetWindowTextW(detail,info.c_str());
    for(int i=0;i<3;i++) EnableWindow(tries[i],!testing&&ok&&(i!=0||desired.valid()));
    EnableWindow(keep,testing);
    EnableWindow(undo,testing);
    EnableWindow(autoFit,!testing&&approved.valid());
    SetWindowTextW(autoFit,autoEnabled?L"Auto match is on":L"Auto match is off");
}
void restore(){
    if(!testing||changing)return;
    changing=true;
    LONG code=ChangeDisplaySettingsExW(device.c_str(),&prior,nullptr,0,nullptr);
    changing=false;
    testing=false; autoEnabled=false;
    note=code==DISP_CHANGE_SUCCESSFUL?L"Previous mode restored.":L"Restore failed. Use Windows Display Settings.";
    center();refresh();
}
void preview(Size target,bool automatic=false){
    if(testing||changing||device.empty()||adapter()!=device||!target.valid())return;
    DEVMODEW requested{};
    if(!readMode(device,ENUM_CURRENT_SETTINGS,prior))return;
    if(sizeOf(prior)==target){note=L"Already using the requested Windows resolution.";refresh();return;}
    if(!selectMode(device,target,requested)){
        note=L"The Windows driver did not offer "+target.name()+L" at 59 or 60 Hz.";refresh();return;
    }
    LONG code=ChangeDisplaySettingsExW(device.c_str(),&requested,nullptr,CDS_TEST,nullptr);
    if(code!=DISP_CHANGE_SUCCESSFUL){
        note=L"Windows declined the mode test ("+to_wstring(code)+L").";refresh();return;
    }
    prior.dmFields=DM_PELSWIDTH|DM_PELSHEIGHT|DM_BITSPERPEL|DM_DISPLAYFREQUENCY;
    changing=true;
    code=ChangeDisplaySettingsExW(device.c_str(),&requested,nullptr,0,nullptr);
    changing=false;
    if(code!=DISP_CHANGE_SUCCESSFUL){
        note=L"Windows declined the switch ("+to_wstring(code)+L").";refresh();return;
    }
    pending=target;
    deadline=GetTickCount64()+20000;
    testing=true;
    DEVMODEW actual{};
    if(!readMode(device,ENUM_CURRENT_SETTINGS,actual)||sizeOf(actual)!=target){restore();return;}
    if(automatic){
        testing=false;
        note=L"Applied a previously confirmed mode.";
    }else center();
    refresh();
}
void pollMonitor(){
    Size connected=monitor();
    if(connected==lastOutput)return;
    Size old=lastOutput;
    lastOutput=desired=connected;
    if(autoEnabled && approved.valid()){
        if(connected==approved)preview(connected,true);
        else if(!connected.valid()&&old==approved&&original.valid())preview(original,true);
    }
    refresh();
}
HWND child(HWND h,const wchar_t* cls,const wchar_t* text,int x,int y,int w,int height,int id,HFONT f){
    auto v=CreateWindowExW(0,cls,text,WS_CHILD|WS_VISIBLE|(id?WS_TABSTOP:0),x,y,w,height,h,
        (HMENU)(INT_PTR)id,GetModuleHandleW(nullptr),nullptr);
    SendMessageW(v,WM_SETFONT,(WPARAM)f,TRUE);return v;
}
LRESULT CALLBACK proc(HWND h,UINT msg,WPARAM wp,LPARAM lp){
    switch(msg){
    case WM_CREATE: {
        panel=h;
        headline=child(h,L"STATIC",L"Windows display",20,16,546,44,0,titleFont);
        detail=child(h,L"STATIC",L"Checking monitor…",20,66,546,74,0,font);
        tries[0]=child(h,L"BUTTON",L"Match monitor",20,148,180,54,11,font);
        tries[1]=child(h,L"BUTTON",L"Try 720p",211,148,165,54,12,font);
        tries[2]=child(h,L"BUTTON",L"Try 1080p",387,148,165,54,13,font);
        keep=child(h,L"BUTTON",L"Keep for session",20,212,256,50,14,font);
        undo=child(h,L"BUTTON",L"Revert",288,212,264,50,15,font);
        autoFit=child(h,L"BUTTON",L"Auto match is off",20,274,256,44,16,font);
        child(h,L"BUTTON",L"Close",288,274,264,44,17,font);
        child(h,L"STATIC",L"Auto match works only while this window is running.",20,324,550,30,0,font);
        device=adapter();
        DEVMODEW mode{};
        if(readMode(device,ENUM_CURRENT_SETTINGS,mode))original=sizeOf(mode);
        note=L"Try 720p first. An unconfirmed preview reverts in 20 seconds.";
        SetTimer(h,1,400,nullptr);SetTimer(h,2,3000,nullptr);
        refresh();return 0;
    }
    case WM_TIMER:
        if(changing)return 0;
        if(testing){
            if(GetTickCount64()>=deadline)restore();else refresh();
        }else if(wp==2)pollMonitor();
        return 0;
    case WM_COMMAND:
        if(changing)return 0;
        switch(LOWORD(wp)){
        case 11: preview(desired);break;
        case 12: preview({1280,720});break;
        case 13: preview({1920,1080});break;
        case 14: if(testing){testing=false;approved=pending;note=L"Mode confirmed for this session.";refresh();}break;
        case 15: restore();break;
        case 16: if(!testing&&approved.valid()){autoEnabled=!autoEnabled;refresh();}break;
        case 17: SendMessageW(h,WM_CLOSE,0,0);break;
        }
        return 0;
    case WM_DISPLAYCHANGE: if(!changing)refresh();return 0;
    case WM_CLOSE: if(!changing){restore();DestroyWindow(h);}return 0;
    case WM_DESTROY: PostQuitMessage(0);return 0;
    default:return DefWindowProcW(h,msg,wp,lp);
    }
}
int WINAPI wWinMain(HINSTANCE hi,HINSTANCE,PWSTR args,int){
    if(wcsstr(args,L"--self-test")){
        if(!adapter().empty())return 4;
        if(Size{0,0}.valid() || !Size{1920,1080}.valid()||!Size{3840,2160}.valid()||Size{4096,2160}.valid())return 1;
        return 0;
    }
    SetProcessDPIAware();
    if(adapter().empty()){
        MessageBoxW(nullptr,L"Use this only with one active VirtIO 3D display inside Windows. Choose PC Screen Only first.",L"Monitor Fit",MB_OK|MB_ICONINFORMATION);
        return 2;
    }
    WNDCLASSW wc{};wc.hInstance=hi;wc.hCursor=LoadCursorW(nullptr,MAKEINTRESOURCEW(32512));wc.hbrBackground=(HBRUSH)(COLOR_WINDOW+1);
    wc.lpfnWndProc=proc;wc.lpszClassName=L"WindowsIOSMonitorFit";
    if(!RegisterClassW(&wc))return 3;
    font=CreateFontW(-19,0,0,0,FW_NORMAL,0,0,0,DEFAULT_CHARSET,0,0,0,0,L"Segoe UI");
    titleFont=CreateFontW(-24,0,0,0,FW_SEMIBOLD,0,0,0,DEFAULT_CHARSET,0,0,0,0,L"Segoe UI");
    HWND window=CreateWindowW(wc.lpszClassName,L"Monitor Fit",WS_CAPTION|WS_SYSMENU|WS_MINIMIZEBOX,0,0,602,405,
        nullptr,nullptr,hi,nullptr);
    if(!window)return 4;
    center();
    MSG m{};
    while(GetMessageW(&m,nullptr,0,0)>0){
        if(!IsDialogMessageW(window,&m)){TranslateMessage(&m);DispatchMessageW(&m);}
    }
    DeleteObject(font);DeleteObject(titleFont);return 0;
}
