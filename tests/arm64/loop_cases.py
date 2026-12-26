"""Differential loop programs for test_mem's 64 KiB data buffer at x0."""


def _affine(trips, edge, pattern, step=1, branch="cbz", keep_address=False):
    # Enter the loop through the header, including a zero-trip case. The
    # gate bytes force all-skip, all-taken, or mixed paths independent of
    # the seeded data. x15 must survive both the skip and the final exit.
    assert trips * step < 32
    gate = ("mov x4, #0", "mov x4, #0x0101010101010101", "mov x4, #0x0001000100010001")
    dest = 19 if keep_address else 13
    code = [
        "add x10, x0, #8192", f"sub x10, x10, #{edge}", gate[pattern],
        "stp x4, x4, [x10, #32]", "stp x4, x4, [x10, #48]",
        "mov x12, #0", "mov x15, #-1", "mov x8, #0",
    ]
    if pattern:
        code.append("ldrb w9, [x10, #2345]")  # warm the second endpoint
    return code + [
        "b 1f", f"1: add x12, x12, #{step}", f"cmp x12, #{(trips + 1) * step}",
        "b.eq 2f", "add x13, x10, x12", "ldrb w14, [x13, #32]",
        f"{branch} w14, 1b", "ldrb w14, [x13, #2345]", "ldrb w15, [x13, #73]",
        "ldrb w16, [x13, #1001]", "ldrb w17, [x13, #1888]",
        "ldrb w1, [x13, #222]", f"ldrb w{dest}, [x13, #221]",
        "add w14, w14, w15", "add w15, w16, w17", f"add w2, w1, w{dest}",
        "add w14, w14, w15", "sub w8, w8, w2", "sub w8, w8, w14",
        "add w8, w8, #6", "b 1b", "2: cset x16, eq", "eor x9, x15, x13",
    ]


def _wide(n, src, dst, sign):
    # 128 bytes per trip. Unequal page phases force one guard to run
    # out before the other. Aliased ranges have inter-trip dependencies.
    assert 0 < n <= 69 and sign in (1, -1)
    for start in (src, dst):
        assert 0 <= start + min(0, sign * (128 * n - 32))
        assert start + max(0, sign * (128 * n - 32)) + 32 <= 65536
    code = [
        f"mov x1, #{src}", "add x1, x0, x1", f"mov x2, #{dst}", "add x2, x0, x2",
        f"mov w3, #{n}", "ldrb w8, [x1]", "strb w8, [x2]", "b 1f", "1:",
    ]
    for op, reg in (("ldp", 1), ("stp", 2)):
        for q in range(0, 8, 2):
            code.append(f"{op} q{q}, q{q+1}, [x{reg}], #{32 * sign}")
    return code + ["subs w3, w3, #1", "b.ne 1b", "cset x4, eq"]


def cases():
    result = []
    # Resume at every entry lane, with nonzero index and live flags at exit.
    for trips in (7, 8, 9, 10, 22):
        for start in range(1, 5):
            words = _affine(trips, 1120, start % 3, keep_address=True)
            words[words.index("mov x12, #0")] = f"mov x12, #{start}"
            result.append((f"resume_{trips}_{start}", words))
    for i, trips in enumerate((0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 15, 16, 17, 31)):
        result.append((f"affine{i:02d}", _affine(trips, 3456 if i % 2 else 1440, 1 + i % 2)))
    result.extend([
        ("affine_skip", _affine(17, 1024, 0)),
        ("affine_live", _affine(13, 2112, 2, branch="cbnz", keep_address=True)),
        ("affine_step", _affine(11, 48, 1, step=2)),
    ])
    for i, args in enumerate((
        (1, 0, 32768, 1), (7, 3861, 32766, 1), (31, 4096, 32768, 1),
        (32, 4096, 32768, 1), (33, 4096, 32768, 1), (69, 4095, 34567, 1),
        (67, 16352, 49120, -1), (35, 16403, 49189, -1),
        (40, 8192, 8240, 1), (42, 24576, 24512, -1),
    )):
        result.append((f"wide{i:02d}", _wide(*args)))
    for sign, update in ((1, "add"), (-1, "sub")):
        # x1 is both a guest address and an arithmetic operand.
        result.append((f"ptr_{update}", [
            "add x1, x0, #8192", "add x2, x0, #32768", f"{update} x9, x1, #1048",
            "1: ldr x4, [x1], #" + str(8 * sign), "eor x4, x4, x1",
            f"str x4, [x2], #{8 * sign}", "cmp x1, x9", "b.ne 1b", "cset x5, eq",
        ]))
        result.append((f"ptr_pre_{update}", [
            "add x1, x0, #8192", "add x2, x0, #32768", "add x9, x0, #256",
            "mov w7, #139", "cmp x0, x0", f"1: {update} x1, x1, #8",
            "ldr x6, [x1]", "ldr x15, [x9]", "eor x6, x6, x15",
            f"str x6, [x2], #{8 * sign}", "sub w7, w7, #1", "cbnz w7, 1b",
            "cset x5, eq",
        ]))
    result.extend([
        ("struct_interleave", [
            "add x1, x0, #3984", "add x2, x0, #16384", "mov x3, #147", "cmp x0, #0",
            "1: ld2 {v0.16b, v1.16b}, [x1], #32", "eor v0.16b, v0.16b, v1.16b",
            "st2 {v0.16b, v1.16b}, [x2], #32", "sub x3, x3, #1", "cbnz x3, 1b",
            "cset x5, ne",
        ]),
        ("struct_explicit", [
            "add x1, x0, #8192", "add x2, x0, #32768", "mov w3, #91",
            "1: ld1 {v4.16b, v5.16b, v6.16b, v7.16b}, [x1]", "add x1, x1, #64",
            "st1 {v4.16b, v5.16b, v6.16b, v7.16b}, [x2]", "add x2, x2, #64",
            "subs w3, w3, #1", "b.ne 1b",
        ]),
        ("ptr_clobber", [
            # The next address comes from memory. Never lower as an affine stream.
            "add x1, x0, #512", "add x2, x0, #8192", "str x2, [x1]", "str x1, [x2]",
            "mov w3, #51", "1: ldr x1, [x1]", "ldr x4, [x1, #8]", "add x5, x5, x4",
            "sub w3, w3, #1", "cbnz w3, 1b",
        ]),
    ])
    return result
