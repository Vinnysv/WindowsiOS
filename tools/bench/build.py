"""Build a standalone Windows ARM64 benchmark using LLVM-MinGW and Python."""
from pathlib import Path
import argparse, io, os, subprocess, zipfile, struct

root = Path(__file__).resolve().parent
out = root.parents[1] / "build" / "bench"
out.mkdir(parents=True, exist_ok=True)
args = argparse.ArgumentParser()
args.add_argument("--bin", type=Path, required=True, help="LLVM-MinGW bin directory")
args.add_argument("--host", action="store_true", help="also build a PC smoke-test binary")
options = args.parse_args()

# A reproducible compressed asset set. Content and file lengths are checked by
# the child process on each launch. No third-party application or game data.
archive = io.BytesIO()
with zipfile.ZipFile(archive, "w", compression=zipfile.ZIP_DEFLATED) as z:
    for i in range(64):
        pattern = bytes((j * 17 + i) % 256 for j in range(256))
        zi = zipfile.ZipInfo("asset%02d.dat" % i, (2026, 1, 1, 0, 0, 0))
        zi.create_system = 0
        z.writestr(zi, pattern * 256, compress_type=zipfile.ZIP_DEFLATED, compresslevel=6)
blob = archive.getvalue()
with (out / "assets.inc").open("w") as header:
    for i in range(0, len(blob), 32):
        print(",".join(map(str, blob[i:i+32])) + ",", file=header)

import sys
graphics=root.parent/"graphics"
subprocess.run([sys.executable, graphics/"shaders.py", "windows"],check=True)
for target in (["x86_64", "aarch64"] if options.host else ["aarch64"]):
    exe = out / ("QuickBench.exe" if target == "aarch64" else "HostTest.exe")
    compiler = options.bin / (target + "-w64-mingw32-clang++.exe")
    subprocess.run([compiler, "-std=c++17", "-O2", "-static", "-Wall", "-Wextra",
                    "-Werror", "-Wl,--no-insert-timestamp", "-I", out,
                    root / "bench.cpp", "-o", exe, "-lopengl32", "-lgdi32",
                    "-lwinhttp", "-lshell32", "-ld3d11", "-lole32"], check=True)
    data = exe.read_bytes()
    machine = struct.unpack_from("<H", data, struct.unpack_from("<I", data, 60)[0]+4)[0]
    assert machine == (0xaa64 if target == "aarch64" else 0x8664)
    print(exe, hex(machine), len(data))
    ui = out / ("TouchBench.exe" if target == "aarch64" else "HostTouch.exe")
    subprocess.run([compiler, "-std=c++17", "-O2", "-static", "-Wall", "-Wextra", "-Werror",
                    "-Wl,--no-insert-timestamp", "-mwindows", "-municode", root / "touch.cpp",
                    "-o", ui, "-lgdi32"], check=True)
    print(ui, ui.stat().st_size)
    gpu=out/("GraphicsBench.exe" if target=="aarch64" else "GraphicsHost.exe")
    subprocess.run([compiler, "-std=c++17", "-O2", "-static", "-Wall", "-Wextra",
                    "-Werror","-Wl,--no-insert-timestamp","-mwindows","-municode","-D_UNICODE",
                    "-I",out, graphics/"windows.cpp","-o",gpu,"-ld3d11","-ldxgi","-ld2d1",
                    "-ldwrite","-ldwmapi","-lcomctl32","-lgdi32","-lwinhttp","-lshell32","-lole32","-luuid"],check=True)
    buf=gpu.read_bytes()
    assert struct.unpack_from("<H",buf,struct.unpack_from("<I",buf,60)[0]+4)[0]==machine
    print(gpu,gpu.stat().st_size)
