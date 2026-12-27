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
flags=("${cross[@]}" -D_GNU_SOURCE -Itests/arm64 -Icore -Ihost -Idevices -Itests "-I$b" -O2 -g -pthread -march=armv8.4-a -std=gnu11 -Wno-format)
objs=()
mapping=()
if [[ ${REFERENCE_ONLY:-0} != 1 ]]; then
    flags+=(-DHV_WDDM=1)
    mapping=(devices/gpu3d_aperture.c)
else
    flags+=(-DREFERENCE_ENGINE=1)
fi
for file in core/{classify,operands,translate,mmu,memop,exception,sysreg,machine}.c "${mapping[@]}" "$b/dispatch.c" tests/arm64/region.c "$b/enter.S" "$b/harness.S"; do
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
# Compile the same controller and disk benchmarks against all three engines.
# The older host disk code assumes Darwin's F_BARRIERFSYNC is present.
sed 's/fcntl(d->fd, F_BARRIERFSYNC)/fsync(d->fd)/' host/disk.c > "$b/disk.c"
storage=()
for src in "$b/disk.c" devices/{gicv3,pcie,nvme}.c; do
    obj="$b/$(basename "$src").o"
    clang "${flags[@]}" -c "$src" -o "$obj"
    storage+=("$obj")
done
clang "${flags[@]}" tests/arm64/memory_bench.c "${objs[@]}" -no-pie -ldl -lm -o "$b/memory"
clang "${flags[@]}" tests/arm64/nvme_bench.c "${storage[@]}" "${objs[@]}" -no-pie -ldl -lm -o "$b/storage"
if [[ ${REFERENCE_ONLY:-0} == 1 ]]; then exit 0; fi
clang "${flags[@]}" -DTEST_CPU=1 tests/wddm/aperture.c "${objs[@]}" -no-pie -ldl -lm -o "$b/cpu_aperture"
clang "${flags[@]}" tests/arm64/iov_test.c host/disk.c "${objs[@]}" -Wl,--wrap=pread,--wrap=pwrite,--wrap=preadv,--wrap=pwritev -no-pie -ldl -lm -o "$b/iov"
clang "${flags[@]}" tests/arm64/nvme_test.c "${storage[@]}" "${objs[@]}" -Wl,--wrap=hv_disk_iov -no-pie -ldl -lm -o "$b/nvme"
for name in cache fault compile patch burst plan chase asid aperture; do
    clang "${flags[@]}" "tests/arm64/${name}_test.c" "${objs[@]}" -no-pie -ldl -lm -o "$b/$name"
done
for name in counted_fault split_fault vector_fault; do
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
for suite in classify operand jit mem mmu exc gic iov plan nvme; do run_suite "$suite"; done
HV_WIDE_ASID=0 run_suite asid
HV_WIDE_ASID=1 run_suite asid
HV_TLBT=0 HV_WIDE_ASID=1 run_suite asid
HV_TEST_EL0=1 HV_DENSE_READ=1 HV_GROUPS=0 run_suite mem
HV_CODE_BANKS=0 run_suite cache
HV_CODE_BANKS=1 run_suite cache
run_suite compile
run_suite patch
HV_REQUIRE_BURST=1 run_suite burst
for layout in 0 1; do
    echo "== dense read $layout"
    HV_DENSE_READ=$layout run_suite mmu
    HV_DENSE_READ=$layout HV_GROUPS=0 run_suite mem
    HV_DENSE_READ=$layout run_suite fault
    HV_DENSE_READ=$layout run_suite split_fault
    HV_DENSE_READ=$layout run_suite counted_fault
    HV_DENSE_READ=$layout run_suite vector_fault
    HV_DENSE_READ=$layout run_suite chase
    HV_DENSE_READ=$layout run_suite aperture
done
HV_TLBT=0 HV_DENSE_READ=1 run_suite mmu
run_suite cpu_aperture
if [[ ${COMPARE_FROZEN:-0} == 1 && -z "${run[*]}" ]]; then
    for version in 108 109 112; do
        ref="build/reference$version"
        mkdir -p "$ref"
        cp -R "build/frozen$version"/{core,host,devices} tests tools "$ref/"
        (cd "$ref" && REFERENCE_ONLY=1 bash tests/arm64/run.sh)
        for exe in bench parallel fragment memory storage; do cp "$ref/$b/$exe" "$b/$exe$version"; done
    done
    python3 tests/arm64/compare.py "$b/bench" "$b/bench109"
    python3 tests/arm64/compare_io.py "$b"
    python3 tests/arm64/graphics_control.py "$b"
    python3 tests/arm64/cpu_guard.py "$b" 112
else
    run_suite parallel
    HV_REQUIRE_PROFILE=1 run_suite fragment
    run_suite memory
    run_suite storage
    for mask in ${PASSES:-16375 default}; do
        echo "== passes $mask"
        if [[ $mask == default ]]; then run_suite bench
        else HV_DENSE_READ=1 HV_TRANSLATION_PASSES=$mask run_suite bench; fi
    done
fi
