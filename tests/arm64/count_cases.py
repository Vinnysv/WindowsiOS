"""Bounded single-worker loops for test_mem's native and translated runs."""


def _counted():
    # Give the header a distinct translation entry and warm its data page.
    # Changing the alignment by one tests both the final legal byte and
    # fallback for a multi-byte operation straddling two pages.
    for i, trips in enumerate((1, 2, 7, 8, 9, 31, 63, 64, 65, 129)):
        reverse = i % 2
        countdown = i % 3 == 0
        r = "w" if i % 4 < 2 else "x"
        start, stop = (trips, 0) if countdown else (1, trips + 1)
        bump = "sub" if countdown else "add"
        cmp = f"cmp {r}17,{r}1" if reverse else f"cmp {r}1,#{stop}"
        edge = (1024, trips, max(0, trips - 1))[i % 3]
        yield f"count_byte_{trips}", [
            "add x10,x0,#8192", f"sub x10,x10,#{edge}", "strb wzr,[x10]",
            f"mov {r}1,#{start}", f"mov {r}17,#{stop}", "b 1f", ".p2align 7",
            "1: add w13,w1,w13", "eor w13,w13,w13,lsl #13", "tst w13,#0xe",
            "ccmp x1,#6,#0,eq", f"{bump} {r}1,{r}1,#1", "cset w2,lo",
            cmp, "strb w2,[x10],#1", "b.ne 1b", "adc x3,x10,x13",
        ]

    # Every wrap case finishes in seven iterations, including count zero.
    for r in ("x", "w"):
        for bump, start, stop in (("add", -4, 3), ("sub", 0, -7)):
            yield f"count_wrap_{r}_{bump}", [
                "add x9,x0,#1024", "str x3,[x9]", f"mov {r}2,#{start}",
                f"mov {r}3,#{stop}", "b 1f", ".p2align 7",
                f"1: {bump} {r}2,{r}2,#1", "eor x4,x2,x4", f"cmp {r}2,{r}3",
                "str x4,[x9],#8", "b.ne 1b", "adc x8,x2,x9",
            ]

    for i, op in enumerate(("strh w2", "ldr x2", "stp x2,x4", "ldp x2,x4")):
        stride = (2, 8, 16, 16)[i]
        for edge in (512, 3 * stride, 3 * stride - 1):
            yield f"count_wide_{i}_{edge}", [
                "add x9,x0,#16384", f"sub x9,x9,#{edge}", "strb w3,[x9]",
                "mov x11,#21", "mov x12,#9", "b 1f", ".p2align 7",
                f"1: {op},[x9],#{stride}", "add x4,x2,x4", "sub x11,x11,#1",
                "cmp x12,x11", "b.ne 1b", "adc x8,x4,x11",
            ]

    # Side exits can bypass the memory operation or leave just after it.
    for limit in (0, 1, 7, 16):
        yield f"count_break_{limit}", [
            "add x9,x0,#4096", "sub x9,x9,#8", "mov x2,#0", f"mov x3,#{limit}",
            "b 1f", ".p2align 7", "1: cmp x2,x3", "b.hs 2f", "add x2,x2,#1",
            "strb w2,[x9],#1", "cmp x2,#16", "b.ne 1b", "2: adc x8,x9,x2",
        ]


def _indexed():
    for base, trips, edge in ((6, 1, 0), (7, 7, 7), (15, 53, 512), (18, 8, 3),
                              (28, 127, 57), (10, 16, 257)):
        yield f"indexed_copy_{base}", [
            f"add x{base},x0,#12288", f"sub x{base},x{base},#{edge}",
            f"strb wzr,[x{base}]", "mov x17,#0", f"mov x0,#{trips}",
            "b 1f", ".p2align 7", "1: add w13,w17,w13", "add x1,x17,#1",
            "tst w13,#14", "cset w2,ne", "cmp x1,#6", "cset w3,lo", "orr w2,w2,w3",
            "cmp x0,x1", f"strb w2,[x{base},x17]", "mov x17,x1",
            "b.ne 1b", f"adc x4,x{base},x17",
        ]

    for shift, suffix, r in ((0, "b", "w"), (1, "h", "w"), (2, "", "w"), (3, "", "x")):
        for sign, step, edge in ((1, 1, 2048), (-1, 2, 65), (1, 4, 123)):
            # Indices stay in [0, 256], even when traversing backwards.
            inc, start, limit = ("add", 0, 64 * step) if sign > 0 else ("sub", 64 * step, 0)
            addr = f"[x15,x9,lsl #{shift}]"
            yield f"indexed_rmw_{shift}_{inc}_{step}", [
                "add x15,x0,#24576", f"sub x15,x15,#{edge}", f"mov x9,#{start}",
                f"str{suffix} {r}5,{addr}", "b 1f", ".p2align 7",
                f"1: ldr{suffix} {r}4,{addr}", "eor x4,x4,x9", f"str{suffix} {r}4,{addr}",
                f"{inc} x9,x9,#{step}", f"cmp x9,#{limit}", "b.ne 1b", "adc x5,x4,x9",
            ]

    # Negative controls with a second index update or a changing bound.
    # Each loop runs exactly 8 times.
    yield "indexed_two_bumps", [
        "mov x9,#0", "b 1f", ".p2align 7", "1: strb w4,[x0,x9]", "add x9,x9,#1",
        "add x9,x9,#2", "cmp x9,#24", "b.ne 1b", "adc x8,x4,x9",
    ]
    yield "indexed_bound_changes", [
        "mov x9,#0", "mov x10,#16", "b 1f", ".p2align 7", "1: strb w4,[x0,x9]",
        "add x9,x9,#1", "sub x10,x10,#1", "cmp x10,x9", "b.ne 1b", "adc x8,x4,x9",
    ]


def cases():
    return [*_counted(), *_indexed()]
