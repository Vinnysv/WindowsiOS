#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Build the native D3D11 backend with fence and texture-view fixes.
# The release sysroot provides the iPhoneOS LLVM 15 headers and archives.
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
sys="$(cd "${1:?path to sysroot-ios-arm64 required}" && pwd)"
out="$root/build/wddm"
mkdir -p "$out"
tmp="$(mktemp -d "${RUNNER_TEMP:-${TMPDIR:-/tmp}}/winvm-dxmt.XXXXXXXX")"
src="$tmp/dxmt"
dxmt=0df22f61837f39c701f025aac1eb9783ec95a963
dxn=5f17578dafb97d107abcc81d4e439bcc27d3ae88
headers=9df86f2341616ef1888ae59919feaa6d4fad693d
sdk="$(xcrun --sdk iphoneos --show-sdk-path)"
cc="$(xcrun --sdk iphoneos --find clang)"
cxx="$(xcrun --sdk iphoneos --find clang++)"
command -v xxd >/dev/null
if ! xcrun --sdk iphoneos metal --version; then
    echo 'The iOS Metal compiler is required for DXMT. Select an Xcode with the Metal Toolchain installed.' >&2
    exit 1
fi
xcrun --sdk iphoneos --find metallib
fetch_source() {
    local dest="$1" url="$2" rev="$3"
    git init -q "$dest"
    git -C "$dest" fetch --depth=1 --no-tags "$url" "$rev"
    git -C "$dest" checkout -q --detach FETCH_HEAD
    test "$(git -C "$dest" rev-parse HEAD)" = "$rev"
}
fetch_source "$src" https://github.com/utmapp/dxmt.git "$dxmt"
python3 "$root/scripts/dxmt_ios_memory.py" "$src"
python3 "$root/scripts/dxmt_queue_start.py" "$src"
python3 "$root/scripts/dxmt_overlap.py" "$src"
python3 "$root/scripts/dxmt_shared_map.py" "$src"
python3 "$root/scripts/dxmt_shared_order.py" "$src"
test "$(git -C "$src" rev-parse HEAD:include/native/directx)" = "$headers"
grep -Fxq "revision = $dxn" "$src/subprojects/directx-native.wrap"
fetch_source "$src/include/native/directx" https://github.com/misyltoad/mingw-directx-headers.git "$headers"
fetch_source "$src/subprojects/directx-native" https://github.com/osy/directx-native.git "$dxn"
python3 - "$tmp" "$sys" "$sdk" "$cc" "$cxx" <<'PY'
from pathlib import Path
import re,sys
tmp,sysroot,sdk,cc,cxx=map(Path,sys.argv[1:])
src=tmp/'dxmt'
llvm=(sysroot/'include/llvm/Config/llvm-config.h').read_text()
if not re.search(r'^#define\s+LLVM_VERSION_MAJOR\s+15\b',llvm,re.M):
    raise SystemExit('Expected LLVM 15 in UTM iOS sysroot')
required=set(re.findall(r'-l(LLVM\w+)', (src/'src/airconv/meson.build').read_text()))
missing=[x for x in sorted(required) if not (sysroot/'lib'/f'lib{x}.a').is_file()]
if not required or missing:raise SystemExit(f'Incomplete LLVM archive set: {missing}')
# Use the app's own tmp directory for producer textures. The Darwin
# implementation retains its original fd flags, truncation and error paths.
# Only the name allocation changes. Consumers still receive descriptors.
unit=src/'subprojects/directx-native/src/dxn_shm_darwin.c'
text=unit.read_text()
start=text.index('    /* Under App Sandbox',text.index('dxn_shm_create('))
end=text.index('    int fdflags =',start)
assert 'shm_open(' in text[start:end]
text=text[:start]+'''    /* Windows iOS modification: private, immediately unlinked storage. */
    const char *dir = getenv("TMPDIR");
    if (!dir || !*dir) {
        errno = EINVAL;
        return -1;
    }
    char *name = NULL;
    if (asprintf(&name, "%s/dxmt-XXXXXX", dir) < 0)
        return -1;
    int fd = mkstemp(name);
    if (fd < 0 || unlink(name) < 0) {
        int saved = errno;
        if (fd >= 0)
            close(fd);
        free(name);
        errno = saved;
        return -1;
    }
    free(name);

'''+text[end:]
unit.write_text(text)
flags=['-target','arm64-apple-ios17.0','-isysroot',str(sdk)]
link=flags+['-Wl,-headerpad_max_install_names']
# No include directory for the old directx-native headers in sysroot.
# DXMT adds its LLVM include path only where required by the AIR compiler.
(tmp/'ios.ini').write_text(f"""[binaries]
c = '{cc}'
cpp = '{cxx}'
objc = '{cc}'
objcpp = '{cxx}'
ar = '/usr/bin/ar'
strip = '/usr/bin/strip'
[host_machine]
system = 'darwin'
subsystem = 'ios'
cpu_family = 'aarch64'
cpu = 'arm64'
endian = 'little'
[properties]
needs_exe_wrapper = true
has_function_pipe2 = false
has_function_dup3 = false
[built-in options]
c_args = {flags!r}
cpp_args = {flags!r}
objc_args = {flags!r}
objcpp_args = {flags!r}
c_link_args = {link!r}
cpp_link_args = {link!r}
objc_link_args = {link!r}
objcpp_link_args = {link!r}
""")
PY
unset PKG_CONFIG_PATH PKG_CONFIG_SYSROOT_DIR
meson setup "$tmp/obj" "$src" --prefix="$tmp/install" --cross-file="$tmp/ios.ini" \
    --wrap-mode=nodownload --force-fallback-for=directx-native --buildtype=release \
    -Dnative_llvm_path="$sys" -Denable_d3d12=false -Denable_nvapi=false \
    -Denable_nvngx=false -Denable_tests=false
meson compile -C "$tmp/obj" -j "${DXMT_JOBS:-3}" dxmt-native
file="$out/dxmt-native"
cp -L "$tmp/obj/src/dxmt-native/libdxmt-native.dylib" "$file"
xcrun lipo "$file" -verify_arch arm64
xcrun install_name_tool -id @rpath/dxmt-native.framework/dxmt-native "$file"
xcrun otool -L "$file" | tee "$tmp/deps.txt"
while IFS= read -r dep; do
    case "$dep" in
        /System/Library/*|/usr/lib/*|@rpath/dxmt-native.framework/dxmt-native) ;;
        *) echo "Unexpected link dependency $dep" >&2; exit 1 ;;
    esac
done < <(awk 'NR>1 {print $1}' "$tmp/deps.txt")
xcrun nm -gU "$file" > "$tmp/symbols.txt"
for sym in D3D11CreateDevice CreateDXGIFactory1 dxmt_native_abi_version dxmt_shared_map dxmt_shared_unmap; do
    grep -q " _$sym$" "$tmp/symbols.txt"
done
for name in LICENSE COPYING.LIB LICENSE.OLD; do cp "$src/$name" "$out/dxmt-$name"; done
cp "$src/subprojects/directx-native/LICENSE" "$out/directx-native.LICENSE"
(cd "$out" && shasum -a 256 dxmt-native > dxmt-native.sha256)
