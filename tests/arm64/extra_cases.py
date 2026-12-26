"""Generate replayable boundary and dependency tests for native/JIT comparison.

Only invoked by the Linux runner, with temporary sources under build/.
The original test compares all guest register results and the whole data
buffer in the helper, translated RAM and translated MMU modes.
"""
from pathlib import Path
from random import Random
import loop_cases, region_cases, count_cases, flow_cases, copy_cases
rng=Random(174923)
out=Path("build/armtest")
asm=(out/"mem_programs.S").read_text()
test=Path("tests/test_mem.c").read_text()
blocks=[]
names=[]
for i in range(64):
    name=f"streams{i:02d}"
    names.append(name)
    block=[f"PROGRAM {name}"]
    s=rng.choice((1,2,4,8))
    ld,st,reg={1:("ldrb","strb","w"),2:("ldrh","strh","w"),
               4:("ldr","str","w"),8:("ldr","str","x")}[s]
    steps=rng.choice((2,3,4,7,8,9,15,16,17,23,24,29,63,64,81,127))
    pos=rng.choice((0,s,8*s,128*s))
    stride=rng.choice((-s,s))
    second=rng.choice((-s,s))
    block += ["add x1,x0,#8192",f"sub x1,x1,#{pos}","add x2,x0,#20480",
              f"sub x2,x2,#{rng.choice((0,64,2*s,5*s))}",f"mov w3,#{steps}"]
    block += [f"1: {ld} {reg}4,[x1],#{stride}", "eor x4,x4,x3"]
    if i%3==0:
        block += [f"{st} {reg}4,[x1,#{-stride}]"]
    elif i%3==1:
        block += [f"{st} {reg}4,[x2],#{second}"]
    else:
        block += [f"{st} {reg}4,[x2]",f"{'add' if second>0 else 'sub'} x2,x2,#{s}"]
    block += ["subs w3,w3,#1","b.ne 1b"]
    # Fresh ALU regions with dependencies and partial register writes.
    block += ["mov x15,x4","eor x6,x15,x2","movk x15,#0x2345,lsl #32",
              "add x7,x6,x15","bfi x6,x7,#8,#12","eor x7,x7,x6"]
    # Repeated narrow or wide runs with all reserved GPRs as operands.
    block += ["add x9,x0,#12288",f"sub x9,x9,#{rng.choice((0,19,48,1024,3011))}"]
    offsets=[rng.randrange(0,3000 if i%2 else 192) for _ in range(8)]
    for r,off in zip((4,5,6,7,15,28,10,11),offsets):
        block.append(f"strb w{r},[x9,#{off}]")
    for r,off in zip((11,10,28,15,7,6,5,9),offsets[::-1]):
        block.append(f"ldrb w{r},[x9,#{off}]")
    block += [f"END {name}"]
    blocks.append("\n".join(block))
for name, body in loop_cases.cases() + region_cases.cases() + count_cases.cases() + flow_cases.cases() + copy_cases.cases():
    if name in names:
        raise ValueError(name)
    names.append(name)
    blocks.append("\n".join([f"PROGRAM {name}",*body,f"END {name}"]))
idx=asm.rindex(".p2align 14")
(out/"mem_programs.S").write_text(asm[:idx]+"\n"+"\n".join(blocks)+"\n"+asm[idx:])
test=test.replace("DECLARE_PROGRAM(streams);","DECLARE_PROGRAM(streams);\n"+
                   "\n".join(f"DECLARE_PROGRAM({x});" for x in names))
test=test.replace("TEST_PROGRAM(streams),","TEST_PROGRAM(streams),\n"+
                  "\n".join(f"TEST_PROGRAM({x})," for x in names))
test=test.replace('static void mmu_on(HvCpu *cpu) {', '''static void run_user(HvCpu *cpu) {
    cpu->el = cpu->spsel = 0;
}
static void mmu_on(HvCpu *cpu) {''').replace('mode == 2 ? mmu_on : NULL',
    'mode == 2 ? mmu_on : (mode == 1 && getenv("HV_TEST_EL0") && '
    '(!strncmp(p->name,"copy_",5) || !strncmp(p->name,"dense_",6)) ? run_user : NULL)')
(out/"test_mem.c").write_text(test)
