#!/usr/bin/env bash
set -euo pipefail
test "$(uname -m)" = aarch64
ulimit -s 65536
python3 tests/arm64/prepare.py
b=build/armtest
flags=(-D_GNU_SOURCE -Itests/arm64 -Icore -Ihost -Itests "-I$b" -O2 -g -pthread -march=armv8.4-a -std=gnu11 -Wno-format)
objs=()
for file in core/{classify,operands,translate,mmu,memop,exception,sysreg,machine}.c "$b/dispatch.c" tests/arm64/region.c "$b/enter.S" "$b/harness.S"; do
    opts=()
    if [[ "$file" == core/mmu.c ]]; then opts=(-mgeneral-regs-only); fi
    obj="$b/$(basename "$file").o"
    clang "${flags[@]}" "${opts[@]}" -c "$file" -o "$obj"
    objs+=("$obj")
done
for suite in jit mem mmu exc bench; do
    src="tests/test_$suite.c"
    asm=()
    if [[ $suite == bench ]]; then src="$b/test_bench.c"; fi
    if [[ $suite != mmu ]]; then asm=("$b/${suite}_programs.S"); fi
    clang "${flags[@]}" "$src" "${asm[@]}" "${objs[@]}" -no-pie -ldl -lm -o "$b/$suite"
done
for name in classify operand; do
    s=$name; if [[ $s == operand ]]; then s=operands; fi
    clang "${flags[@]}" "tests/test_$s.c" "$b/${name}_cases.s" "${objs[@]}" -no-pie -ldl -lm -o "$b/$name"
done
for suite in classify operand jit mem mmu exc; do
    echo "== $suite"
    timeout 25 "$b/$suite" > "$b/$suite.txt" || { tail -60 "$b/$suite.txt";exit 1; }
    tail -2 "$b/$suite.txt"
done
for shape in 00 01 10 11; do
    echo "== groups,superblocks $shape"
    HV_GROUPS=${shape:0:1} HV_SUPERBLOCKS=${shape:1:1} timeout 30 "$b/bench"
done
