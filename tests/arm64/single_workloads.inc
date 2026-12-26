// SPDX-License-Identifier: GPL-2.0-or-later
// Independent single-worker workloads. Each sets its own inputs and returns
// two check values in x0 and x5. Keep hot regions away from code page seams.

// Generate 48 fixed-point samples per scanline and accumulate the midpoint
// and endpoint. Both the full-width index and the sample update are live.
    .p2align 10
PROGRAM bench_counted
    mov x0, #0
    mov x5, #0
    mov w3, #233
    mov x4, #48
    mov x9, #24576
1:  sub x1, sp, #192
    mov x2, #0
2:  add w3, w3, w9
    add w3, w3, w2, lsl #5
    eor w10, w3, w3, lsr #11
    add x2, x2, #1
    cmp x2, x4
    str w10, [x1], #4
    b.ne 2b
    ldur w11, [x1, #-96]
    ldur w12, [x1, #-4]
    add x0, x0, x11
    add x5, x5, x12
    subs x9, x9, #1
    b.ne 1b
END bench_counted

// Scan indexed UTF-16 code units. Count ASCII digits and sum their values
// over a fixed local string containing punctuation, digits and letters.
    .p2align 10
PROGRAM bench_indexed
    sub x15, sp, #128
    mov x1, x15
    mov w9, #64
1:  add w3, w9, #39
    strh w3, [x1], #2
    subs w9, w9, #1
    b.ne 1b
    mov x0, #0
    mov x5, #0
    mov x4, #64
    mov x9, #24576
2:  mov x2, #0
3:  ldrh w3, [x15, x2, lsl #1]
    sub w3, w3, #48
    cmp w3, #9
    csel w10, w3, wzr, ls
    cinc x0, x0, ls
    add x5, x5, x10
    add x2, x2, #1
    cmp x2, x4
    b.ne 3b
    subs x9, x9, #1
    b.ne 2b
END bench_indexed

// Bresenham-style rasterizer with flag-dependent error correction.
// The slope and error occupy registers the translator usually borrows.
    .p2align 10
PROGRAM bench_intreg
    mov x0, #0
    mov x5, #0
    mov x6, #0
    mov x7, #317
    mov x15, #997
    mov x28, #0
    movz x9, #16, lsl #16
1:  add x6, x6, x7
    subs x3, x6, x15
    csel x6, x3, x6, hs
    cinc x28, x28, hs
    add x0, x0, x28
    add x5, x5, x6
    subs x9, x9, #1
    b.ne 1b
END bench_intreg

// Non-leaf call preserving a frame and two live values around a callee
// that uses its own temporaries. The caller consumes both restored values.
    .p2align 10
PROGRAM bench_frame
    mov x0, #37
    mov x5, #0
    mov x19, #109
    mov x20, #13
    movz x9, #6, lsl #16
1:  bl 2f
    madd x5, x19, x0, x5
    add x0, x0, x20
    subs x9, x9, #1
    b.ne 1b
    b 4f
2:  stp x29, x30, [sp, #-32]!
    mov x29, sp
    stp x19, x20, [sp, #16]
    add x19, x9, #3
    add x20, x0, x9, lsr #3
    bl 3f
    ldp x19, x20, [sp, #16]
    ldp x29, x30, [sp], #32
    ret
3:  madd x0, x19, x20, x0
    ret
4:
END bench_frame

// Branch-heavy variable-width token accounting. Two distinct forward
// diamonds update the byte count and the rolling field position.
    .p2align 10
PROGRAM bench_diamond
    mov x0, #0
    mov x5, #0
    mov x3, #0
    movz x9, #12, lsl #16
1:  eor x2, x9, x9, lsr #4
    tbnz x2, #0, 2f
    add x0, x0, #1
    add x3, x3, #1
    b 3f
2:  add x0, x0, #3
    add x3, x3, #2
3:  cmp x3, #60
    b.lo 4f
    sub x3, x3, #60
    add x5, x5, x9
    b 5f
4:  add x5, x5, x3
5:  subs x9, x9, #1
    b.ne 1b
END bench_diamond

// Dispatch to a position-independent callback entry at a constant
// offset from a local descriptor. Use ADR to prevent linker relaxation.
    .p2align 10
PROGRAM bench_indirect
    mov x0, #0
    mov x5, #0
    mov x3, #91
    movz x9, #8, lsl #16
1:  adr x12, 2f
    add x12, x12, #8
    blr x12
    add x5, x5, x0
    subs x9, x9, #1
    b.ne 1b
    b 3f
2:  .word 0, 8
    madd x0, x0, x3, x9
    eor x0, x0, x0, lsr #11
    ret
3:
END bench_indirect
