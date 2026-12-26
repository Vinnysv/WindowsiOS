"""Native/JIT differential cases for byte-count loops and dense memory reads."""


def _wide():
    # For HS, subtraction may end at exactly zero and take another lap.
    # HI stops at equality. A starting count below the stride still executes
    # one lap and leaves the wrapped counter and the SUBS flags observable.
    for width in (64, 128):
        for reverse in (False, True):
            for branch in ("hs", "hi"):
                for i, budget in enumerate((0, width - 1, width, width + 1,
                                             31 * width, 32 * width + 7, 66 * width)):
                    trips = (budget // width + 1 if branch == "hs" else
                             max(1, (budget + width - 1) // width))
                    src = (24576 if reverse else 8192) - (0, 1, 32, 13)[i % 4]
                    dst = (49152 if reverse else 32768) - (0, 57, 16)[i % 3]
                    if i >= 5:
                        # The opposite alias directions distinguish a whole
                        # buffer move from the guest's per-lap access order.
                        dst = src + (48 if (i == 5) ^ reverse else -48)
                    for p in (src, dst):
                        low = p - width * trips if reverse else p
                        assert 0 < low and low + width * trips <= 65536
                    count = "x3" if i % 2 else "w3"
                    dec = f"subs {count},{count},#{width}"
                    body = [
                        f"mov x1,#{src}", "add x1,x0,x1",
                        f"mov x2,#{dst}", "add x2,x0,x2", f"mov {count},#{budget}",
                        f"ldurb w8,[x1,#{-1 if reverse else 0}]",
                        f"sturb w8,[x2,#{-1 if reverse else 0}]",
                        "b 1f", ".p2align 7", "1:",
                    ]
                    if reverse:
                        body += [f"sub x1,x1,#{width}", f"sub x2,x2,#{width}",
                                 "prfum pldl1keep,[x1,#-96]"]
                    else:
                        body += ["prfm pldl1keep,[x1,#256]"]
                    for op, ptr in (("ldp", "x1"), ("stp", "x2")):
                        for off in range(0, width, 32):
                            q = off // 16
                            body += [f"{op} q{q},q{q+1},[{ptr},#{off}]"]
                        if not reverse:
                            body += [f"add {ptr},{ptr},#{width}"]
                        if ptr == "x1":
                            body += ["prfm pstl1keep,[x2,#128]"]
                            if i % 2:
                                body += [dec]
                    if not i % 2:
                        body += [dec]
                    body += [f"b.{branch} 1b", "adc x9,x1,x2", "cset x4,eq",
                             "cset x5,mi", "eor x10,x9,x3"]
                    yield f"copy_{width}_{int(reverse)}_{branch}_{i}", body


def _structures():
    for i, phase in enumerate((0, 1, 7, 31, 32, 63, 64, 127, 128)):
        count = "w3" if i % 2 else "x3"
        yield f"copy_struct_{i}", [
            "add x1,x0,#8192", f"sub x1,x1,#{phase}",
            "add x2,x0,#32768", f"sub x2,x2,#{128-phase}",
            f"mov {count},#{32*128+i}", "b 1f", ".p2align 7", "1:",
            "prfm pldl1keep,[x1,#192]",
            "ld1 {v0.16b-v3.16b},[x1],#64", "ld1 {v4.16b-v7.16b},[x1],#64",
            f"subs {count},{count},#128", "prfm pstl1keep,[x2,#192]",
            "st1 {v0.16b-v3.16b},[x2],#64", "st1 {v4.16b-v7.16b},[x2],#64",
            "b.hs 1b" if i % 2 else "b.hi 1b", "adc x10,x1,x2", "cset w11,eq",
        ]

        # Start the structure cold with an ordinary or displaced address.
        a, b = (("x1", "x2"), ("x6", "x7"), ("x15", "x28"))[i % 3]
        yield f"dense_vec_{i}", [
            f"add {a},x0,#8192", f"sub {a},{a},#{phase}",
            f"add {b},x0,#32768", f"sub {b},{b},#{phase+8}", "cmp x0,x0",
            f"ld2 {{v0.16b,v1.16b}},[{a}],#32", f"st2 {{v0.16b,v1.16b}},[{b}],#32",
            f"ld1 {{v4.16b-v7.16b}},[{a}],#64", f"st1 {{v4.16b-v7.16b}},[{b}],#64",
            f"ld1 {{v8.b}}[3],[{a}],#1", f"st1 {{v8.b}}[3],[{b}],#1",
            f"adc x10,{a},{b}",
        ]


def _dense():
    for i, room in enumerate((0, 1, 3, 4, 7, 8, 15, 16, 31, 32, 79)):
        # W8 is also the destination. Signed extension must see the old W8
        # before it is zero-extended by the load itself.
        yield f"dense_gather_{i}", [
            "add x22,x0,#8192", f"sub x22,x22,#{room+12}", "mov x8,#3",
            "ldr w8,[x22,x8,lsl #2]", "mov w11,w8",
            "mov w8,#3", "ldr w8,[x22,w8,uxtw #2]", "eor w12,w11,w8",
            "add x22,x22,#24", "mov w8,#-3", "ldrsw x8,[x22,w8,sxtw #2]",
            "mov x6,#-3", "ldr w7,[x22,x6,lsl #2]",
            "mov w15,#-3", "ldrsw x15,[x22,w15,sxtw #2]",
        ]
        yield f"dense_pair_{i}", [
            "add x15,x0,#8192", f"sub x15,x15,#{room}", "cmp x0,#0",
            "ldp x6,x7,[x15]", "ldp q0,q1,[x15]", "mov x1,x15",
            "ldp x8,x9,[x1],#16", "ldp x28,x15,[x1,#-16]",
            "ldp q4,q5,[x1,#-16]!", "ldp x10,x11,[x1,#8]", "adc x12,x6,x7",
        ]
    yield "dense_pair_sp", [
        "sub sp,sp,#96", "stp x2,x3,[sp]", "stp q4,q5,[sp,#16]",
        "ldp x6,x7,[sp]", "ldp q8,q9,[sp,#16]", "add sp,sp,#96",
    ]


def cases():
    return [*_wide(), *_structures(), *_dense()]
