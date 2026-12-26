"""Build the ARM64 test harness on Linux with the production engine."""
from pathlib import Path
import re
import subprocess

out=Path("build/armtest")
out.mkdir(parents=True,exist_ok=True)

# Only the host's allocation / memory protection and timer/statistics interfaces differ.
region=Path("host/jit_region.c").read_text()
region=region[region.index("int hv_jit_region_attach("):]
(out/"region-common.inc").write_text(region.replace("(void)region;", """if (start && words)
        sys_icache_invalidate((char*)start + region->rw_diff, words * sizeof(uint32_t));"""))
dispatch=Path("core/dispatch.c").read_text().replace("#include <mach/mach.h>", "")
before=dispatch.index("        /* How much of the interval")
after=dispatch.index('        fprintf(stderr, "  cache drops',before)
(out/"dispatch.c").write_text(dispatch[:before]+dispatch[after:])

for source in ("host/enter.S","tests/harness.S","tests/bench_programs.S","tests/jit_programs.S",
               "tests/mem_programs.S","tests/exc_programs.S","tests/operand_cases.s","tests/classify_cases.s"):
    # Preprocess the common assembler macros, then convert Mach-O external
    # labels and page relocations to the ELF spelling. Instructions are unchanged.
    text=subprocess.check_output(["clang","-E","-P","-x","assembler-with-cpp",source],text=True)
    text=re.sub(r'(?<![\w)])_(?=[\\a-zA-Z])','',text)
    text=re.sub(r'(\w+)@PAGEOFF',r':lo12:\1',text).replace("@PAGE","")
    (out/Path(source).name).write_text(text)

# Use QuickBench's unmodified computation, in its own self-contained guest text.
src=Path("tools/bench/bench.cpp").read_text()
tile=src[src.index("static u32 mix"):src.index("struct Worker")].replace("__declspec(noinline)","__attribute__((noinline))")
(out/"tile.cpp").write_text("using u32=unsigned;\n"+tile+"""
extern "C" void* memset(void* ptr,int c,unsigned long n){
    auto d=static_cast<unsigned char*>(ptr);
    for(unsigned long k=0;k<n;k++) d[k]=c;
    return ptr;
}
extern "C" u32 bench_terrain(){
    u32 sum=0;
    for(u32 i=1;i<=192;i++)sum+=tile(i);
    return sum;
}
""")
subprocess.run(["clang++","--target=aarch64-linux-gnu","-S","-O2","-ffixed-x18","-fno-stack-protector","-fno-exceptions",
                "-ffreestanding","-fno-builtin","-fno-unwind-tables","-fno-asynchronous-unwind-tables",
                out/"tile.cpp","-o",out/"tile.s"],check=True)
text=(out/"tile.s").read_text().replace("memset","terrain_zero")
text=re.sub(r'^\s*\.section\s+\.rodata.*$', '\n.text',text,flags=re.M)
text=text.split('.section\t".note.GNU-stack"')[0]
bench=(out/"bench_programs.S").read_text()
i=bench.rindex(".p2align 14")
(out/"bench_programs.S").write_text(bench[:i]+"""
PROGRAM terrain
    bl bench_terrain
END terrain
PROGRAM win_terrain
    bl bench_windows
END win_terrain
#include "../../tests/arm64/windows-terrain.inc"
#include "../../tests/arm64/workloads.inc"
#include "../../tests/arm64/single_workloads.inc"
"""+text+"\n.text\n"+bench[i:])
test=Path("tests/test_bench.c").read_text()
test=test.replace('DECLARE_PROGRAM(bench_calls);','DECLARE_PROGRAM(terrain);\nDECLARE_PROGRAM(win_terrain);\nDECLARE_PROGRAM(bench_calls);')
test=test.replace('TEST_PROGRAM(bench_loop),','TEST_PROGRAM(bench_loop), TEST_PROGRAM(terrain), TEST_PROGRAM(win_terrain),')
for name in ('bench_filter','bench_leaf','bench_pixels','bench_atomic','bench_vecptr',
             'bench_counted','bench_indexed','bench_intreg','bench_frame','bench_diamond','bench_indirect'):
    test=test.replace('DECLARE_PROGRAM(bench_calls);',f'DECLARE_PROGRAM({name});\nDECLARE_PROGRAM(bench_calls);')
    test=test.replace('TEST_PROGRAM(bench_copy),', f'TEST_PROGRAM(bench_copy), TEST_PROGRAM({name}),')
test=test.replace('m.chain = 1;', '''m.chain = 1;
    if(getenv("HV_GROUPS"))hv_knob[HV_K_GROUPS]=atoi(getenv("HV_GROUPS"));
    if(getenv("HV_SUPERBLOCKS"))hv_knob[HV_K_SUPERBLOCKS]=atoi(getenv("HV_SUPERBLOCKS"));''')
test=test.replace('failed += bad;', '''if (strstr(p->name,"terrain")) {
            if (jit.x[0] != native.x[0] || jit.x[0]!=2321190) return 1;
            printf("terrain checksum %llu\\n",(unsigned long long)jit.x[0]);
        }
        failed += bad;''')
(out/"test_bench.c").write_text(test)
