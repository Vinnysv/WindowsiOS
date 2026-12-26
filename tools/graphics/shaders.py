"""Emit matching Metal shader source and offline-compiled Direct3D shaders."""
from pathlib import Path
import sys
root=Path(__file__).resolve().parents[2]
vertex="""
    float3 p=v.p.xyz;
    float3 n=v.n.xyz;
    if (t.z<0.5) {
        float x=p.x*t.x+p.z*t.y;
        float z=p.z*t.x-p.x*t.y;
        float light=.36+.64*saturate(dot(n,float3(.36,.8,-.48)));
        float depth=.5+z*.4-p.y*.25;
        o.pos=float4(x*1.14,(p.y-.11)*1.59+z*1.01,depth,1.);
        o.tint=float4(v.c.rgb*light*(1.-.27*depth),1.);
    } else {
        o.pos=float4(p.x,p.y+(t.z<1.5?t.w:0.),0.,1.);
        o.tint=v.c;
    }
    o.uv=float2(v.p.w,v.n.w);
    return o;
"""
compute="""
    for (uint i=0;i<32;i++) {
        float a=.87*x.x-.31*x.y, b=.31*x.x+.87*x.y;
        x=float4(a+.016*x.z,b+.016*x.w,.991*x.z+.011,.987*x.w+.013);
    }
"""
if sys.argv[1]=="metal":
    source="""
#include <metal_stdlib>
using namespace metal;
struct Vertex { float4 p,n,c; };
struct Out { float4 pos [[position]]; float4 tint; float2 uv; };
vertex Out vs(uint id [[vertex_id]],device const Vertex* vertices [[buffer(0)]],
              constant float4 &t [[buffer(1)]]) {
    Vertex v=vertices[id]; Out o;
"""+vertex+"""
}
fragment float4 ps(Out v [[stage_in]],texture2d<float> tex [[texture(0)]]) {
    constexpr sampler s(filter::linear,address::clamp_to_edge);
    return tex.sample(s,v.uv)*v.tint;
}
kernel void simulate(uint id [[thread_position_in_grid]],device const float4 *src [[buffer(0)]],
                     device float4 *dst [[buffer(1)]]) {
    float4 x=src[id];
"""+compute+"""
    dst[id]=x;
}
"""
    out=root/"build/reference"
    out.mkdir(parents=True,exist_ok=True)
    (out/"graphics.metal").write_text(source,encoding="ascii")
elif sys.argv[1]=="windows":
    import ctypes as c
    from ctypes import wintypes as w
    src="""
struct Vertex { float4 p: POSITION; float4 n: NORMAL; float4 c: COLOR; };
struct Out { float4 pos:SV_POSITION; float4 tint:COLOR; float2 uv:TEXCOORD; };
cbuffer Frame:register(b0){float4 t;}
Out vs(Vertex v) { Out o;
"""+vertex+"""
}
Texture2D tex:register(t0);
SamplerState s:register(s0);
float4 ps(Out v):SV_TARGET {return tex.Sample(s,v.uv)*v.tint;}
"""
    cs="""
StructuredBuffer<float4> inputState:register(t0);
RWStructuredBuffer<float4> outputState:register(u0);
[numthreads(64,1,1)]
void simulate(uint3 threadID:SV_DispatchThreadID) {
    uint id=threadID.x;
    float4 x=inputState[id];
"""+compute+"""
    outputState[id]=x;
}
"""
    ptr=c.c_void_p
    compile=c.WinDLL("d3dcompiler_47.dll",winmode=0x800).D3DCompile
    compile.argtypes=[c.c_char_p,c.c_size_t,c.c_char_p,ptr,ptr,c.c_char_p,c.c_char_p,
                       w.UINT,w.UINT,c.POINTER(ptr),c.POINTER(ptr)]
    compile.restype=w.LONG
    def contents(blob):
        vt=c.cast(blob,c.POINTER(c.POINTER(ptr)))[0]
        def call(i,typ):return c.WINFUNCTYPE(typ,ptr)(vt[i])(blob)
        data=c.string_at(call(3,ptr),call(4,c.c_size_t))
        call(2,w.ULONG)
        return data
    out=root/"build/bench"
    out.mkdir(parents=True,exist_ok=True)
    with (out/"graphics.inc").open("w") as f:
        for name,target,hlsl in (("vs","vs_4_0",src),("ps","ps_4_0",src),("simulate","cs_5_0",cs)):
            code,error=ptr(),ptr()
            data=hlsl.encode("ascii")
            hr=compile(data,len(data),None,None,None,name.encode(),target.encode(),1<<15,0,c.byref(code),c.byref(error))
            if error:print(contents(error).decode("ascii","replace"))
            if hr<0:raise RuntimeError(name)
            b=contents(code)
            assert b.startswith(b"DXBC")
            f.write("static const unsigned char "+name+"Code[]={"+",".join(map(str,b))+"};\n")
else:raise SystemExit("Choose windows or metal")
