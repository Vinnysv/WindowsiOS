// SPDX-License-Identifier: GPL-2.0-or-later
// User-initiated setup for the Microsoft-attested ARM64X v0.6 package.
// Only the system PnP utility is launched via UAC. No test certificates,
// device removal, driver forcing, topology changes or automatic reboot.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <setupapi.h>
#include <cfg.h>
#include <initguid.h>
#include <devpkey.h>
#include <winhttp.h>
#include <bcrypt.h>
#include <shellapi.h>
#include <shlobj.h>
#include <array>
#include <cstdint>
#include <cwchar>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {
using std::wstring;
constexpr wchar_t title[] = L"Windows iOS  /  VirtIO 3D";
constexpr wchar_t recovery[] =
    L"If the screen goes blank, use the iOS firmware display option. "
    L"Shut down Windows and turn off VirtIO Display before the next boot. "
    L"This does not undo guest registry changes.";
constexpr wchar_t adapter[] = L"PCI\\VEN_1AF4&DEV_1050&SUBSYS_11001AF4&REV_01";
constexpr wchar_t family[] = L"PCI\\VEN_1AF4&DEV_1050";
constexpr wchar_t version[] = L"100.6.101.58000";
constexpr wchar_t archive[] = L"viogpu3d-arm64x-signed.zip";
constexpr size_t archiveBytes = 2784710;
constexpr char archiveSHA[] = "723131a1d0a8b7f01037b7efe3b6ac7b90f034734460885fba0edd7d8c75425f";
struct Member { const wchar_t *name; const char *sha; };
// SHA-256 of the unmodified archive members held read-only during PnPUtil.
constexpr Member members[] = {
    {L"neptune_umd_arm64.dll", "358020d083db0a99c23bcd55bbd134cf310c9bffb832ed1cd61f86eb2510012b"},
    {L"neptune_umd_ec.dll", "be1c181488e5a90188361318261f373a17d3f53131bcf8e0e8aabc64af3dea14"},
    {L"neptune_umd_x86.dll", "94230571c1f8c713797bb4c216f6f06767f9a466f3810161563d03ec3af8655d"},
    {L"neptune_umd.dll", "22b235b484210ee881012b107a28abb406a44f1d38424dec7fb096bd35c5c3be"},
    {L"vgpusrv.exe", "e2134c7e9c23718f8cf7d6182591605e36e7a12c5227a90c22da250d6a6054ab"},
    {L"viogpu3d.cat", "f939b90f49d7cd25b9170aff31289829c9bb61df11565a89058a7bbb644ecbc9"},
    {L"viogpu3d.inf", "b5b05426e733c81f3991c195be01423f72ad80fac97cdde9b5d2e6198c8602c2"},
    {L"viogpu3d.sys", "24824d4df669987313f06c382e39db2866f408c213b6cbca916a2e01f342d31b"},
    {L"viogpuap.exe", "186208eb304786eaccc3abb605e5765c455b65f25764c848616f3536019b7b00"},
    {L"virtio_icd.json", "4f3e176091710d854581222e72f9e7d25f52eb660e3da1e8475580131c243ed2"},
    {L"vulkan_virtio_arm64.dll", "daaed348725189f8a411abe2b7034b98b462319cb37630b29716254b73519b32"},
    {L"vulkan_virtio_ec.dll", "b3e6d7a914fc2f9824f05adf52da9d11b9163c2662be956fb2043141b1a698c9"},
    {L"vulkan_virtio.dll", "48d77f79a99a7ce23213cdc0c219b202ed3f8323b1250cc9dcdf3217a42f8167"},
};
struct Error { wstring text; };
[[noreturn]] void fail(const wchar_t *text) { throw Error{text}; }
[[noreturn]] void winError(const wchar_t *text) {
    DWORD code = GetLastError();
    throw Error{wstring(text)+L" (Windows error "+std::to_wstring(code)+L")"};
}
struct Device {
    bool present=false, ready=false;
    wstring service, current;
    bool active() const {
        return ready && !_wcsicmp(service.c_str(),L"VioGpu3D") && current==version;
    }
};
Device inspect() {
    SYSTEM_INFO info{};
    GetNativeSystemInfo(&info);
    if(info.wProcessorArchitecture!=PROCESSOR_ARCHITECTURE_ARM64)
        fail(L"Run this helper inside the Windows ARM64 guest.");
    struct Devices {
        HDEVINFO h = SetupDiGetClassDevsW(nullptr,L"PCI",nullptr,DIGCF_PRESENT|DIGCF_ALLCLASSES);
        ~Devices(){if(h!=INVALID_HANDLE_VALUE) SetupDiDestroyDeviceInfoList(h);}
    } set;
    if(set.h==INVALID_HANDLE_VALUE)winError(L"Cannot enumerate PCI devices");
    Device result;
    for(DWORD i=0;;i++) {
        SP_DEVINFO_DATA dev{}; dev.cbSize=sizeof(dev);
        if(!SetupDiEnumDeviceInfo(set.h,i,&dev)) {
            if(GetLastError()==ERROR_NO_MORE_ITEMS)break;
            winError(L"Cannot inspect PCI device");
        }
        DWORD type=0;
        wchar_t ids[4098]{};
        if(!SetupDiGetDeviceRegistryPropertyW(set.h,&dev,SPDRP_HARDWAREID,&type,
                    reinterpret_cast<BYTE*>(ids),sizeof(ids)-2*sizeof(wchar_t),nullptr)) {
            if(GetLastError()==ERROR_INVALID_DATA)continue;
            winError(L"Cannot verify PCI hardware IDs");
        }
        if(type!=REG_MULTI_SZ)continue;
        bool match=false,gpu=false;
        for(auto p=ids;*p;p+=std::wcslen(p)+1) {
            if(!_wcsicmp(p,adapter)) match=true;
            if(!_wcsnicmp(p,family,std::size(family)-1)) gpu=true;
        }
        if(!gpu)continue;
        if(!match || result.present)
            fail(L"Expected one 3D-ready VirtIO adapter. Enable the experimental 3D GPU in Windows iOS and start Windows again. Do not install on a display-only adapter.");
        result.present=true;
        wchar_t value[256]{};
        if(SetupDiGetDeviceRegistryPropertyW(set.h,&dev,SPDRP_SERVICE,&type,
                reinterpret_cast<BYTE*>(value),sizeof(value)-sizeof(wchar_t),nullptr) && type==REG_SZ)
            result.service=value;
        DEVPROPTYPE prop=0;
        if(SetupDiGetDevicePropertyW(set.h,&dev,&DEVPKEY_Device_DriverVersion,&prop,
                reinterpret_cast<BYTE*>(value),sizeof(value)-sizeof(wchar_t),nullptr,0) && prop==DEVPROP_TYPE_STRING)
            result.current=value;
        DWORD bits=0;
        if(SetupDiGetDevicePropertyW(set.h,&dev,&DEVPKEY_Device_DevNodeStatus,&prop,
                reinterpret_cast<BYTE*>(&bits),sizeof(bits),nullptr,0) && prop==DEVPROP_TYPE_UINT32)
            result.ready=(bits&DN_STARTED) && !(bits&DN_HAS_PROBLEM);
    }
    if(!result.present)
        fail(L"No 3D VirtIO GPU detected. Enable VirtIO Display and experimental 3D before starting Windows. Check the iOS renderer status first.");
    if(!_wcsicmp(result.service.c_str(),L"viogpudo"))
        fail(L"Windows is using the older display-only driver. Save a VM backup and resolve that driver first. This helper will not uninstall it.");
    return result;
}
struct Http {
    HINTERNET h;
    explicit Http(HINTERNET handle):h(handle){if(!h)winError(L"Cannot open Windows iOS Shared Files");}
    ~Http(){WinHttpCloseHandle(h);}
};
using Bytes=std::vector<unsigned char>;
Bytes fetch() {
    Http session(WinHttpOpen(L"WindowsiOS-3D/1",WINHTTP_ACCESS_TYPE_NO_PROXY,nullptr,nullptr,0));
    if(!WinHttpSetTimeouts(session.h,3000,3000,5000,12000))winError(L"Cannot configure transfer");
    Http host(WinHttpConnect(session.h,L"10.0.2.4",80,0));
    wstring path=wstring(L"/")+archive;
    Http req(WinHttpOpenRequest(host.h,L"GET",path.c_str(),nullptr,nullptr,nullptr,WINHTTP_FLAG_REFRESH));
    DWORD disable=WINHTTP_DISABLE_REDIRECTS|WINHTTP_DISABLE_COOKIES|WINHTTP_DISABLE_AUTHENTICATION;
    if(!WinHttpSetOption(req.h,WINHTTP_OPTION_DISABLE_FEATURE,&disable,sizeof(disable)) ||
       !WinHttpSendRequest(req.h,nullptr,0,nullptr,0,0,0) || !WinHttpReceiveResponse(req.h,nullptr))
        winError(L"Cannot read the driver archive from Windows iOS Shared Files");
    DWORD status=0,length=sizeof(status);
    if(!WinHttpQueryHeaders(req.h,WINHTTP_QUERY_STATUS_CODE|WINHTTP_QUERY_FLAG_NUMBER,nullptr,&status,&length,nullptr)
       || status!=200)fail(L"Missing viogpu3d-arm64x-signed.zip in Windows iOS Shared Files.");
    Bytes data(archiveBytes);
    DWORD done=0,n;
    while(done<data.size()) {
        if(!WinHttpReadData(req.h,data.data()+done,DWORD(data.size()-done),&n) || !n)
            fail(L"Driver archive transfer incomplete.");
        done+=n;
    }
    unsigned char extra=0;
    if(!WinHttpReadData(req.h,&extra,1,&n)||n)fail(L"Unexpected driver archive length.");
    return data;
}
void verify(const Bytes& data,const char *expected) {
    struct SHA {
        BCRYPT_ALG_HANDLE alg=nullptr;
        BCRYPT_HASH_HANDLE hash=nullptr;
        ~SHA(){if(hash)BCryptDestroyHash(hash);if(alg)BCryptCloseAlgorithmProvider(alg,0);}
    } sha;
    BYTE digest[32];
    if(BCryptOpenAlgorithmProvider(&sha.alg,BCRYPT_SHA256_ALGORITHM,nullptr,0)<0 ||
       BCryptCreateHash(sha.alg,&sha.hash,nullptr,0,nullptr,0,0)<0 ||
       BCryptHashData(sha.hash,const_cast<PUCHAR>(data.data()),ULONG(data.size()),0)<0 ||
       BCryptFinishHash(sha.hash,digest,sizeof(digest),0)<0)fail(L"Windows SHA-256 verification failed.");
    constexpr char hex[]="0123456789abcdef";
    for(int i=0;i<32;i++)
        if(expected[i*2]!=hex[digest[i]>>4] || expected[i*2+1]!=hex[digest[i]&15])
            fail(L"The driver package differs from the verified release. Setup stopped.");
}
struct Closer { void operator()(HANDLE h) const {if(h && h!=INVALID_HANDLE_VALUE)CloseHandle(h);} };
using Handle=std::unique_ptr<void,Closer>;
struct Package {
    wstring dir,folder;
    std::vector<Handle> locks;
    Package() {
        wchar_t parent[MAX_PATH]{};
        if(FAILED(SHGetFolderPathW(nullptr,CSIDL_LOCAL_APPDATA,nullptr,SHGFP_TYPE_CURRENT,parent)))
            fail(L"Local application data unavailable.");
        uint64_t id=0;
        if(BCryptGenRandom(nullptr,reinterpret_cast<PUCHAR>(&id),sizeof(id),BCRYPT_USE_SYSTEM_PREFERRED_RNG)<0)
            fail(L"Could not make a unique staging directory.");
        dir=wstring(parent)+L"\\VioGpu-"+std::to_wstring(id);
        folder=dir+L"\\drivers\\viogpu3d";
        if(folder.size()>MAX_PATH-40 || !CreateDirectoryW(dir.c_str(),nullptr))
            fail(L"Cannot create a private staging directory.");
    }
    void hold(const wstring& path,const char* sha=nullptr) {
        Handle h(CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ|(sha?0:FILE_SHARE_WRITE),
            nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT|(sha?0:FILE_FLAG_BACKUP_SEMANTICS),nullptr));
        if(h.get()==INVALID_HANDLE_VALUE)winError(L"Cannot read the verified package");
        BY_HANDLE_FILE_INFORMATION fi{};
        if(!GetFileInformationByHandle(h.get(),&fi) || (fi.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT) ||
           bool(fi.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY)!=(sha==nullptr))
            fail(L"Unexpected driver package layout.");
        if(sha){
            if(fi.nFileSizeHigh || !fi.nFileSizeLow || fi.nFileSizeLow>8*1024*1024)
                fail(L"Unexpected driver component size.");
            Bytes bytes(fi.nFileSizeLow);DWORD read;
            if(!ReadFile(h.get(),bytes.data(),DWORD(bytes.size()),&read,nullptr) || read!=bytes.size())
                winError(L"Cannot verify the extracted package");
            verify(bytes,sha);
        }
        locks.push_back(std::move(h));
    }
    void stage(const Bytes& data) {
        hold(dir);
        wstring path=dir+L"\\"+archive;
        Handle h(CreateFileW(path.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr));
        if(h.get()==INVALID_HANDLE_VALUE)winError(L"Cannot save the driver archive");
        DWORD written;
        if(!WriteFile(h.get(),data.data(),DWORD(data.size()),&written,nullptr)||written!=data.size())
            winError(L"Cannot save the complete archive");
        h.reset();
        hold(path,archiveSHA);
    }
    ~Package() {
        // Only delete known files in directories whose handles remain pinned.
        if(locks.size()<2)return;
        if(locks.size()>=4) {
            locks.resize(4);
            for(auto& e:members)DeleteFileW((folder+L"\\"+e.name).c_str());
            locks.resize(3);
            RemoveDirectoryW(folder.c_str());
            locks.resize(2);
            RemoveDirectoryW((dir+L"\\drivers").c_str());
        }
        locks.resize(1);
        DeleteFileW((dir+L"\\"+archive).c_str());
        locks.clear();
        RemoveDirectoryW(dir.c_str());
    }
};

wstring systemDir(){
    wchar_t name[MAX_PATH]{};
    auto n=GetSystemDirectoryW(name,MAX_PATH);
    if(!n||n>=MAX_PATH)fail(L"Cannot find Windows system files.");
    return name;
}
DWORD finish(Handle process) {
    DWORD exit=0;
    if(!process || WaitForSingleObject(process.get(),INFINITE)!=WAIT_OBJECT_0 ||
       !GetExitCodeProcess(process.get(),&exit))winError(L"Cannot determine setup result");
    return exit;
}
void extract(Package& pkg) {
    const wstring bin=systemDir()+L"\\tar.exe";
    wstring cmd=L"\""+bin+L"\" -xf "+archive;
    STARTUPINFOW si{};si.cb=sizeof(si);
    PROCESS_INFORMATION pi{};
    if(!CreateProcessW(bin.c_str(),cmd.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW,nullptr,
                       pkg.dir.c_str(),&si,&pi))winError(L"Cannot start the Windows ZIP reader");
    CloseHandle(pi.hThread);
    if(finish(Handle(pi.hProcess))!=0)fail(L"Cannot extract driver package.");
    pkg.hold(pkg.dir+L"\\drivers");
    pkg.hold(pkg.folder);
    for(auto& e:members)pkg.hold(pkg.folder+L"\\"+e.name,e.sha);
}
wstring setup(HWND w){
    auto data=fetch();
    verify(data,archiveSHA);
    Package pkg;
    pkg.stage(data);
    extract(pkg);
    if(inspect().active())return L"The verified GPU driver is already active.";
    // Only PnPUtil is elevated. Windows checks the intact catalog and
    // applies normal PnP ranking. No forced update or reboot.
    struct ShellThread {
        ShellThread(){
            if(FAILED(CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED|COINIT_DISABLE_OLE1DDE)))
                fail(L"Cannot initialize the Windows shell.");
        }
        ~ShellThread(){ CoUninitialize(); }
    } thread;
    const auto sys=systemDir();
    const auto bin=sys+L"\\pnputil.exe";
    const auto args=L"/add-driver \""+pkg.folder+L"\\viogpu3d.inf\" /install";
    SHELLEXECUTEINFOW info{};
    info.cbSize=sizeof(info);
    info.hwnd=w;
    info.fMask=SEE_MASK_NOCLOSEPROCESS|SEE_MASK_NOASYNC|SEE_MASK_FLAG_NO_UI;
    info.lpVerb=L"runas";info.lpFile=bin.c_str();info.lpParameters=args.c_str();
    info.lpDirectory=sys.c_str();info.nShow=SW_HIDE;
    if(!ShellExecuteExW(&info)) {
        if(GetLastError()==ERROR_CANCELLED)return L"Installation cancelled.";
        winError(L"Windows could not start PnPUtil");
    }
    DWORD rc=finish(Handle(info.hProcess));
    if(rc==ERROR_SUCCESS_REBOOT_REQUIRED)return L"Windows requests a restart. Save your work, restart Windows manually, then reopen this helper to check the adapter.";
    if(rc!=ERROR_SUCCESS)return L"PnPUtil returned "+std::to_wstring(rc)+L". Installation is unconfirmed. See the Windows SetupAPI device log.";
    for(int n=0;n<6;n++) {
        if(inspect().active())return L"VirtIO 3D driver 100.6.101.58000 is active. Run GraphicsBench.exe to check the default Direct3D adapter.";
        Sleep(500);
    }
    return L"Windows accepted the package, but this driver is not active. Windows may have preferred another driver. Verify the adapter in Device Manager.";
}

constexpr UINT doneMessage=WM_APP+1;
constexpr int installID=101;
HWND install, back, body, heading;
HFONT headline,normal;
HBRUSH background;
bool busy=false;
std::thread worker;
wstring outcome;
void show(HWND w,const wchar_t* h,const wstring& text) {
    SetWindowTextW(heading,h);
    SetWindowTextW(body,text.c_str());
    InvalidateRect(w,nullptr,TRUE);
}
HWND control(HWND parent,LPCWSTR cls,LPCWSTR text,int x,int y,int width,int height,DWORD flags,int id,HFONT font){
    HWND c=CreateWindowExW(0,cls,text,WS_CHILD|WS_VISIBLE|flags,x,y,width,height,parent,
                           reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),GetModuleHandleW(nullptr),nullptr);
    if(c)SendMessageW(c,WM_SETFONT,(WPARAM)font,TRUE);
    return c;
}
LRESULT CALLBACK handle(HWND w,UINT msg,WPARAM wp,LPARAM lp) {
    switch(msg){
        case WM_CREATE:{
            heading=control(w,L"STATIC",L"Install the experimental 3D driver?",22,14,596,40,SS_LEFT,0,headline);
            body=control(w,L"STATIC",
                L"VirtIO 3D detected. Install checks the signed UTM v0.6 ARM64X package in Shared Files, then requests Windows administrator approval.\n\n"
                L"This adds an automatic LocalSystem service and disables adapter MSI. It turns off GPU preemption and ignores GPU timeouts across Windows. Save your work and back up the VM first. The guest could freeze or switch displays.\n\n"
                L"Recovery: select the iOS firmware display or turn off VirtIO Display before the next boot. Guest settings remain in place. No automatic restart.",
                22,60,596,326,SS_LEFT|SS_NOPREFIX,0,normal);
            back=control(w,L"BUTTON",L"Cancel",22,399,224,54,WS_TABSTOP|BS_DEFPUSHBUTTON,IDCANCEL,normal);
            install=control(w,L"BUTTON",L"Install signed GPU driver",263,399,355,54,WS_TABSTOP,installID,normal);
            if(!heading||!body||!back||!install)return -1;
            return 0;
        }
        case WM_CTLCOLORSTATIC:
            SetTextColor((HDC)wp,RGB(230,241,255));
            SetBkColor((HDC)wp,RGB(17,36,54));
            return (LRESULT)background;
        case WM_COMMAND:
            if(!busy && LOWORD(wp)==IDCANCEL)DestroyWindow(w);
            else if(!busy && install && LOWORD(wp)==installID && (HWND)lp==install && HIWORD(wp)==BN_CLICKED){
                busy=true;
                EnableWindow(install,FALSE);EnableWindow(back,FALSE);
                show(w,L"Verifying driver package",L"Keep the VM open. Review the Windows administrator prompt if verification passes.");
                try{
                    worker=std::thread([w]{
                        try { outcome=setup(w); }
                        catch(const Error& e){ outcome=e.text; }
                        catch(...){outcome=L"Unable to complete setup.";}
                        PostMessageW(w,doneMessage,0,0);
                    });
                }catch(...){
                    outcome=L"Cannot start the installer.";
                    PostMessageW(w,doneMessage,0,0);
                }
            }
            return 0;
        case doneMessage:
            if(worker.joinable())worker.join();
            busy=false;
            show(w,L"Driver setup",outcome+L"\n\n"+recovery);
            ShowWindow(install,SW_HIDE);install=nullptr;
            EnableWindow(back,TRUE);SetWindowTextW(back,L"Close");SetFocus(back);
            return 0;
        case WM_CLOSE:if(!busy)DestroyWindow(w);return 0;
        case WM_DESTROY:PostQuitMessage(0);return 0;
    }
    return DefWindowProcW(w,msg,wp,lp);
}
int run(HINSTANCE instance) {
    SetProcessDPIAware();
    if(inspect().active()){
        MessageBoxW(nullptr,L"The signed VirtIO 3D driver is active. Run GraphicsBench.exe to check the default Direct3D adapter.",title,MB_OK);
        return 0;
    }
    auto font=[](int h,int weight){return CreateFontW(-h,0,0,0,weight,FALSE,FALSE,FALSE,DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS,CLIP_DEFAULT_PRECIS,CLEARTYPE_QUALITY,DEFAULT_PITCH,L"Segoe UI");};
    headline=font(25,FW_SEMIBOLD);normal=font(17,FW_NORMAL);
    background=CreateSolidBrush(RGB(17,36,54));
    WNDCLASSW kind{};kind.lpfnWndProc=handle;kind.hInstance=instance;kind.hbrBackground=background;
    kind.hCursor=LoadCursorW(nullptr,IDC_ARROW);kind.lpszClassName=L"WindowsIOSGraphicsSetup";
    if(!headline||!normal||!background||!RegisterClassW(&kind))fail(L"Cannot prepare setup window.");
    DWORD style=WS_CAPTION|WS_SYSMENU;
    RECT r{0,0,640,470};AdjustWindowRect(&r,style,FALSE);
    int width=r.right-r.left,height=r.bottom-r.top;
    HWND w=CreateWindowW(kind.lpszClassName,title,style,(GetSystemMetrics(SM_CXSCREEN)-width)/2,
                          (GetSystemMetrics(SM_CYSCREEN)-height)/2,width,height,nullptr,nullptr,instance,nullptr);
    if(!w)fail(L"Cannot create setup window.");
    ShowWindow(w,SW_SHOW);SetFocus(back);
    MSG msg;
    while(GetMessageW(&msg,nullptr,0,0)>0){
        if(!IsDialogMessageW(w,&msg)){TranslateMessage(&msg);DispatchMessageW(&msg);}
    }
    if(worker.joinable())worker.join();
    DeleteObject(headline);DeleteObject(normal);DeleteObject(background);
    return 0;
}
} // namespace
int WINAPI wWinMain(HINSTANCE instance,HINSTANCE,PWSTR args,int) {
    if(args && *args)return 2;
    try {return run(instance);}
    catch(const Error& e){ MessageBoxW(nullptr,e.text.c_str(),title,MB_OK|MB_ICONWARNING); }
    catch(...){ MessageBoxW(nullptr,L"Unable to check the GPU adapter.",title,MB_OK|MB_ICONWARNING); }
    return 1;
}
