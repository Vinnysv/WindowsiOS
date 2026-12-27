"""Compare the core and storage with 112. Linux has no iOS presenter."""
from compare_io import SUITES, sample
from pathlib import Path
import statistics as st
import sys
from hashlib import sha256

# Freeze the exact changes since: sparse cache, GPU bursts, global kernel
# translations, wake-up watching and background disk transfers. Keep comparing
# every benchmark against the original independent build 112 checkout.
reviewed = {
    'core/cpu.h': '1bf5f795959a51ceba8ff9665db71de77861bc530351d6ac3d7f9103a14e44ef',
    'core/machine.h': '65d4a419dd5f4e6ab8552cb975b286c64ca786263df2c68b9645f9d602f8bcd5',
    'core/machine.c': 'fee2efa533de22bfd6b7e1b5c4c9e3737eb06c23a47ea457f2b19b4cb4936d59',
    'core/memop.h': '3358fda3d0979442bcb4b2b152874f1d06328dba9d54dcd12ca023a2150f2e9d',
    'core/memop.c': '5c18c64269515c9c6a6b36b781ab5215a1b9ae88bca75c536a113ec1670651e7',
    'core/gpu_memory.h': '624f469d40338dd0229f67c3c4e69be737e680f6c74268577e494c29c06a651a',
    'core/mmu.c': 'be7cae32b61de5e9ec61fa53894d151470960c8ff6712d8346cb1934de90b882',
    'core/dispatch.c': 'f19fd547044c36d6e5f80dc2a2fdee46939d8d4255d772b1810fd2fa42b30cb8',
    'core/exception.c': '5f6ad430fb2207efaa1e1ff54a7434dfe6582c306f6d91b7276a743c10ae9e25',
    'core/mmu.h': '8b2a13965b2925b8b5c1663697e2d3cb328f6234c335da7bd5cdca55caf06511',
    'core/sysreg.c': '5744d75a892691515087ded782406cc64b94d20982723a1023c1055bdec80d88',
    'devices/nvme.c': '7e35f8d5426c7db4a95a653c3b753416d5c94363c5f914814d56ff786ef18149',
    'devices/nvme.h': 'f18a04c73de48e467799dc24ae459ffa91db54ce9bee676355cacaecee906a09',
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
