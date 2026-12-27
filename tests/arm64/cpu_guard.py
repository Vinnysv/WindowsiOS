"""Check CPU throughput on the Windows-compiled fixture against a frozen build."""
import os
from pathlib import Path
import statistics
import subprocess
import sys

folder = Path(sys.argv[1]).resolve()
baseline = sys.argv[2] if len(sys.argv)>2 else "109"
if baseline not in ("109","112"): raise ValueError("Unknown baseline")
env = dict(os.environ, HV_CPU_GUARD="1")
def run(suffix):
    p = subprocess.run([folder / ("fragment"+suffix)], env=env, timeout=50,
                       text=True, check=True, stdout=subprocess.PIPE)
    rows = {int(n): float(ms) for line in p.stdout.splitlines()
            if line.startswith("cpu_guard ") for _,n,ms in [line.split()]}
    if set(rows) != {1,6} or not all(0 < v < 30000 for v in rows.values()):
        raise SystemExit("Missing CPU measurements")
    return rows
trials = []
def measure(pairs):
    for i in range(pairs):
        versions = (baseline,"") if i % 2 == 0 else ("",baseline)
        trials.append({v:run(v) for v in versions})
def changes(n):
    return [100*(p[baseline][n]/p[""][n]-1) for p in trials]
measure(8)
# Six workers on four cores differ by 8% from one run to the next, so eight
# pairs can miss the limit by chance. All of the pairs count in the decision.
if any(statistics.median(changes(n)) < -2 for n in [1,6]):
    print("guard: measuring 32 more pairs")
    measure(32)
failed = []
for n in [1,6]:
    gains = changes(n)
    center = statistics.median(gains)
    print(f"guard {n} worker(s) vs {baseline} median {center:+.2f}%  pairs",
          " ".join(f"{v:+.2f}" for v in gains))
    if center < -2:
        failed.append(n)
if failed:
    raise SystemExit(f"CPU regression over 2% vs {baseline} at {failed} workers")
