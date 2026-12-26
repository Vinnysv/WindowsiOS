// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <vector>

namespace gfx {
using std::string;
using std::vector;
struct V4 {float x,y,z,w;};
struct Vertex {V4 p,n,c;};
static_assert(sizeof(Vertex)==48);
enum Job { Scroll, City, HD, Calls, Fill, Compute, Upload, Count };
struct Scene { const char *key,*label; unsigned width,height; };
constexpr Scene scenes[]={
    {"scroll","2D layers",640,360},{"city","3D city",640,360},
    {"hd","3D city HD",1280,720},{"calls","576 draws",640,360},
    {"fill","6 alpha layers",1280,720},{"compute","Compute",0,0},
    {"upload","Texture upload",512,512}
};
constexpr unsigned cells=65536, side=512, towers=24*24, batch=4;
inline double now(){return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();}
inline double pct(vector<double> v, double fraction) {
    if(v.empty())throw std::runtime_error("Empty timing sample");
    std::sort(v.begin(),v.end());
    return v.at(size_t(std::ceil(fraction*v.size()))-1);
}
struct Report {
    string rows="sample,metric,value,unit\n", summary;
    int pass=0;
    void info(string key, string value){
        for(char& c:value)if(c==','||c=='"'||c=='\n'||c=='\r')c=' ';
        if(value.size()>160)value.resize(160);
        if(!value.empty()&&string("=+-@").find(value[0])!=string::npos)value.insert(0,"'");
        rows+=std::to_string(pass)+","+key+","+value+",text\n";
    }
    void num(string key,double value,string unit){
        if(!std::isfinite(value)||value<0)throw std::runtime_error("Invalid measurement");
        rows+=std::to_string(pass)+","+key+","+std::to_string(value)+","+unit+"\n";
    }
    void timings(const string& name, const vector<double>& ms){
        num(name+"_p50",pct(ms,.5),"ms");
        num(name+"_p95",pct(ms,.95),"ms");
        num(name+"_worst",pct(ms,1),"ms");
        num(name+"_samples",ms.size(),"count");
        num(name+"_over33",std::count_if(ms.begin(),ms.end(),[](double n){return n>1000.0/30;}),"count");
    }
};
inline V4 iterate(V4 x) {
    for(int i=0;i<32;i++){
        float a=.87f*x.x-.31f*x.y, b=.31f*x.x+.87f*x.y;
        x={a+.016f*x.z,b+.016f*x.w,.991f*x.z+.011f,.987f*x.w+.013f};
    }
    return x;
}
struct Data {
    vector<Vertex> city,scroll,fill;
    vector<unsigned> pixels;
    vector<V4> states;
    static void quad(vector<Vertex>& v,V4 a,V4 b,V4 c,V4 d,V4 n,V4 color){
        auto add=[&](V4 p,float u,float t){p.w=u;n.w=t;v.push_back({p,n,color});};
        add(a,0,0);add(b,1,0);add(c,1,1);add(c,1,1);add(d,0,1);add(a,0,0);
    }
    static void rect(vector<Vertex>& v,float x,float y,float w,float h,V4 c){
        quad(v,{x,y,0,0},{x+w,y,0,0},{x+w,y+h,0,0},{x,y+h,0,0},{0,1,0,0},c);
    }
    Data():pixels(side*side),states(cells) {
        for(unsigned i=0;i<cells;i++)states[i]={float(i%53)/53,float(i%97)/97,.1f,.7f};
        for(unsigned y=0;y<side;y++)for(unsigned x=0;x<side;x++){
            unsigned v=(x%64<7 || y%48<6)?148:243;
            pixels[y*side+x]=v*0x010101u|0xff000000u;
        }
        for(int i=0;i<6;i++)rect(fill,-1,-1,2,2,{.12f+.135f*i,.8f-.08f*i,.9f,.42f});
        for(int i=0;i<18;i++)for(int j=0;j<6;j++){
            float x=-.985f+j*.33f, y=-1.69f+i*.19f;
            rect(scroll,x+.007f,y-.011f,.31f,.17f,{0,0,0,.35f});
            rect(scroll,x,y,.31f,.17f,{.16f,.26f,.37f,.94f});
            rect(scroll,x+.02f,y+.034f,.055f,.1f,{.22f+(i%4)*.16f,.8f,.68f,.98f});
            for(int k=0;k<3;k++)rect(scroll,x+.095f,y+.04f+k*.042f,.095f+.024f*((i+j+k)%5),.016f,{.8f,.86f,.94f,.8f});
        }
        for(int i=0;i<24;i++)for(int j=0;j<24;j++){
            float x=(j-11.5f)*.052f,z=(i-11.5f)*.052f,r=.021f;
            unsigned h=(i*227+j*157+i*j*31)%121;
            float y=.025f+.0019f*h;
            V4 c={.15f+.04f*(h%9),.47f+.043f*(h%10),.94f,1};
            V4 a{x-r,0,z-r,0}, b{x+r,0,z-r,0}, f{x+r,0,z+r,0}, g{x-r,0,z+r,0};
            V4 A=a,B=b,F=f,G=g; A.y=B.y=F.y=G.y=y;
            quad(city,a,b,B,A,{0,0,-1,0},c);quad(city,b,f,F,B,{1,0,0,0},c);
            quad(city,f,g,G,F,{0,0,1,0},c);quad(city,g,a,A,G,{-1,0,0,0},c);
            quad(city,A,B,F,G,{0,1,0,0},{1,.75f,.4f,1});quad(city,g,f,b,a,{0,-1,0,0},c);
        }
    }
};
inline V4 params(Job job,unsigned frame) {
    float a=.3f+float(frame%600)*.010472f;
    return {std::cos(a),std::sin(a),job==Scroll?1.f:job==Fill?2.f:0.f,.52f*std::sin(3*a)};
}
// Wall time covers API submission and completed work. Separate one-frame
// samples from throughput at four operations per completion fence.
template<class Submit> void measure(Report& r, Job j, Submit submit, bool smoke=false){
    const auto& s=scenes[j];
    string key=s.key;
    vector<double> ms;
    submit(0,1);
    double start=now();unsigned frame=1;
    do {
        double a=now();submit(frame++,1);ms.push_back((now()-a)*1000);
    } while(!smoke && ms.size()<256 && (ms.size()<6 || now()-start<.18) && now()-start<1.25);
    r.timings(key,ms);
    unsigned n=0;start=now();
    do {
        submit(frame,batch);frame+=batch;n+=batch;
    }while(!smoke && n<4096 && now()-start<.34);
    double rate=n/(now()-start);
    string unit="frames/s";
    if(j==Compute){rate*=cells/1e6;unit="Mstates/s";}
    if(j==Upload)unit="MiB/s"; // exactly 1 MiB per transfer
    r.num(key+"_rate",rate,unit);r.num(key+"_ops",n,"count");
    char buf[128];
    std::snprintf(buf,sizeof(buf),"%-14s %8.1f  %s\n",s.label,rate,unit.c_str());
    r.summary+=buf;
}
} // namespace gfx
