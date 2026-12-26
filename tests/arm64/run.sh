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
export PYTHONDONTWRITEBYTECODE=1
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
clang "${flags[@]}" tests/arm64/parallel_test.c "${objs[@]}" -no-pie -ldl -lm -o "$b/parallel"
clang "${flags[@]}" tests/arm64/fragment_bench.c "$b/bench_programs.S" "${objs[@]}" -no-pie -ldl -lm -o "$b/fragment"
if [[ ${REFERENCE_ONLY:-0} == 1 ]]; then exit 0; fi
for name in cache fault compile burst; do
    clang "${flags[@]}" "tests/arm64/${name}_test.c" "${objs[@]}" -no-pie -ldl -lm -o "$b/$name"
done
for name in counted_fault split_fault; do
    clang "${flags[@]}" "tests/arm64/${name}.c" "${objs[@]}" -no-pie -ldl -lm -o "$b/$name"
done
clang "${flags[@]}" -Idevices -DHV_GIC_ORACLE tests/arm64/gic_test.c devices/gicv3.c "${objs[@]}" -no-pie -ldl -lm -o "$b/gic"
for name in classify operand; do
    s=$name; if [[ $s == operand ]]; then s=operands; fi
    clang "${flags[@]}" "tests/test_$s.c" "$b/${name}_cases.s" "${objs[@]}" -no-pie -ldl -lm -o "$b/$name"
done
run_suite() {
    local suite=$1
    echo "== $suite"
    timeout 40 "${run[@]}" "$b/$suite" > "$b/$suite.txt" || { tail -60 "$b/$suite.txt";exit 1; }
    tail -2 "$b/$suite.txt"
}
for suite in classify operand jit mem mmu exc gic; do run_suite "$suite"; done
HV_CODE_BANKS=0 run_suite cache
HV_CODE_BANKS=1 run_suite cache
run_suite compile
HV_REQUIRE_BURST=1 run_suite burst
for layout in 0 1; do
    echo "== dense read $layout"
    HV_DENSE_READ=$layout run_suite mmu
    HV_DENSE_READ=$layout HV_GROUPS=0 run_suite mem
    HV_DENSE_READ=$layout run_suite fault
    HV_DENSE_READ=$layout run_suite split_fault
    HV_DENSE_READ=$layout run_suite counted_fault
done
HV_TLBT=0 HV_DENSE_READ=1 run_suite mmu
if [[ ${COMPARE_FROZEN:-0} == 1 && -z "${run[*]}" ]]; then
    ref=build/reference
    mkdir -p "$ref"
    cp -R build/frozen/core build/frozen/host tests tools "$ref/"
    (cd "$ref" && REFERENCE_ONLY=1 bash tests/arm64/run.sh)
    for exe in bench parallel fragment; do cp "$ref/$b/$exe" "$b/${exe}108"; done
    python3 tests/arm64/compare.py "$b/bench" "$b/bench108"
    python3 tests/arm64/compare.py "$b/bench" "$b/bench108" 1 --suite fragment --no-profile
else
    run_suite parallel
    HV_REQUIRE_PROFILE=1 run_suite fragment
    for mask in ${PASSES:-16375 default}; do
        echo "== passes $mask"
        if [[ $mask == default ]]; then run_suite bench
        else HV_DENSE_READ=1 HV_TRANSLATION_PASSES=$mask run_suite bench; fi
    done
fi
