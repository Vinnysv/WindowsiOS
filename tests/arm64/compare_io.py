"""Compare RAM and NVMe tests with builds 108 and 109 on one ARM runner."""
import argparse
import math
import os
from pathlib import Path
from statistics import median
import subprocess


SUITES = {
    "memory": {
        "mem_pair": "MiB/s", "mem_struct": "MiB/s", "mem_unaligned": "MiB/s",
        "mem_lsl": "ns", "mem_uxtw": "ns",
    },
    "storage": {
        "nvme_read": "MiB/s", "nvme_write": "MiB/s",
        "nvme_scatter_read": "MiB/s", "nvme_scatter_write": "MiB/s",
        "nvme_4k_read": "us", "nvme_4k_write": "us",
        "nvme_4k_read_p95": "us", "nvme_4k_write_p95": "us",
    },
}
BASELINES = ("108", "109")
VERSIONS = (*BASELINES, "new")
# Rotate all three positions. Immediately reverse each order to balance
# relative placement even in a short four-round comparison.
ORDERS = []
for i in range(len(VERSIONS)):
    order = VERSIONS[i:] + VERSIONS[:i]
    ORDERS.extend([order, order[::-1]])


def parse(output, suite):
    expected = SUITES[suite]
    values = {}
    for line in output.splitlines():
        fields = line.split()
        if "wrong result" in line.lower() or "mismatch" in line.lower():
            raise ValueError(line)
        if not fields or fields[0] != "METRIC":
            continue
        if len(fields) != 4:
            raise ValueError(f"malformed metric {line!r}")
        _, name, raw, unit = fields
        value = float(raw)
        if (name in values or expected.get(name) != unit or
                not math.isfinite(value) or value <= 0):
            raise ValueError(f"duplicate, unexpected or invalid metric {line!r}")
        values[name] = value
    if values.keys() != expected.keys():
        raise ValueError(f"missing metrics {sorted(expected.keys() - values.keys())}")
    return values


def sample(program, suite, settings):
    # The frozen binaries run with their own engine defaults. The same
    # deferred guest flush policy applies to all controller measurements.
    env = {k: v for k, v in os.environ.items() if not k.startswith("HV_")}
    env["HV_FLUSH"] = "1"
    env.update(settings)
    result = subprocess.run([program], env=env, timeout=60, text=True,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    try:
        result.check_returncode()
        return parse(result.stdout, suite)
    except (ValueError, subprocess.CalledProcessError) as error:
        raise SystemExit(f"{program} failed ({error})\n{result.stdout}") from error


def change(samples, baseline, metric, unit):
    ratios = []
    for run in samples:
        old, new = run[baseline][metric], run["new"][metric]
        ratios.append(100 * (new / old - 1 if unit == "MiB/s" else 1 - new / old))
    return f"{median(ratios):+7.1f}% [{min(ratios):+6.1f}%, {max(ratios):+6.1f}%]"


def compare(directory, suite, rounds, settings):
    programs = {v: directory / (suite if v == "new" else suite + v) for v in VERSIONS}
    if len({(p.stat().st_dev, p.stat().st_ino) for p in programs.values()}) != 3:
        raise SystemExit(f"{suite} requires three different executables")
    samples = []
    for r in range(rounds):
        order = ORDERS[r % len(ORDERS)]
        print(f"{suite} {r+1}/{rounds} " + " ".join(order), flush=True)
        samples.append({v: sample(programs[v], suite, settings if v == "new" else {})
                        for v in order})
    print("metric             unit         108         109         new"
          "     vs 108 [min, max]             vs 109 [min, max]")
    for metric, unit in SUITES[suite].items():
        raw = [median(run[v][metric] for run in samples) for v in VERSIONS]
        gains = [change(samples, v, metric, unit) for v in BASELINES]
        print(f"{metric:18s} {unit:5s} " + " ".join(f"{x:11.3f}" for x in raw)
              + "   " + "   ".join(gains))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("rounds", nargs="?", type=int, default=4)
    parser.add_argument("--suite", choices=SUITES)
    parser.add_argument("--passes", type=lambda v: int(v, 0), help="candidate pass mask")
    parser.add_argument("--buffered", action="store_true", help="disable candidate direct NVMe")
    parser.add_argument("--wide-asid", action="store_true", help="enable candidate wide ASID stash")
    args = parser.parse_args()
    if args.rounds < 1:
        parser.error("at least one round is required")
    settings = {k: os.environ[k] for k in ("HV_TRANSLATION_PASSES", "HV_WIDE_ASID",
                "HV_NVME_DIRECT", "HV_PROFILE_LOOPS") if k in os.environ}
    if args.passes is not None:
        if not 0 <= args.passes < 2**32:
            parser.error("expected unsigned 32-bit pass mask")
        settings["HV_TRANSLATION_PASSES"] = str(args.passes)
    if args.buffered:
        settings["HV_NVME_DIRECT"] = "0"
    if args.wide_asid:
        settings["HV_WIDE_ASID"] = "1"
    print("ARM runner medians. Paired gains show increased bandwidth or reduced latency.")
    if args.suite != "memory":
        print("Temporary backing files, host page cache and deferred guest flush enabled.")
    if settings:
        print("Candidate overrides " + " ".join(f"{k}={v}" for k, v in settings.items()))
    for suite in [args.suite] if args.suite else SUITES:
        compare(args.directory.resolve(), suite, args.rounds, settings)
