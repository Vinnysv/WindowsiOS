"""Control flow and stack-frame programs for the ARM64 differential harness."""


def _integer():
    # Observe x18 via x20 since the shared macOS comparison ignores x18.
    # The W writes, MOVK and BFI mix full and partial register definitions.
    for count in (1, 2, 3, 4, 5, 17, 48, 65):
        yield f"int_latch{count}", [
            f"mov w15,#{count}", "cmp x7,x6", "b 1f", ".p2align 7",
            "1: adc x18,x18,x6", "tbz w15,#0,2f", "movk x6,#0x77,lsl #48",
            "bfi x7,x28,#13,#29", "2: eor w28,w28,w18", "adcs x6,x6,x7",
            "sub w15,w15,#1", "cbnz w15,1b", "adc x20,x18,x28",
        ]
    # CBZ and TBZ deliberately underflow or advance past a bit boundary.
    for i, (start, step, back) in enumerate((
        (1, "sub x28,x28,#1", "cbz x28"),
        (7, "sub x28,x28,#1", "cbnz x28"),
        (2, "add x28,x28,#1", "tbz w28,#4"),
        (14, "sub x28,x28,#1", "tbnz x28,#3"),
        (11, "subs x28,x28,#1", "b.ne"),
    )):
        yield f"int_edge{i}", [
            f"mov x28,#{start}", "cmp x3,x3", "b 1f", ".p2align 7",
            "1: adcs x6,x6,x7", "eor x15,x15,x6", "sbc x18,x15,x18",
            step, f"{back},1b" if not back.startswith("b.") else f"{back} 1b",
            "adc x20,x18,x7",
        ]
    for i in (1, 2, 3, 4, 5, 12):
        # Leave from the middle of the loop, in different unrolled lanes.
        yield f"int_side{i}", [
            f"mov w18,#{i}", "b 1f", ".p2align 7", "1: add x7,sp,#16",
            "subs w18,w18,#1", "b.eq 2f", "adc x6,x6,x7",
            "eor x28,x28,x6", "movk x15,#42,lsl #16", "b 1b",
            "2: adc x20,x18,x28",
        ]


def _diamonds():
    for i, edge in enumerate(("b.eq 2f", "cbz w15,2f", "tbz x15,#39,2f")):
        for selector in (0, 1):
            yield f"diamond{i}_{selector}", [
                f"mov x15,#{selector}", "orr x15,x15,x15,lsl #39",
                "cmp x15,#0", "b 1f", ".p2align 7", "1:", edge,
                "adc x6,x7,x15", "add x28,x28,#13", "b 3f",
                "2: sub x7,x6,x28", "movk x15,#0xfade,lsl #16",
                "3: adc x6,x6,x7", "bfi x28,x15,#11,#19", "b 4f",
                "4: cset x20,cs",
            ]
    for selector in range(4):
        yield f"diamond_mem{selector}", [
            f"mov x15,#{selector}", "cmp x15,#1", "b 1f", ".p2align 7",
            "1: tbz w15,#0,2f", "ldr x6,[x0,#256]", "b 3f",
            "2: str x7,[x0,#256]", "3: tbnz w15,#1,5f",
            "cbz w15,4f", "adc x7,x6,x15", "b 5f",
            "4: eor x28,x7,x6", "5: adc x15,x6,x7", "b 6f",
            "6: ldr x20,[x0,#256]",
        ]
    yield "diamond_loop", [
        "mov w15,#31", "b 1f", ".p2align 7", "1: tbz w15,#0,2f",
        "add w6,w6,w15", "b 3f", "2: sub x7,x7,x15",
        "3: adc x28,x6,x7", "subs w15,w15,#1", "b.ne 1b",
        "cset w19,eq",
    ]


def _targets():
    # Ensure that a linked call really observes the branch PC + 4 and that
    # reading LR as the branch target happens before LR is overwritten.
    for i, sequence in enumerate((
        ["adr x30,2f", "blr x30"],
        ["adr x28,2f-8", "add x7,x28,#8", "blr x7"],
        ["adr x30,2f+8", "sub x6,x30,#8", "blr x6"],
        ["adr x6,2f-24", "add x30,x6,#8", "add x30,x30,#16", "blr x30"],
        ["adrp x6,2f", "add x6,x6,:lo12:2f", "blr x6"],
    )):
        yield f"pc_call{i}", [
            "cmp x2,x3", "b 1f", ".p2align 7", "1:", *sequence,
            "adc x19,x7,x28", "b 3f", "2: mov x20,x30", "ret",
            "3: eor x21,x20,x30",
        ]
    for i, sequence in enumerate((
        ["adr x15,2f+4", "sub x15,x15,#4", "br x15"],
        ["adr x7,2f-4", "add x28,x7,#4", "br x28"],
        ["adrp x15,2f", "add x15,x15,:lo12:2f", "br x15"],
        ["adr x6,2f-4", "adds x6,x6,#4", "br x6"],
    )):
        yield f"pc_jump{i}", [
            "cmp x7,x7", "b 1f", ".p2align 7", "1:", *sequence,
            "mov x22,#13", "2: adc x20,x6,x15",
        ]
    yield "pc_value", [
        "cmp x6,x6", "b 1f", ".p2align 7", "1: adr x6,1b",
        "add x6,x6,#2,lsl #12", "sub x6,x6,#7", "adc x7,x6,x7",
        "adr x15,1b", "adds x15,x15,#4", "cset x28,cs",
    ]


def _frames():
    # Temporarily use the harness data buffer for SP, so the full frame
    # contents are checked as well as SP writeback, flags and restored GPRs.
    frames = [
        (["stp x29,x30,[sp,#-32]!", "mov x29,sp", "stp x19,x20,[sp,#16]"],
         ["ldp x6,x7,[sp,#16]", "ldp x15,x28,[sp],#32"]),
        (["stp x6,x7,[sp,#-48]!", "add x15,sp,#8", "stp x15,x28,[sp,#16]",
          "str w7,[sp,#32]"],
         ["ldrsw x15,[sp,#32]", "ldp x7,x6,[sp,#16]", "ldp x28,x8,[sp],#48"]),
        (["str x6,[sp,#-16]!", "sub sp,sp,#16", "str x7,[sp]",
          "strb w15,[sp,#7]", "mov x28,sp"],
         ["ldrb w6,[sp,#7]", "ldr x15,[sp]", "add sp,sp,#16", "ldr x7,[sp],#16"]),
        (["stp q0,q1,[sp,#-64]!", "add x29,sp,#32", "stp q2,q3,[sp,#32]"],
         ["ldp q8,q9,[sp,#32]", "ldp q10,q11,[sp],#64"]),
    ]
    for i, (save, restore) in enumerate(frames):
        for j, offset in enumerate((512, 16, 0)):
            warm = ["str x6,[x9,#-8]"] if j != 2 else []
            yield f"frame{i}_{j}", [
                "mov x27,sp", "add x9,x0,#4096", f"add x9,x9,#{offset}",
                *warm, "mov sp,x9", "cmp x3,x4", "b 1f", ".p2align 7",
                "1:", *save, "b 2f", "2:", *restore,
                "mov x21,sp", "mov sp,x27", "adc x22,x6,x7",
            ]


def _select():
    for insn in ("tbz", "tbnz"):
        for bit in (0, 7, 32, 63):
            for value in (0, 1):
                yield f"select_{insn}_{bit}_{value}", [
                    f"mov x6,#{value << bit}", "cmp x2,x3", "b 1f", ".p2align 7",
                    f"1: {insn} x6,#{bit},2f", "add x6,x6,#19", "sub w1,w6,#17",
                    "b 3f", "2: add x6,x6,#3", "add w1,w6,#15", "3: adc x9,x1,x6",
                ]

def cases():
    return [*_integer(), *_diamonds(), *_targets(), *_frames(), *_select()]
