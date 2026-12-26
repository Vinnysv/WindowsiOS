// SPDX-License-Identifier: GPL-2.0-or-later
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shlobj.h>
#include <winhttp.h>
#include <GL/gl.h>
#include <d3d11.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>

using namespace std;
using u32 = uint32_t;
constexpr int MiB = 1024*1024;
static const unsigned char assets[] = {
#include "assets.inc"
};
static LARGE_INTEGER freq;
static bool deep, host, online, unattended;
static int trial, failures;
static unsigned workers;
static FILE *results;
static wstring tempdir, resultPath, token;
static map<string,vector<double>> values;
static map<string,string> units;
static volatile u32 sink;

static double now() {
    LARGE_INTEGER q; QueryPerformanceCounter(&q);
    return double(q.QuadPart) / freq.QuadPart;
}
static double percentile(vector<double> x, double p) {
    sort(x.begin(),x.end());
    return x[size_t(ceil(p*x.size()))-1];
}
static void record(const char *name, double n, const char *unit) {
    printf("  %-29s %11.3f  %s\n",name,n,unit);
    fprintf(results,"%d,%s,%.6f,%s\n",trial,name,n,unit);
    if (trial>0) { values[name].push_back(n); units[name]=unit; }
    fflush(results);
}
static void info(const char *name, string s) {
    for(char& c:s) if(c=='\r'||c=='\n'||c==','||c=='"') c=' ';
    if(!s.empty() && string("=@+-").find(s[0])!=string::npos) s.insert(0,"'");
    printf("  %-29s %s\n",name,s.c_str());
    fprintf(results,"%d,%s,%s,text\n",trial,name,s.c_str());
    fflush(results);
}
static void fail(const char *what) { ++failures; info(what,"FAILED or unavailable"); }
static u32 mix(u32 x) { x^=x<<13; x^=x>>17; return x^(x<<5); }

// A synthetic 16x16x64 terrain tile with noise, caves and visible face counting.
__declspec(noinline) static u32 tile(u32 seed) {
    unsigned char cells[18][18][66]={};
    u32 h=seed+13;
    for(unsigned x=1;x<=16;++x) for(unsigned z=1;z<=16;++z) {
        h=mix(h+z+x*53);
        int top=30+(h%26);
        for(int y=1;y<=top;++y) {
            h=mix(h+y);
            cells[x][z][y]=((h&15)>1 || y<6);
        }
    }
    u32 faces=0;
    for(int x=1;x<=16;++x) for(int z=1;z<=16;++z) for(int y=1;y<=64;++y)
        if(cells[x][z][y]) faces+=6-cells[x+1][z][y]-cells[x-1][z][y]-
            cells[x][z+1][y]-cells[x][z-1][y]-cells[x][z][y+1]-cells[x][z][y-1];
    return faces;
}
struct Worker { HANDLE gate; unsigned id, count; u32 checksum; double end; };
static DWORD WINAPI work(void *arg) {
    auto& w=*static_cast<Worker*>(arg);
    WaitForSingleObject(w.gate,INFINITE);
    w.count=0; w.checksum=0;
    do {
        for(int j=0;j<8;++j) w.checksum+=tile(w.id*1000000u + ++w.count);
    } while(now()<w.end);
    return 0;
}
static void cpu(unsigned threads, const char *metric) {
    Worker states[8]={}; HANDLE handles[8];
    HANDLE gate=CreateEventW(nullptr,TRUE,FALSE,nullptr);
    if (!gate) { fail(metric); return; }
    unsigned n=0;
    for(;n<threads;++n) {
        states[n].id=n; states[n].gate=gate;
        handles[n]=CreateThread(nullptr,0,work,&states[n],0,nullptr);
        if(!handles[n]) break;
    }
    const double start=now();
    for(unsigned i=0;i<n;++i) states[i].end=start+(deep?1.0:0.40);
    SetEvent(gate);
    if(n) WaitForMultipleObjects(n,handles,TRUE,INFINITE);
    const double elapsed=now()-start;
    unsigned count=0;
    for(unsigned i=0;i<n;++i) {
        CloseHandle(handles[i]); count+=states[i].count; sink^=states[i].checksum;
    }
    CloseHandle(gate);
    if(n==threads) record(metric,count/elapsed,"tiles/s"); else fail(metric);
}
static void memoryTest() {
    constexpr size_t bytes=32*MiB;
    vector<unsigned char> a(bytes,37),b(bytes,23);
    auto copy=(void* (*volatile)(void*,const void*,size_t))memcpy;
    copy(b.data(),a.data(),bytes);
    int loops=0; double start=now();
    do {
        a[loops%bytes]^=1;
        copy(b.data(),a.data(),bytes);
        a.swap(b); ++loops;
    } while(now()-start<(deep?0.6:0.18));
    record("ram_copy",loops*32.0/(now()-start),"MiB/s");
    sink+=a[0];
    // Random dependent reads of one 32-bit index per cache line.
    constexpr u32 lines=bytes/64;
    u32 *links=reinterpret_cast<u32*>(b.data());
    vector<u32> order(lines);
    u32 r=123;
    for(u32 i=0;i<lines;++i) {order[i]=i; r=mix(r); swap(order[i],order[r%(i+1)]);}
    for(u32 i=0;i<lines;++i) links[order[i]*16]=order[(i+1)%lines]*16;
    u32 idx=0; int hops=deep?lines*4:lines;
    start=now();
    for(int i=0;i<hops;++i) idx=links[idx];
    sink^=idx;
    record("ram_dependent_read",(now()-start)*1e9/hops,"ns/access");
}

static bool diskTest() {
    const int size=deep?64:16;
    wstring path=tempdir+L"\\bench.tmp";
    HANDLE file=CreateFileW(path.c_str(),GENERIC_READ|GENERIC_WRITE,0,nullptr,CREATE_NEW,
        FILE_FLAG_NO_BUFFERING|FILE_FLAG_WRITE_THROUGH|FILE_FLAG_DELETE_ON_CLOSE,nullptr);
    if(file==INVALID_HANDLE_VALUE) return false;
    auto buf=static_cast<u32*>(VirtualAlloc(nullptr,MiB,MEM_COMMIT|MEM_RESERVE,PAGE_READWRITE));
    if(!buf) { CloseHandle(file); return false; }
    u32 r=77; for(int i=0;i<MiB/4;++i) buf[i]=(r=mix(r));
    auto io=[&](bool write,DWORD bytes) {
        DWORD actual=0;
        BOOL ok=write?WriteFile(file,buf,bytes,&actual,nullptr):ReadFile(file,buf,bytes,&actual,nullptr);
        return ok && bytes==actual;
    };
    bool ok=true;
    double start=now();
    for(int i=0;i<size && ok;++i) {buf[0]=i; ok=io(true,MiB);}
    ok=ok && FlushFileBuffers(file);
    if(ok) record("disk_seq_write_flush",size/(now()-start),"MiB/s");
    LARGE_INTEGER pos={};
    ok=ok && SetFilePointerEx(file,pos,nullptr,FILE_BEGIN);
    start=now();
    for(int i=0;i<size && ok;++i) ok=io(false,MiB)&&buf[0]==u32(i);
    if(ok) record("disk_seq_read",size/(now()-start),"MiB/s");
    for(int wr=0;wr<=1 && ok;++wr) {
        vector<double> times;
        const int ops=deep?192:32;
        times.reserve(ops);
        for(int i=0;i<ops && ok;++i) {
            pos.QuadPart=4096*(mix(r+=137)%u32(size*256));
            double t=now();
            ok=SetFilePointerEx(file,pos,nullptr,FILE_BEGIN)&&io(wr!=0,4096);
            times.push_back(1000*(now()-t));
        }
        if(ok) {
            record(wr?"disk_4k_write_median":"disk_4k_read_median",percentile(times,.50),"ms");
            record(wr?"disk_4k_write_p95":"disk_4k_read_p95",percentile(times,.95),"ms");
        }
    }
    CloseHandle(file); VirtualFree(buf,0,MEM_RELEASE);
    return ok;
}

// Time an actual archive extraction, executable copy and first/repeated starts.
// The child opens and validates the installed asset set; nothing is registered.
static int probe() {
    unsigned char block[65536];
    for(unsigned i=0;i<64;++i) {
        char name[24]; snprintf(name,sizeof(name),"asset%02u.dat",i);
        FILE *f=fopen(name,"rb"); if(!f) return 2;
        bool valid=fread(block,1,sizeof(block),f)==sizeof(block) && fgetc(f)==EOF;
        fclose(f);
        if(!valid) return 3;
        for(unsigned j=0;j<sizeof(block);++j) if(block[j] != ((j*17+i)&255)) return 4;
    }
    return 0;
}
static bool runChild(const wstring &app,const wstring &args) {
    STARTUPINFOW si={}; si.cb=sizeof(si);
    PROCESS_INFORMATION child={};
    wstring cmd=L"\""+app+L"\" "+args;
    if(!CreateProcessW(app.c_str(),cmd.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW,
                       nullptr,tempdir.c_str(),&si,&child)) return false;
    DWORD code=1;
    if(WaitForSingleObject(child.hProcess,30000)==WAIT_OBJECT_0) GetExitCodeProcess(child.hProcess,&code);
    else {TerminateProcess(child.hProcess,10); WaitForSingleObject(child.hProcess,2000);}
    CloseHandle(child.hThread); CloseHandle(child.hProcess);
    return code==0;
}
static bool installTest() {
    wchar_t src[MAX_PATH],system[MAX_PATH];
    if(!GetModuleFileNameW(nullptr,src,MAX_PATH)||!GetSystemDirectoryW(system,MAX_PATH)) return false;
    const auto exe=tempdir+L"\\App.exe", zip=tempdir+L"\\assets.zip";
    FILE *f=_wfopen(zip.c_str(),L"wb"); if(!f) return false;
    bool ok=fwrite(assets,1,sizeof(assets),f)==sizeof(assets);
    fclose(f);
    double t=now();
    ok=ok && runChild(wstring(system)+L"\\tar.exe",L"-xf assets.zip") && CopyFileW(src,exe.c_str(),TRUE);
    double install=now()-t;
    t=now();
    ok=ok && runChild(exe,L"--probe");
    if(ok) {
        record("portable_install",1000*install,"ms");
        record("first_start_load_assets",1000*(now()-t),"ms");
        t=now();
        ok=runChild(exe,L"--probe");
        if(ok) record("repeat_start_load_assets",1000*(now()-t),"ms");
    }
    for(unsigned i=0;i<64;++i) {
        wchar_t name[32]; swprintf(name,32,L"\\asset%02u.dat",i);
        DeleteFileW((tempdir+name).c_str());
    }
    DeleteFileW(zip.c_str()); DeleteFileW(exe.c_str());
    return ok;
}

static BOOL CALLBACK windowOfProcess(HWND window, LPARAM argument) {
    auto process=reinterpret_cast<PROCESS_INFORMATION*>(argument);
    DWORD id=0;
    GetWindowThreadProcessId(window,&id);
    if(id!=process->dwProcessId || !IsWindowVisible(window)) return TRUE;
    PostMessageW(window,WM_CLOSE,0,0);
    return FALSE;
}
static void launchWindowsApp() {
    wchar_t dir[MAX_PATH];
    if(!GetSystemDirectoryW(dir,MAX_PATH)) {fail("winver_start"); return;}
    auto exe=wstring(dir)+L"\\winver.exe";
    STARTUPINFOW si={}; si.cb=sizeof(si);
    si.dwFlags=STARTF_USESHOWWINDOW; si.wShowWindow=SW_SHOWNOACTIVATE;
    PROCESS_INFORMATION proc={};
    double t=now();
    if(!CreateProcessW(exe.c_str(),nullptr,nullptr,nullptr,FALSE,0,nullptr,nullptr,&si,&proc)) {
        fail("winver_start"); return;
    }
    bool seen=false;
    while(now()-t<6 && WaitForSingleObject(proc.hProcess,0)==WAIT_TIMEOUT) {
        if(!EnumWindows(windowOfProcess,reinterpret_cast<LPARAM>(&proc))) { seen=true; break; }
        Sleep(5);
    }
    if(seen) record("winver_first_window",(now()-t)*1000,"ms");
    else fail("winver_start");
    if(WaitForSingleObject(proc.hProcess,500)==WAIT_TIMEOUT) TerminateProcess(proc.hProcess,1);
    CloseHandle(proc.hThread); CloseHandle(proc.hProcess);
}

static bool graphicsTest() {
    ID3D11Device* device=nullptr;
    D3D_FEATURE_LEVEL level;
    HRESULT hr=D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_HARDWARE,nullptr,0,nullptr,0,
        D3D11_SDK_VERSION,&device,&level,nullptr);
    info("D3D11_hardware_device",SUCCEEDED(hr)?"available":"unavailable");
    if(device) device->Release();
    // Use legacy GL intentionally. The Microsoft software ICD can only do GL 1.1.
    // Time completed frames at a fixed resolution, not desktop presentation.
    constexpr int W=320,H=180;
    WNDCLASSW cls={}; cls.style=CS_OWNDC; cls.lpfnWndProc=DefWindowProcW;
    cls.hInstance=GetModuleHandleW(nullptr); cls.lpszClassName=L"BenchGL";
    RegisterClassW(&cls);
    auto win=CreateWindowW(cls.lpszClassName,L"BenchGL",WS_POPUP,0,0,W,H,
                           nullptr,nullptr,cls.hInstance,nullptr);
    if(!win) return false;
    auto dc=GetDC(win);
    PIXELFORMATDESCRIPTOR p={}; p.nSize=sizeof(p); p.nVersion=1;
    p.dwFlags=PFD_DRAW_TO_WINDOW|PFD_SUPPORT_OPENGL|PFD_DOUBLEBUFFER;
    p.iPixelType=PFD_TYPE_RGBA; p.cColorBits=24; p.cDepthBits=16;
    int format=ChoosePixelFormat(dc,&p);
    HGLRC ctx=(format && SetPixelFormat(dc,format,&p))?wglCreateContext(dc):nullptr;
    bool ok=ctx&&wglMakeCurrent(dc,ctx);
    if(ok) {
        DescribePixelFormat(dc,format,sizeof(p),&p);
        auto glString=[](GLenum name) {
            auto text=glGetString(name); return text?(const char*)text:"unavailable";
        };
        info("OpenGL_renderer",glString(GL_RENDERER));
        info("OpenGL_version",glString(GL_VERSION));
        info("GL_pixel_format",(p.dwFlags&PFD_GENERIC_FORMAT)&&!(p.dwFlags&PFD_GENERIC_ACCELERATED)?
            "Windows software renderer":"driver provided - check renderer");
        glViewport(0,0,W,H); glMatrixMode(GL_PROJECTION); glLoadIdentity();
        glOrtho(-20,20,-11.25,11.25,-50,50);
        glMatrixMode(GL_MODELVIEW); glEnable(GL_DEPTH_TEST);
        glReadBuffer((p.dwFlags&PFD_DOUBLEBUFFER)?GL_BACK:GL_FRONT);
        const auto mesh=glGenLists(1);
        glNewList(mesh,GL_COMPILE);
        glBegin(GL_QUADS);
        for(int x=-16;x<16;++x) for(int z=-16;z<16;++z) {
            const int h=1+int(mix(u32((x+18)*733+(z+17)*193))%5);
            glColor3ub(30,100+24*h,55);
            glVertex3i(x,h,z); glVertex3i(x+1,h,z); glVertex3i(x+1,h,z+1); glVertex3i(x,h,z+1);
            glColor3ub(110,80,50);
            glVertex3i(x,0,z+1); glVertex3i(x+1,0,z+1); glVertex3i(x+1,h,z+1); glVertex3i(x,h,z+1);
            glColor3ub(140,100,60);
            glVertex3i(x,0,z); glVertex3i(x,0,z+1); glVertex3i(x,h,z+1); glVertex3i(x,h,z);
        }
        glEnd(); glEndList();
        auto draw=[&](int k) {
            glClear(GL_COLOR_BUFFER_BIT|GL_DEPTH_BUFFER_BIT); glLoadIdentity();
            glRotatef(40,1,0,0); glRotatef(30.0f+0.25f*(k%120),0,1,0);
            glTranslatef(0,-2,0); glCallList(mesh); glFinish();
        };
        draw(0);
        unsigned char pixel[4]={}; glReadPixels(W/2,H/2,1,1,GL_RGBA,GL_UNSIGNED_BYTE,pixel);
        ok=glGetError()==GL_NO_ERROR && (pixel[0]||pixel[1]||pixel[2]);
        vector<double> ms;
        if(ok) {
            ms.reserve(500);
            double begin=now();
            do {
                double t=now(); draw(int(ms.size())); ms.push_back(1000*(now()-t));
            } while(ms.size()<500 && now()-begin<(deep?2.0:.55));
            double elapsed=now()-begin;
            ok=glGetError()==GL_NO_ERROR;
            if(ok) {
                record("GL_320x180",ms.size()/elapsed,"frames/s");
                record("GL_samples",ms.size(),"frames");
                record("GL_frame_median",percentile(ms,.5),"ms");
                if(ms.size()>=20) record("GL_frame_p95",percentile(ms,.95),"ms");
                else info("GL_frame_p95","insufficient frames");
            }
        }
        glDeleteLists(mesh,1); wglMakeCurrent(nullptr,nullptr);
    }
    if(ctx) wglDeleteContext(ctx);
    ReleaseDC(win,dc); DestroyWindow(win);
    UnregisterClassW(cls.lpszClassName,cls.hInstance);
    return ok;
}

struct Http {
    HINTERNET session=nullptr, conn=nullptr;
    bool wan;
    explicit Http(bool internet=false):wan(internet) {
        session=WinHttpOpen(L"QuickBench/1",WINHTTP_ACCESS_TYPE_NO_PROXY,nullptr,nullptr,0);
        if(!session) return;
        int timeout=wan?10000:3500;
        WinHttpSetTimeouts(session,timeout,timeout,timeout,timeout);
        conn=WinHttpConnect(session,wan?L"speed.cloudflare.com":host?L"127.0.0.1":L"10.0.2.4",
                            wan?443:host?18767:80,0);
    }
    ~Http() {
        if(conn) WinHttpCloseHandle(conn);
        if(session) WinHttpCloseHandle(session);
    }
    bool request(const wchar_t *method,const wstring& path,void *send=nullptr,DWORD len=0,
                 vector<unsigned char> *receive=nullptr) {
        if(!conn) return false;
        auto req=WinHttpOpenRequest(conn,method,path.c_str(),nullptr,nullptr,nullptr,
                                     wan?WINHTTP_FLAG_SECURE:0);
        if(!req) return false;
        DWORD disable=WINHTTP_DISABLE_REDIRECTS|WINHTTP_DISABLE_COOKIES;
        DWORD code=0,cb=sizeof(code);
        bool put=wcscmp(method,L"PUT")==0;
        bool ok=WinHttpSetOption(req,WINHTTP_OPTION_DISABLE_FEATURE,&disable,sizeof(disable))
             && WinHttpSendRequest(req,put?L"If-None-Match: *\r\n":nullptr,put?DWORD(-1):0,
                                   send,len,len,0)
             && WinHttpReceiveResponse(req,nullptr)
             && WinHttpQueryHeaders(req,WINHTTP_QUERY_STATUS_CODE|WINHTTP_QUERY_FLAG_NUMBER,
                                    nullptr,&code,&cb,nullptr)
             && (put?code==201:code>=200 && code<300);
        if(ok && receive) {
            size_t pos=0;
            while(ok && pos<receive->size()) {
                DWORD n=0;
                ok=WinHttpReadData(req,receive->data()+pos,DWORD(receive->size()-pos),&n) && n>0;
                pos+=n;
            }
            unsigned char extra; DWORD n=0;
            ok=ok && WinHttpReadData(req,&extra,1,&n) && n==0;
        }
        WinHttpCloseHandle(req);
        return ok;
    }
};
static bool networkTest(Http &http) {
    auto path=L"/QuickBench-"+token+L"-"+to_wstring(trial)+L".tmp";
    const DWORD bytes=(deep?16:4)*MiB;
    vector<unsigned char> sent(bytes),received(bytes);
    u32 r=53; for(auto &b:sent) b=(r=mix(r))&255;
    double t=now();
    if(!http.request(L"PUT",path,sent.data(),bytes)) return false;
    double upload=now()-t;
    t=now();
    bool ok=http.request(L"GET",path,nullptr,0,&received);
    double download=now()-t;
    vector<double> latency;
    for(int i=0;i<(deep?15:5);++i) {
        t=now();
        if(!http.request(L"HEAD",path)) break;
        latency.push_back((now()-t)*1000);
    }
    if(!http.request(L"DELETE",path)) info("cleanup","Remove QuickBench tmp file in Shared");
    if(!ok||sent!=received) return false;
    record("guest_to_shared",bytes*8e-6/upload,"Mbit/s");
    record("shared_to_guest",bytes*8e-6/download,"Mbit/s");
    if(!latency.empty()) record("shared_HEAD_median",percentile(latency,.5),"ms");
    return true;
}
static void internetTest() {
    Http wan(true);
    vector<unsigned char> received(8*MiB);
    double t=now();
    if(wan.request(L"GET",L"/__down?bytes=8388608",nullptr,0,&received))
        record("HTTPS_download_with_setup",received.size()*8e-6/(now()-t),"Mbit/s");
    else fail("HTTPS_download");
}
static bool exportResults(Http& http,const wstring &name) {
    FILE *f=_wfopen(resultPath.c_str(),L"rb"); if(!f) return false;
    vector<char> csv(1024*128);
    size_t n=fread(csv.data(),1,csv.size(),f);
    bool complete=feof(f)!=0;
    fclose(f);
    return n && complete && http.request(L"PUT",L"/"+name,csv.data(),DWORD(n));
}

int main(int argc,char** argv) {
    string focus;
    for(int i=1;i<argc;++i) {
        if(!strcmp(argv[i],"--probe")) return probe();
        if(!strcmp(argv[i],"--deep")) deep=true;
        else if(!strcmp(argv[i],"--internet")) online=true;
        else if(!strcmp(argv[i],"--unattended")) unattended=true;
        else if(!strcmp(argv[i],"--host")) host=true;
        else if(!strcmp(argv[i],"--only") && i+1<argc) {
            focus=argv[++i];
            if(focus!="cpu" && focus!="ram" && focus!="disk" && focus!="graphics"
               && focus!="install" && focus!="network") return 2;
        }
        else return 2;
    }
    if(!focus.empty() && (deep||online)) return 2;
    auto doTest=[&](const char *name){return focus.empty()||focus==name;};
#ifndef __aarch64__
    if(!host) {puts("PC build for functional checks only. Use --host.");return 2;}
#endif
    setvbuf(stdout,nullptr,_IONBF,0);
    QueryPerformanceFrequency(&freq);
    double start=now();
    SYSTEMTIME utc; GetSystemTime(&utc);
    wchar_t stamp[64];
    swprintf(stamp,64,L"%04u%02u%02u-%02u%02u%02u-%03u-%lu",utc.wYear,utc.wMonth,utc.wDay,
             utc.wHour,utc.wMinute,utc.wSecond,utc.wMilliseconds,GetCurrentProcessId());
    token=stamp;
    wstring name=(host?L"PC-":L"") + wstring(online?L"Internet-":deep?L"Deep-":L"Quick-")+token+L".csv";
    wchar_t path[MAX_PATH]={};
    if(!GetTempPathW(MAX_PATH,path)) return 2;
    tempdir=wstring(path)+L"QB-"+token;
    if(!CreateDirectoryW(tempdir.c_str(),nullptr)) return 2;
    if(host) { if(!GetCurrentDirectoryW(MAX_PATH,path)) return 2; }
    else if(FAILED(SHGetFolderPathW(nullptr,CSIDL_PERSONAL|CSIDL_FLAG_CREATE,nullptr,0,path))) return 2;
    auto directory=wstring(path)+L"\\BenchResults";
    CreateDirectoryW(directory.c_str(),nullptr);
    resultPath=directory+L"\\"+name;
    results=_wfopen(resultPath.c_str(),L"wb");
    if(!results) {puts("Cannot write to BenchResults");RemoveDirectoryW(tempdir.c_str());return 2;}
    fprintf(results,"sample,metric,value,unit\n");
    puts("\nWindows iOS | QuickBench 1.1");
    info("mode",online?"internet":deep?"deep":"quick");
    info("platform",host?"PC validation only":"Windows ARM64 guest");
    info("benchmark","1.1");
    info("focus",focus.empty()?"all":focus);
    MEMORYSTATUSEX m={}; m.dwLength=sizeof(m);
    if(GlobalMemoryStatusEx(&m)) {
        record("ram_total",double(m.ullTotalPhys)/MiB,"MiB");
        record("ram_available",double(m.ullAvailPhys)/MiB,"MiB");
    }
    SYSTEM_INFO sys; GetSystemInfo(&sys);
    workers=min(8u,unsigned(sys.dwNumberOfProcessors));
    record("logical_cpus",sys.dwNumberOfProcessors,"threads");
    record("screen_width",GetSystemMetrics(SM_CXSCREEN),"px");
    record("screen_height",GetSystemMetrics(SM_CYSCREEN),"px");
    Http local;
    int samples=deep&&!online?3:1;
    if(online) internetTest();
    else {
        if(doTest("cpu")) sink=tile(1);
        for(int i=1;i<=samples;++i) {
            trial=i;
            printf("\nPass %d/%d\n",i,samples);
            if(doTest("cpu")) { cpu(1,"cpu_single"); cpu(workers,"cpu_parallel"); }
            if(doTest("ram")) memoryTest();
            if(doTest("disk") && !diskTest()) fail("disk_unbuffered");
            if(doTest("install")) {
                puts("  Timing Windows About and a portable install...");
                launchWindowsApp();
                if(!installTest()) fail("install_or_start");
            }
            if(doTest("graphics")) {
                puts("  Checking 3D support and drawing terrain...");
                if(!graphicsTest()) fail("OpenGL_draw");
            }
            if(doTest("network")) {
                puts("  Testing the local Windows iOS shared folder...");
                if(!networkTest(local)) fail("shared_transfer");
            }
        }
        if(deep) {
            trial=-1;
            puts("\nMedians of all three passes");
            for(auto &v:values) if(int(v.second.size())==samples)
                record(v.first.c_str(),percentile(v.second,.5),units[v.first].c_str());
        }
    }
    trial=0;
    record("failed_checks",failures,"count");
    record("suite_elapsed",now()-start,"seconds");
    fclose(results);
    RemoveDirectoryW(tempdir.c_str());
    printf("\nSaved %ls\n",resultPath.c_str());
    if(exportResults(local,name)) puts(host?"Mock server received results.":"Also saved to Windows iOS > Shared.");
    else { puts("Shared unavailable. Use the local CSV above."); ++failures; }
    if(!unattended) {puts("Press Enter to close.");getchar();}
    return failures?1:0;
}
