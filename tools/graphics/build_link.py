# SPDX-License-Identifier: GPL-2.0-or-later
"""Build MetalBench for the Windows ARM64 guest and optionally an x64 test host."""
import argparse
import hashlib
from pathlib import Path
import struct
import subprocess


ROOT = Path(__file__).resolve().parents[2]
OUTPUT = ROOT / "build" / "bench"


def build(bin_dir: Path, arch: str, name: str, machine: int) -> None:
    compiler = bin_dir / f"{arch}-w64-mingw32-clang++.exe"
    exe = OUTPUT / f"{name}.exe"
    subprocess.run([
        compiler, "-std=c++17", "-O2", "-static", "-Wall", "-Wextra", "-Werror",
        "-Wl,--no-insert-timestamp", "-municode", "-D_UNICODE", "-mwindows",
        "-I", ROOT / "host", ROOT / "tools/graphics/metal_client.cpp", "-o", exe,
        "-lws2_32", "-lwinhttp", "-lshell32", "-luser32", "-lgdi32", "-lole32", "-luuid",
    ], check=True)
    data = exe.read_bytes()
    offset = struct.unpack_from("<I", data, 60)[0]
    signature, actual = struct.unpack_from("<4sH", data, offset)
    if data[:2] != b"MZ" or signature != b"PE\0\0" or actual != machine:
        raise ValueError(f"Unexpected executable type for {name}")
    digest = hashlib.sha256(data).hexdigest().upper()
    (OUTPUT / f"{name}-SHA256.txt").write_text(digest + "\n", encoding="ascii")
    print(exe, arch, len(data), digest)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bin", type=Path, required=True, help="LLVM-MinGW bin directory")
    parser.add_argument("--host", action="store_true", help="also build MetalHost.exe for loopback tests")
    args = parser.parse_args()
    OUTPUT.mkdir(parents=True, exist_ok=True)
    build(args.bin, "aarch64", "MetalBench", 0xAA64)
    if args.host:
        build(args.bin, "x86_64", "MetalHost", 0x8664)


if __name__ == "__main__":
    main()
