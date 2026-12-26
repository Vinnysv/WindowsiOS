"""Compare like-for-like exported guest reports. Usage: compare.py base.csv next.csv"""
import argparse
import csv
from pathlib import Path

def read(path):
    with path.open(encoding="utf-8-sig", newline="") as f:
        rows = list(csv.DictReader(f))
    meta = {r["metric"]:r["value"] for r in rows if r["sample"] in {"0", "1"}}
    if meta.get("failed_checks") != "0.000000":
        raise ValueError(f"{path.name} has a failed or incomplete check")
    sample = {"deep":"-1", "quick":"1", "internet":"0"}[meta["mode"]]
    data = {r["metric"]:(float(r["value"]), r["unit"]) for r in rows
            if r["sample"] == sample and r["unit"] in {"frames/s", "tiles/s", "MiB/s", "Mbit/s", "ms", "ns/access"}}
    return meta, data

if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("baseline",type=Path)
    p.add_argument("candidate",type=Path)
    args = p.parse_args()
    a, first = read(args.baseline)
    b, second = read(args.candidate)
    for field in ("platform","mode","benchmark","focus","logical_cpus","ram_total","screen_width","screen_height"):
        if a.get(field) != b.get(field):
            p.error(f"Different {field} values ({a.get(field)} vs {b.get(field)}). Match settings first.")
    print(a["platform"], a["mode"], "   Positive gain means faster.")
    for key in ["OpenGL_renderer","OpenGL_version","GL_pixel_format","D3D11_hardware_device"]:
        if a.get(key) != b.get(key):
            print(f"Changed {key}: {a.get(key)} -> {b.get(key)}")
    print(f"{'Measurement':30} {'Before':>11} {'After':>11} {'Gain':>9}   Unit")
    for name in sorted(first.keys() | second.keys()):
        if name not in first or name not in second:
            print(f"{name:30} insufficient samples")
            continue
        v, unit = first[name]
        new, unit2 = second[name]
        if v <= 0 or unit != unit2:
            continue
        gain = (new/v - 1) * (-100 if unit in {"ms","ns/access"} else 100)
        print(f"{name:30} {v:11.3f} {new:11.3f} {gain:+8.1f}%   {unit}")
