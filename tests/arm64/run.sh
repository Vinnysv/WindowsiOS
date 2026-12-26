#!/usr/bin/env bash
set -euo pipefail
run=()
cross=()
if [[ "$(uname -m)" != aarch64 ]]; then
    sysroot="${ARM_TEST_SYSROOT:-$HOME/.cache/windowsios-test/arm64-root}"
    cross=(-DHV_TEST_QEMU --target=aarch64-linux-gnu "--sysroot=$sysroot" "--gcc-toolchain=$sysroot/usr" -isystem "$sysroot/usr/aarch64-linux-gnu/include")
    run=(qemu-aarch64 -cpu max -L "$sysroot/usr/aarch64-linux-gnu")
fi
ulimit -s 65536
ulimit -c 0
python3 tests/arm64/prepare.py
python3 tests/arm64/extra_cases.py
b=build/armtest
flags=("${cross[@]}" -D_GNU_SOURCE -Itests/arm64 -Icore -Ihost -Itests "-I$b" -O2 -g -pthread -march=armv8.4-a -std=gnu11 -Wno-format)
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
    if [[ $suite == mem ]]; then src="$b/test_mem.c"; fi
    if [[ $suite != mmu ]]; then asm=("$b/${suite}_programs.S"); fi
    clang "${flags[@]}" "$src" "${asm[@]}" "${objs[@]}" -no-pie -ldl -lm -o "$b/$suite"
done
for name in classify operand; do
    s=$name; if [[ $s == operand ]]; then s=operands; fi
    clang "${flags[@]}" "tests/test_$s.c" "$b/${name}_cases.s" "${objs[@]}" -no-pie -ldl -lm -o "$b/$name"
done
for suite in classify operand jit mem mmu exc; do
    echo "== $suite"
    timeout 25 "${run[@]}" "$b/$suite" > "$b/$suite.txt" || { tail -60 "$b/$suite.txt";exit 1; }
    tail -2 "$b/$suite.txt"
done
for mask in ${PASSES:-0 23 55 87 119 119 87 55 23 0 55 87 119 0 23 23 0 119 87 55}; do
    echo "== passes $mask"
    HV_TRANSLATION_PASSES=$mask timeout 30 "${run[@]}" "$b/bench"
done
