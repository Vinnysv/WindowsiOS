// SPDX-License-Identifier: GPL-2.0-or-later
// QuickBench 1.1, LLVM-MinGW 20261215, clang 23.1.8 -O2, aarch64-w64-mingw32.
// Preserve Windows register allocation and addressing modes in the ELF test.
// SEH directives omitted. Substitute local freestanding memset and a stack touch.
bench_windows:
    stp x19, x20, [sp, #-32]!
    str x30, [sp, #16]
    mov w19, wzr
    mov w20, #1
.LW0_1:
    mov w0, w20
    bl windows_tile
    add w20, w20, #1
    add w19, w0, w19
    cmp w20, #193
    b.ne .LW0_1
    mov w0, w19
    ldr x30, [sp, #16]
    ldp x19, x20, [sp], #32
    ret
windows_tile:
    stp x19, x20, [sp, #-48]!
    str x28, [sp, #16]
    stp x29, x30, [sp, #24]
    mov x15, #1337
    bl windows_stack_probe
    sub sp, sp, x15, lsl #4
    mov w19, w0
    add x0, sp, #8
    mov w1, wzr
    mov w2, #21384
    add x20, sp, #8
    bl terrain_zero
    mov w11, #60495
    add w13, w19, #13
    add x8, x20, #1255
    mov w9, #1
    mov w10, #53
    movk w11, #20164, lsl #16
    mov w12, #26
.LW1_1:
    mul x14, x9, x10
    mov x15, x8
    mov w16, #1
.LW1_2:
    add w17, w16, w14
    mov x0, x15
    mov w1, #1
    add w13, w13, w17
    eor w13, w13, w13, lsl #13
    eor w13, w13, w13, lsr #17
    eor w13, w13, w13, lsl #5
    umull x17, w13, w11
    lsr x17, x17, #35
    msub w17, w17, w12, w13
    add w17, w17, #31
.LW1_3:
    add w13, w1, w13
    eor w13, w13, w13, lsl #13
    eor w13, w13, w13, lsr #17
    tst w13, #0xe
    eor w13, w13, w13, lsl #5
    ccmp x1, #6, #0, eq
    add x1, x1, #1
    cset w2, lo
    cmp x17, x1
    strb w2, [x0], #1
    b.ne .LW1_3
    add x16, x16, #1
    add x15, x15, #66
    cmp x16, #17
    b.ne .LW1_2
    add x9, x9, #1
    add x8, x8, #1188
    cmp x9, #17
    b.ne .LW1_1
    mov w0, wzr
    add x8, sp, #8
    mov w9, #1
    b .LW1_8
.LW1_7:
    add x9, x9, #1
    add x8, x8, #1188
    cmp x9, #17
    b.eq .LW1_14
.LW1_8:
    mov x10, x8
    mov w11, #1
    b .LW1_10
.LW1_9:
    add x11, x11, #1
    add x10, x10, #66
    cmp x11, #17
    b.eq .LW1_7
.LW1_10:
    mov x12, xzr
    b .LW1_12
.LW1_11:
    add x12, x12, #1
    cmp x12, #64
    b.eq .LW1_9
.LW1_12:
    add x13, x10, x12
    ldrb w14, [x13, #1255]
    cbz w14, .LW1_11
    ldrb w14, [x13, #2443]
    ldrb w15, [x13, #67]
    ldrb w16, [x13, #1321]
    ldrb w17, [x13, #1189]
    ldrb w1, [x13, #1256]
    ldrb w13, [x13, #1254]
    add w14, w14, w15
    add w15, w16, w17
    add w13, w1, w13
    add w14, w14, w15
    sub w13, w0, w13
    sub w13, w13, w14
    add w0, w13, #6
    b .LW1_11
.LW1_14:
    add sp, sp, #5, lsl #12
    add sp, sp, #912
    ldp x29, x30, [sp, #24]
    ldr x28, [sp, #16]
    ldp x19, x20, [sp], #48
    ret
windows_stack_probe:
    sub x16, sp, x15, lsl #4
    ldr xzr, [x16]
    ret
