"""Small native-vs-JIT programs for register, call, and exclusive regions."""


def _registers():
    # Use the same accesses with a cold TLB, warm mappings, and a page seam.
    # A control transfer places the whole candidate at a fresh block boundary.
    for i, (offset, warm) in enumerate(((512, False), (512, True),
                                        (4056, True), (4077, False))):
        prefix = [f"add x9,x0,#{offset}"]
        if warm:
            prefix += ["str x12,[x9]", "str x13,[x9,#80]"]
        prefix += ["cmp x12,x13", "b 1f", ".p2align 7", "1:"]
        # Rotate stolen registers across load results, live inputs, partial
        # writes, and pair operands.  NZCV and displaced guest GPRs are live.
        regs = [6, 7, 15, 28]
        a, b, c, d = regs[i:] + regs[:i]
        read = [
            f"ldr x{a},[x9]", f"adc x{b},x{a},x{b}",
            f"ldp x{c},x{d},[x9,#8]", f"eor x{a},x{d},x{a}",
            f"ldrsw x{d},[x9,#32]", f"movk x{b},#0x3456,lsl #32",
            f"add x{a},x{b},x{a}", f"ldurb w{b},[x9,#7]",
            f"bfi x{d},x{b},#8,#13", f"ldr w{c},[x9,#64]",
            f"add x{b},x{c},x{d}", f"eor x{c},x{a},x{b}",
        ]
        write = [
            f"str x{a},[x9]", f"adc x{b},x{a},x{b}",
            f"str w{b},[x9,#20]", f"eor x{c},x{b},x{c}",
            f"stp x{d},x{c},[x9,#32]", f"movk x{d},#0x4567,lsl #16",
            f"add w{a},w{c},w{d}", f"stur x{d},[x9,#35]",
            f"eor x{b},x{a},x{d}", f"str x{b},[x9,#72]",
        ]
        mixed = [
            f"ldr x{a},[x9]", f"adc x{b},x{a},x{c}",
            f"str x{b},[x9,#32]", f"eor x{c},x{a},x{b}",
            f"ldur w{d},[x9,#34]", f"add x{a},x{c},x{d}",
            f"stp x{a},x{d},[x9,#64]", f"ldr x{b},[x9,#72]",
            f"add x{c},x{a},x{b}", "ldr x9,[x9,#64]",
        ]
        for kind, body in (("read", read), ("write", write), ("mixed", mixed)):
            yield f"reg_{kind}{i}", prefix + body
    yield "reg_sp", [
        "sub sp,sp,#64", "stp x2,x3,[sp]", "b 1f", ".p2align 7",
        "1: ldr x6,[sp]", "add x7,sp,#8", "ldr xzr,[sp,#8]",
        "eor x15,x6,xzr", "str xzr,[sp,#24]", "sub x28,x7,#8",
        "ldp x6,x7,[sp]", "eor x6,x6,x7", "ldr x15,[sp,#24]",
        "add sp,sp,#64",
    ]


def _leaves():
    # The call and the entire leaf fit in one aligned 128-byte window.
    # Observe the real return PC in both the caller and the callee. ADR must
    # use the callee instruction's address even if the body has been inlined.
    bodies = {
        "empty": [],
        "lr": ["mov x6,x30", "adc x15,x6,x7", "eor x28,x15,x6"],
        "pc": ["adr x7,2b", "adr x28,3f", "sub x6,x7,x30", "adds x15,x28,x6"],
        "flags": ["adcs x28,x15,x7", "csel x6,x7,x28,cs", "subs w7,w6,#13"],
        "limit": ["eor x6,x6,x7", "add x7,x6,x15"] * 6,
        # Unsupported shapes must preserve ordinary call/return semantics.
        "long": ["add x6,x6,#1"] * 13,
        "newlr": ["add x30,x30,#4"],  # return to the second instruction
        "nested": ["mov x20,x30", "bl 4f", "mov x30,x20"],
    }
    for name, body in bodies.items():
        yield f"leaf_{name}", [
            "b 1f", ".p2align 7", "1: cmp x3,x4", "bl 2f",
            "add x10,x10,#1", "adc x11,x30,x10", "b 3f", "2:",
            *body, "ret", "4: add x7,x7,x30", "ret", "3: mov x21,x30",
        ]


def _exclusives():
    # The retry loop is idempotent on spurious STXR failure. Compare the
    # completed operation, never the number of exclusive attempts.
    for size, suffix, r in ((1, "b", "w"), (2, "h", "w"), (4, "", "w"), (8, "", "x")):
        for ordered in (False, True):
            ld = ("ldaxr" if ordered else "ldxr") + suffix
            st = ("stlxr" if ordered else "stxr") + suffix
            prefix = [f"add x1,x0,#{4096-size if ordered else 128}", "add x8,x0,#512"]
            if ordered:
                prefix += ["str x11,[x0,#4088]"]
            # Leave a preceding reservation live. After the retry succeeds,
            # the following unmatched STXR must fail and preserve [x8].
            yield f"llsc_{size}_{int(ordered)}", prefix + [
                "cmp x11,x12", "b 1f", ".p2align 7", "1: ldxr x9,[x8]",
                f"2: {ld} {r}3,[x1]", f"add {r}3,{r}3,#17",
                f"{st} w4,{r}3,[x1]", "cbnz w4,2b",
                "stxr w5,x13,[x8]", "adc x14,x3,x4",
            ]
        yield f"atomic_sub_{size}", [
            "add x1,x0,#512", "cmp x4,x5", "b 1f", ".p2align 7",
            f"1: ldaxr{suffix} {r}3,[x1]", f"sub {r}3,{r}3,#256",
            f"stlxr{suffix} w15,{r}3,[x1]", "cbnz x15,1b", "adc x8,x3,x15",
        ]
        yield f"llsc_cold_{size}", [
            "add x1,x0,#1024", "cmp x5,x12", "b 1f", ".p2align 7",
            f"1: ldaxr{suffix} {r}3,[x1]", f"eor {r}3,{r}3,{r}8",
            f"add {r}10,{r}3,#7", f"stxr{suffix} w4,{r}10,[x1]",
            "cbnz w4,1b", "adc x14,x10,x4",
        ]
    for r in ("w", "x"):
        for ld, st in (("ldxp", "stxp"), ("ldaxp", "stlxp")):
            yield f"llsc_{ld}_{r}", [
                "add x28,x0,#4080", "stp x10,x11,[x28]", "cmp x12,x9",
                "b 1f", ".p2align 7", f"1: {ld} {r}3,{r}4,[x28]",
                f"add {r}3,{r}3,#3", f"eor {r}4,{r}4,{r}3",
                f"{st} w15,{r}3,{r}4,[x28]", "cbnz w15,1b",
                f"stxp w5,{r}10,{r}11,[x28]", "adc x14,x3,x4",
            ]


def _branches():
    for test in ("tbz w6,#0", "tbnz w6,#1", "cbz w6", "cbnz w6"):
        yield f"backedge_{test.split()[0]}", [
            "mov w6,#29", "b 1f", ".p2align 7", "1: subs w6,w6,#1",
            "b.eq 2f", f"{test},1b", "add x7,x7,#7", "b 1b", "2: cset w15,eq",
        ]


def cases():
    return [*_registers(), *_leaves(), *_exclusives(), *_branches()]
