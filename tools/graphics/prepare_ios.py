# SPDX-License-Identifier: GPL-2.0-or-later
"""Sync the GPU bridge's checked-in resource to the native reference shader."""
import argparse
from pathlib import Path
import subprocess
import sys
from zipfile import ZipFile


ROOT = Path(__file__).resolve().parents[2]
RESOURCE = ROOT / "ios/Sources/Resources/graphics.metal.txt"


def verify_archive(archive, source):
    with ZipFile(archive) as z:
        entries = [entry for entry in z.infolist()
                   if len(Path(entry.filename).parts) == 3
                   and entry.filename.startswith("Payload/")
                   and entry.filename.endswith(".app/" + RESOURCE.name)]
        if len(entries) != 1 or entries[0].file_size > 1024 * 1024:
            raise SystemExit("Expected one GPU shader in the packaged app.")
        if z.read(entries[0]).replace(b"\r\n", b"\n") != source:
            raise SystemExit("Packaged GPU shader differs from the native reference.")
        print("Verified", entries[0].filename)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true", help="fail on a missing or stale resource")
    parser.add_argument("--ipa", type=Path, help="also check the resource in a built IPA")
    args = parser.parse_args()
    subprocess.run([sys.executable, str(Path(__file__).with_name("shaders.py")), "metal"], check=True)
    # Normalize CRLF checkouts so Windows preparation matches Apple builds.
    source = (ROOT / "build/reference/graphics.metal").read_bytes().replace(b"\r\n", b"\n")
    if not source or any(sig not in source for sig in (b"vertex Out vs(", b"fragment float4 ps(",
                                                       b"kernel void simulate(")):
        raise SystemExit("Native reference shader lacks required GPU bridge entry points.")
    if not RESOURCE.exists() or RESOURCE.read_bytes().replace(b"\r\n", b"\n") != source:
        if args.check or args.ipa:
            raise SystemExit("Regenerate graphics.metal.txt with python3 tools/graphics/prepare_ios.py")
        RESOURCE.parent.mkdir(parents=True, exist_ok=True)
        RESOURCE.write_bytes(source)
    print("Verified", RESOURCE.relative_to(ROOT))
    if args.ipa:
        verify_archive(args.ipa, source)


if __name__ == "__main__":
    main()
