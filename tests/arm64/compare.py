"""Compare two real ARM64 builds with identical inputs and paired ABBA runs."""
import argparse
import math
import os
from pathlib import Path
import re
from statistics import median
import subprocess


BENCH = {
    "terrain", "win_terrain", "bench_calls", "bench_mem", "bench_dispatch",
    "bench_loop", "bench_stencil", "bench_stream", "bench_copy", "bench_chase",
    "bench_filter", "bench_leaf", "bench_pixels", "bench_atomic", "bench_vecptr",
}
PARALLEL = {f"{kind}_{n}cpu" for kind in ("compute", "contention") for n in (1, 2, 6)}
SINGLE = re.compile(r"(\w+)\s+native\s+([\d.]+) ms\s+jit\s+([\d.]+) ms\b")
MULTI = re.compile(
    r"parallel (\w+) workers=(\d+) native_ms=([\d.]+) jit_ms=([\d.]+) "
    r"checksum=([0-9a-fA-F]+) increments=(\d+)"
)


def parse(output, parallel):
    """The binaries also verify guest results against native on every invocation."""
    rows = {}
    checks = {}
    for line in output.splitlines():
        if "WRONG RESULT" in line or "mismatch" in line.lower():
            raise ValueError(line)
        if parallel:
            match = MULTI.fullmatch(line)
            if not match:
                continue
            name = f"{match[1]}_{match[2]}cpu"
            native, jit = float(match[3]), float(match[4])
            checks[name] = (int(match[5], 16), int(match[6]))
        else:
            match = SINGLE.match(line)
            if not match:
                continue
            name, native, jit = match[1], float(match[2]), float(match[3])
        if name in rows or not all(t > 0 and math.isfinite(t) for t in (native, jit)):
            raise ValueError(f"duplicate or invalid timing {line}")
        rows[name] = native, jit
    expected = PARALLEL if parallel else BENCH
    if rows.keys() != expected:
        raise ValueError(f"missing or unexpected test names {sorted(rows.keys() ^ expected)}")
    if not parallel and re.findall(r"^terrain checksum (.*)$", output, re.M) != ["2321190"] * 2:
        raise ValueError("incorrect or missing terrain checksums")
    return rows, checks


def sample(program, candidate, parallel):
    env = os.environ.copy()
    if candidate:
        env["HV_GROUPS"] = "0"
        env.setdefault("HV_DENSE_READ", "1")
        env.setdefault("HV_CODE_BANKS", "1")
    else:
        for key in ("HV_GROUPS", "HV_DENSE_READ", "HV_CODE_BANKS", "HV_TRANSLATION_PASSES"):
            env.pop(key, None)
    run = subprocess.run([program], env=env, timeout=45, text=True,
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    try:
        run.check_returncode()
        return parse(run.stdout, parallel)
    except (ValueError, subprocess.CalledProcessError) as error:
        raise SystemExit(f"{program} failed ({error})\n{run.stdout}") from error


def compare(current, frozen, rounds, parallel):
    if current.samefile(frozen):
        raise SystemExit(f"Cannot compare {current} with itself")
    reference = None
    pairs = []
    for r in range(rounds):
        print(f"ABBA {r + 1}/{rounds} {frozen.name} vs {current.name}", flush=True)
        for order in ((False, True), (True, False)):
            pair = {}
            for candidate in order:
                program = current if candidate else frozen
                pair[candidate], checks = sample(program, candidate, parallel)
                if reference is None:
                    reference = checks
                if checks != reference:
                    raise SystemExit(f"{program} inconsistent results {checks} vs {reference}")
            pairs.append(pair)
    print("workload          107 ms    new ms     paired gain     min to max     new/native")
    for name in pairs[0][False]:
        a = [p[False][name][1] for p in pairs]
        b = [p[True][name][1] for p in pairs]
        gains = [100 * (x / y - 1) for x, y in zip(a, b)]
        ratio = median(100 * p[True][name][0] / p[True][name][1] for p in pairs)
        print(f"{name:16s} {median(a):7.3f}   {median(b):7.3f}     {median(gains):+7.1f}%"
              f"   {min(gains):+6.1f}% to {max(gains):+6.1f}%     {ratio:5.1f}%")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bench", type=Path)
    parser.add_argument("bench107", type=Path)
    parser.add_argument("rounds", nargs="?", type=int, default=2)
    args = parser.parse_args()
    if args.rounds < 1:
        parser.error("at least one ABBA round is required")
    print(f"ARM runner throughput, median of {2 * args.rounds} adjacent comparisons per workload")
    current, frozen = args.bench.resolve(), args.bench107.resolve()
    compare(current, frozen, args.rounds, False)
    compare(current.with_name("parallel"), frozen.with_name("parallel107"), args.rounds, True)
