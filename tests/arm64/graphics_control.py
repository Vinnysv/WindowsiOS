"""Compare the core and storage with 112. Linux has no iOS presenter."""
from compare_io import SUITES, sample
from pathlib import Path
import statistics as st
import sys

folder=Path(sys.argv[1]).resolve()
for suite,metrics in SUITES.items():
    runs=[]
    for i in range(6):
        order=("112","") if i%2==0 else ("","112")
        runs.append({v:sample(folder/(suite+v),suite,{}) for v in order})
    for name,unit in metrics.items():
        delta=[100*(r[""][name]/r["112"][name]-1)*(1 if unit=="MiB/s" else -1) for r in runs]
        print(f"control 112 {name} {st.median(delta):+.2f}% [{min(delta):+.2f}, {max(delta):+.2f}]")
    for entry in (("core","host/enter.S","host/jit_region.c","host/jit_region.h") if suite=="memory" else
                  ("devices/nvme.c","devices/nvme.h","devices/nvme_plan.inc","host/disk.c","host/disk.h")):
        path=Path(entry)
        for item in (path.glob("*") if path.is_dir() else [path]):
            # The slow path can pin guest-visible GPU memory. The common
            # translator, MMU, storage and JIT entry paths stay identical.
            if str(item) in ("core/machine.c","core/machine.h","core/memop.c","core/gpu_memory.h"):
                continue
            if item.is_file() and item.read_bytes()!=(Path("build/frozen112")/item).read_bytes():
                raise SystemExit(f"Unexpected change to 112 reference source: {item}")
    print(f"control 112 {suite} unchanged paths match")
