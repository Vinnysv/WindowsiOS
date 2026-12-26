"""Use the exact QuickBench 1.1 terrain generator and memory loops on iOS."""
from pathlib import Path
src=Path(__file__).resolve().parents[1] / "bench" / "bench.cpp"
out=src.parents[2] / "build" / "reference"
out.mkdir(parents=True,exist_ok=True)
code=src.read_text()
cpu=code[code.index("static u32 mix"):code.index("struct Worker")].replace("__declspec(noinline)", "__attribute__((noinline))")
ram=code[code.index("static void memoryTest()"):code.index("static bool diskTest()")]
assert 'info("benchmark","1.1")' in code
(out/"work.inc").write_text(cpu+ram,encoding="utf-8")
