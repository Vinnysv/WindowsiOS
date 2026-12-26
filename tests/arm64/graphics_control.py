"""Compare the core and storage with 112. Linux has no iOS presenter."""
from compare_io import SUITES, sample
from pathlib import Path
import statistics as st
import sys
from hashlib import sha256

# Freeze the exact sparse-cache and GPU burst changes. Keep comparing
# every benchmark against the original independent build 112 checkout.
reviewed = {
    'core/cpu.h': '39b2d69e212cc3ec5bd463d361d9e8364677d826eddba8b4dfb04ca0a02069f5',
    'core/machine.h': 'da247a4cce211319bb1ba7692380612265eec54f2eaec698aaf058e25485742a',
    'core/machine.c': '1da0d22f1b985d381766c9c9c8e0f62643e7fde19e9511689bd08c5e82827415',
    'core/memop.h': '3358fda3d0979442bcb4b2b152874f1d06328dba9d54dcd12ca023a2150f2e9d',
    'core/memop.c': '5c18c64269515c9c6a6b36b781ab5215a1b9ae88bca75c536a113ec1670651e7',
    'core/gpu_memory.h': '624f469d40338dd0229f67c3c4e69be737e680f6c74268577e494c29c06a651a',
    'core/mmu.c': '5e8b57587d8998684d22baa833ac0ded567205e4071fb837c3f079b1ad69177a',
    'core/dispatch.c': '3bdc525c9f231ba23c1b3fe676d2651a63591d76b33e1f28400fb12244f4d42c',
}
for name, expected in reviewed.items():
    if sha256(Path(name).read_bytes().replace(b'\r\n',b'\n')).hexdigest() != expected:
        raise SystemExit(f"Unexpected change to reviewed GPU and cache source {name}")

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
            if item.as_posix() in reviewed:
                continue
            if item.is_file() and item.read_bytes()!=(Path("build/frozen112")/item).read_bytes():
                raise SystemExit(f"Unexpected change to 112 reference source: {item}")
    print(f"control 112 {suite} frozen sources and pinned changes match")
