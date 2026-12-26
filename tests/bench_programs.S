// Benchmarks: typical guest code shapes, timed natively and through the JIT
// by test_bench.c (not part of `make test`; run build/test_bench by hand).
#include "harness.h"

    .text
    .p2align 14
    .globl _bench_programs_begin
    .globl _bench_programs_finish
_bench_programs_begin:

// Calls with frames: fib(24) recursively, the way compiled code does it.
PROGRAM bench_calls
    mov x0, #24
    bl fib_b
    b 9f
fib_b:
    cmp x0, #2
    b.lo 2f
    stp x29, x30, [sp, #-32]!
    mov x29, sp
    stp x19, x20, [sp, #16]
    mov x19, x0
    sub x0, x0, #1
    bl fib_b
    mov x20, x0
    sub x0, x19, #2
    bl fib_b
    add x0, x0, x20
    ldp x19, x20, [sp, #16]
    ldp x29, x30, [sp], #32
2:  ret
9:
END bench_calls

// Loads and stores: read-modify-write a 8 KB buffer below SP, 256 times.
PROGRAM bench_mem
    mov x9, #256
3:  sub x1, sp, #8192
    mov x2, #1024
    mov x3, #0
4:  ldr x4, [x1]
    add x3, x3, x4
    eor x5, x3, x2
    str x5, [x1], #8
    subs x2, x2, #1
    b.ne 4b
    subs x9, x9, #1
    b.ne 3b
END bench_mem

// An interpreter loop: a jump table and BR, 300000 times.
PROGRAM bench_dispatch
    adr x10, 7f
    movz x2, #0x4, lsl #16
    movk x2, #0x93e0
    mov x5, #0
5:  and x3, x2, #3
    ldrsw x4, [x10, x3, lsl #2]
    add x4, x10, x4
    br x4
10: add x5, x5, #1
    b 6f
11: eor x5, x5, x2
    b 6f
12: lsl x6, x5, #1
    add x5, x6, x5
    b 6f
13: sub x5, x5, #7
6:  subs x2, x2, #1
    b.ne 5b
    b 8f
    .p2align 2
7:  .word 10b - 7b, 11b - 7b, 12b - 7b, 13b - 7b
8:
END bench_dispatch

// Block transitions: a two-instruction loop, one chained exit per iteration.
PROGRAM bench_loop
    movz x2, #0x10, lsl #16
1:  subs x2, x2, #1
    b.ne 1b
END bench_loop

// A rolling stencil over a 16 KiB scratch buffer. A window of 2377 bytes
// exercises dense and two-page reuse. Every byte read is initialized.
PROGRAM bench_stencil
    sub x10, sp, #16384
    mov x9, #1024
    mov x2, x10
1:  stp x9, x2, [x2]
    add x2, x2, #16
    subs x9, x9, #1
    b.ne 1b
    mov x0, #0
    mov x9, #20
2:  mov x13, x10
    mov x12, #13000
3:  ldrb w14, [x13, #2443]
    ldrb w15, [x13, #67]
    ldrb w16, [x13, #1321]
    ldrb w17, [x13, #1189]
    ldrb w1, [x13, #1256]
    ldrb w3, [x13, #1254]
    add w14, w14, w15
    add w15, w16, w17
    add w3, w1, w3
    add w14, w14, w15
    add w0, w0, w14
    add w0, w0, w3
    add x13, x13, #1
    subs x12, x12, #1
    b.ne 3b
    subs x9, x9, #1
    b.ne 2b
END bench_stencil

// Fixed-length SIMD copy streams, comparable to the main body of memcpy.
PROGRAM bench_stream
    sub x1, sp, #16384
    mov x3, #512
1:  stp q4, q5, [x1], #32
    subs x3, x3, #1
    b.ne 1b
    mov x2, #256
2:  sub x1, sp, #16384
    mov x3, sp
    mov x4, #128
3:  ldp q0, q1, [x1], #32
    ldp q2, q3, [x1], #32
    ldp q4, q5, [x1], #32
    ldp q6, q7, [x1], #32
    stp q0, q1, [x3], #32
    stp q2, q3, [x3], #32
    stp q4, q5, [x3], #32
    stp q6, q7, [x3], #32
    subs x4, x4, #1
    b.ne 3b
    subs x2, x2, #1
    b.ne 2b
    ldr x0, [sp]
    ldr x5, [x3, #-8]
END bench_stream

// Full 32 MiB working sets. x0 points to a 64-byte-stride shuffled cycle,
// and x1 to a distinct output buffer. The C test checks the entire copy.
PROGRAM bench_chase
    mov w2, #0
    movz w3, #8, lsl #16
1:  ldr w2, [x0, w2, uxtw #2]
    subs w3, w3, #1
    b.ne 1b
    mov w5, w2
END bench_chase

PROGRAM bench_copy
    movz w3, #4, lsl #16
1:  ldp q0, q1, [x0], #32
    ldp q2, q3, [x0], #32
    ldp q4, q5, [x0], #32
    ldp q6, q7, [x0], #32
    stp q0, q1, [x1], #32
    stp q2, q3, [x1], #32
    stp q4, q5, [x1], #32
    stp q6, q7, [x1], #32
    subs w3, w3, #1
    b.ne 1b
    ldr x5, [x1, #-8]
END bench_copy

    .p2align 14 /* whole pages, or the TLB will not map the last one */
_bench_programs_finish:
