"""Compare a candidate ARM64 engine against build 109 in paired ABBA runs."""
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
    "bench_counted", "bench_indexed", "bench_intreg", "bench_frame", "bench_diamond",
    "bench_indirect",
}
PARALLEL = {f"{kind}_{n}cpu" for kind in ("compute", "contention") for n in (1, 2, 6)}
FRAGMENT = {"frag_contiguous", "frag_separated", "frag_shuffled"}
SUITES = {"bench": BENCH, "fragment": FRAGMENT, "parallel": PARALLEL}
SINGLE = re.compile(r"(\w+)\s+native\s+([\d.]+) ms\s+jit\s+([\d.]+) ms\b")
PAGED = re.compile(SINGLE.pattern + r"\s+checksum=(\d+)")
MULTI = re.compile(
    r"parallel (\w+) workers=(\d+) native_ms=([\d.]+) jit_ms=([\d.]+) "
    r"checksum=([0-9a-fA-F]+) increments=(\d+)"
)


def parse(output, suite):
    """The binaries also verify guest results against native on every invocation."""
    rows = {}
    checks = {}
    for line in output.splitlines():
        if "WRONG RESULT" in line or "mismatch" in line.lower():
            raise ValueError(line)
        if suite == "parallel":
            match = MULTI.fullmatch(line)
            if not match:
                continue
            name = f"{match[1]}_{match[2]}cpu"
            native, jit = float(match[3]), float(match[4])
            checks[name] = (int(match[5], 16), int(match[6]))
        else:
            match = PAGED.fullmatch(line) if suite == "fragment" else SINGLE.match(line)
            if not match:
                continue
            name, native, jit = match[1], float(match[2]), float(match[3])
            if suite == "fragment":
                checks[name] = int(match[4])
                if checks[name] != 2321190:
                    raise ValueError(f"incorrect terrain checksum {line}")
        if name in rows or not all(t > 0 and math.isfinite(t) for t in (native, jit)):
            raise ValueError(f"duplicate or invalid timing {line}")
        rows[name] = native, jit
    expected = SUITES[suite]
    if rows.keys() != expected:
        raise ValueError(f"missing or unexpected test names {sorted(rows.keys() ^ expected)}")
    if suite == "bench" and re.findall(r"^terrain checksum (.*)$", output, re.M) != ["2321190"] * 2:
        raise ValueError("incorrect or missing terrain checksums")
    return rows, checks


def sample(program, candidate, suite, settings, show_profile=False):
    env = os.environ.copy()
    if candidate:
        env.update(settings)
        env["HV_GROUPS"] = "0"
        env.setdefault("HV_DENSE_READ", "1")
        env.setdefault("HV_CODE_BANKS", "1")
        if env.get("HV_PROFILE_LOOPS") == "0":
            env.pop("HV_REQUIRE_PROFILE", None)
        elif suite == "fragment" and "HV_TRANSLATION_PASSES" not in env:
            env.setdefault("HV_REQUIRE_PROFILE", "1")
    else:
        for key in ("HV_GROUPS", "HV_DENSE_READ", "HV_CODE_BANKS", "HV_TRANSLATION_PASSES",
                    "HV_PROFILE_LOOPS", "HV_REQUIRE_PROFILE"):
            env.pop(key, None)
    run = subprocess.run([program], env=env, timeout=45, text=True,
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    try:
        run.check_returncode()
        if show_profile and suite == "fragment":
            for line in run.stdout.splitlines():
                if line.startswith("profile "):
                    print(line)
        return parse(run.stdout, suite)
    except (ValueError, subprocess.CalledProcessError) as error:
        raise SystemExit(f"{program} failed ({error})\n{run.stdout}") from error


def compare(current, frozen, rounds, suite, settings):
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
                pair[candidate], checks = sample(program, candidate, suite, settings,
                                                  show_profile=candidate and not pairs)
                if reference is None:
                    reference = checks
                if checks != reference:
                    raise SystemExit(f"{program} inconsistent results {checks} vs {reference}")
            pairs.append(pair)
    print("workload          109 ms    new ms     paired gain     min to max     new/native")
    factors = {}
    for name in pairs[0][False]:
        a = [p[False][name][1] for p in pairs]
        b = [p[True][name][1] for p in pairs]
        gains = [100 * (x / y - 1) for x, y in zip(a, b)]
        factors[name] = median(x / y for x, y in zip(a, b))
        ratio = median(100 * p[True][name][0] / p[True][name][1] for p in pairs)
        print(f"{name:16s} {median(a):7.3f}   {median(b):7.3f}     {median(gains):+7.1f}%"
              f"   {min(gains):+6.1f}% to {max(gains):+6.1f}%     {ratio:5.1f}%")
    if suite != "parallel":
        geomean = math.exp(sum(map(math.log, factors.values())) / len(factors))
        worst = min(factors, key=factors.get)
        print(f"{suite} geometric mean {100*(geomean-1):+.1f}%   "
              f"lowest {worst} {100*(factors[worst]-1):+.1f}%")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bench", type=Path)
    parser.add_argument("bench109", type=Path)
    parser.add_argument("rounds", nargs="?", type=int, default=2)
    parser.add_argument("--passes", type=lambda s: int(s, 0),
                        help="override HV_TRANSLATION_PASSES for the candidate")
    parser.add_argument("--no-profile", action="store_true",
                        help="set HV_PROFILE_LOOPS=0 for the candidate")
    parser.add_argument("--suite", choices=SUITES, help="repeat only this suite")
    args = parser.parse_args()
    if args.rounds < 1:
        parser.error("at least one ABBA round is required")
    settings = {k: os.environ[k] for k in ("HV_TRANSLATION_PASSES", "HV_PROFILE_LOOPS")
                if k in os.environ}
    if args.passes is not None:
        if not 0 <= args.passes < 2**32:
            parser.error("--passes must be an unsigned 32-bit mask")
        settings["HV_TRANSLATION_PASSES"] = str(args.passes)
    if args.no_profile:
        settings["HV_PROFILE_LOOPS"] = "0"
    print(f"ARM runner throughput, median of {2 * args.rounds} adjacent comparisons per workload")
    if settings:
        print("Candidate overrides " + " ".join(f"{k}={v}" for k, v in settings.items()))
    current, frozen = args.bench.resolve(), args.bench109.resolve()
    for suite in ([args.suite] if args.suite else SUITES):
        compare(current if suite == "bench" else current.with_name(suite),
                frozen if suite == "bench" else frozen.with_name(suite + "109"),
                args.rounds, suite, settings)
