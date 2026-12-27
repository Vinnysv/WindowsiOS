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
    'core/translate.c': 'a3fd57ed7c3206daf9fe790ec63429b6610e5c8bec2e8261c46a006a3c6475a9',
    'core/leaf_inline.inc': '8377034c9becbd11a7e64c8c4a33edfd505fdc6bb6ce6d2d98b081f40d1d25b2',
    'core/cpu.h': '1bf5f795959a51ceba8ff9665db71de77861bc530351d6ac3d7f9103a14e44ef',
    'core/machine.h': '1a913a7a4f328522fa81c39c09f9f3a7151c096b5cb245bb801cf384bb2d1432',
    'core/machine.c': 'a25a99e7652ddd00c5b01c40f7f1b8dec551bac444732e59ce1ab17fa865eee1',
    'core/memop.h': '3358fda3d0979442bcb4b2b152874f1d06328dba9d54dcd12ca023a2150f2e9d',
    'core/memop.c': '9c61ad2b44a8c2e3c2d2c054e3efeb7e95341a096ee2ec5390b7d100a740f719',
    'core/gpu_memory.h': '624f469d40338dd0229f67c3c4e69be737e680f6c74268577e494c29c06a651a',
    'core/mmu.c': 'be7cae32b61de5e9ec61fa53894d151470960c8ff6712d8346cb1934de90b882',
    'core/dispatch.c': '90db664b245103a6dd30e7d845949f5a7b26f1c26bc73eb90c56ed55c3683e20',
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
