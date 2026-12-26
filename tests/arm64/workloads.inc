// SPDX-License-Identifier: GPL-2.0-or-later
// Independent hot paths for the Linux ARM64 throughput harness. Initialize
// every input locally and leave results in x0 and x5 for native comparison.

// Masked three-tap filter across three adjacent 768-byte rows. A separate
// leading row selects pixels. Count the hits and sum the filtered values.
PROGRAM bench_filter
    sub x10, sp, #4096
    mov x1, x10
    mov w2, #4096
1:  eor w3, w2, w2, lsr #3
    tst w2, #2
    csel w3, w3, wzr, eq
    strb w3, [x1], #1
    subs w2, w2, #1
    b.ne 1b
    mov x0, #0
    mov x5, #0
    mov x9, #2048
2:  mov x12, #0
3:  add x12, x12, #1
    cmp x12, #767
    b.eq 4f
    add x13, x10, x12
    ldrb w14, [x13]
    cbz w14, 3b
    ldrb w14, [x13, #768]
    ldrb w15, [x13, #1536]
    ldrb w16, [x13, #2304]
    add w14, w14, w15, lsl #1
    add w14, w14, w16
    add w0, w0, w14, lsr #2
    add w5, w5, #1
    b 3b
4:  subs x9, x9, #1
    b.ne 2b
END bench_filter

// Repeated calls to a small, pure integer mixer. Place caller and callee
// on the same page regardless of harness macro lengths.
    .p2align 10
PROGRAM bench_leaf
    mov x0, #461
    mov x5, #0
    mov x2, #65521
    movz x9, #8, lsl #16
1:  bl 2f
    add x5, x5, x0
    subs x9, x9, #1
    b.ne 1b
    b 3f
2:  eor x0, x0, x0, lsr #17
    madd x0, x0, x2, x9
    eor x0, x0, x0, lsl #13
    ret
3:
END bench_leaf

// Interleaved RGBA channel loads and integer arithmetic, accumulating
// brightness and alpha-weighted brightness over a 1024-pixel image.
PROGRAM bench_pixels
    sub x10, sp, #4096
    mov x1, x10
    mov w2, #1024
    mov w3, #0x9e37
    movk w3, #0x79b9, lsl #16
1:  mul w4, w3, w2
    str w4, [x1], #4
    subs w2, w2, #1
    b.ne 1b
    mov x0, #0
    mov x5, #0
    mov w11, #77
    mov w12, #150
    mov w13, #29
    mov x14, #768
2:  mov x9, x10
    mov x3, #1024
3:  ldrb w6, [x9]
    mul w6, w6, w11
    ldrb w7, [x9, #1]
    madd w7, w7, w12, w6
    ldrb w15, [x9, #2]
    madd w15, w15, w13, w7
    ldrb w4, [x9, #3]
    lsr w15, w15, #8
    add x0, x0, x15
    madd x5, x15, x4, x5
    add x9, x9, #4
    subs x3, x3, #1
    b.ne 3b
    subs x14, x14, #1
    b.ne 2b
END bench_pixels

// An uncontended acquire-release counter. Only successful increments
// contribute, so native spurious store failures do not affect the result.
PROGRAM bench_atomic
    sub x1, sp, #64
    str xzr, [x1]
    movz x9, #4, lsl #16
    mov x5, #0
1:  ldaxr x2, [x1]
    add x2, x2, #1
    stlxr w3, x2, [x1]
    cbnz w3, 1b
    add x5, x5, x2
    subs x9, x9, #1
    b.ne 1b
    ldr x0, [x1]
END bench_atomic

// Pointer-terminated vector transform. Swap the two 4 KiB buffers between
// passes so each iteration depends on the previous pass's writes.
PROGRAM bench_vecptr
    sub x10, sp, #8192
    sub x11, sp, #4096
    mov x1, x10
    mov x2, #256
1:  mul x4, x2, x2
    stp x2, x4, [x1], #16
    subs x2, x2, #1
    b.ne 1b
    mov x9, #4093
2:  mov x1, x10
    mov x2, x11
    add x3, x1, #4096
    dup v1.16b, w9
3:  ldr q0, [x1], #16
    add v0.16b, v0.16b, v1.16b
    str q0, [x2], #16
    cmp x1, x3
    b.ne 3b
    mov x4, x10
    mov x10, x11
    mov x11, x4
    subs x9, x9, #1
    b.ne 2b
    ldr x0, [x10]
    ldr x5, [x10, #4088]
END bench_vecptr
