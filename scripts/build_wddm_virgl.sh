#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Rebuild UTM's pinned iOS virgl renderer for a single app container.
# Expects sysroot-ios-arm64 from the verified UTM v5.0.9-2 sysroot.
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
sys="$(cd "${1:?path to sysroot-ios-arm64 required}" && pwd)"
out="$root/build/wddm"
mkdir -p "$out"
tmp="$(mktemp -d "${RUNNER_TEMP:-${TMPDIR:-/tmp}}/winvm-virgl.XXXXXXXX")"
src="$tmp/src"
revision=dd0652b13e589c4c124ea79123a3adcd85173f4f
git init -q "$src"
git -C "$src" fetch --depth=1 --no-tags https://github.com/utmapp/virglrenderer.git "$revision"
git -C "$src" checkout -q --detach FETCH_HEAD
test "$(git -C "$src" rev-parse HEAD)" = "$revision"
python3 "$root/scripts/guard_neptune_maps.py" "$src/src/neptune/npt_resource.c"
python3 "$root/scripts/neptune_poll.py" "$src/src/neptune"
python3 "$root/scripts/virgl_shared_map.py" "$src"
python3 "$root/scripts/virgl_submission.py" "$src"
# The SDK's installed DXMT headers can predate optional Neptune symbols.
# Resolve against the exact header ABI in the renderer's own pinned wrap.
dxn=942bd55dc51c06ec6b905bbf64ebab8e913aed43
grep -Fxq "revision = $dxn" "$src/subprojects/directx-native.wrap"
git init -q "$tmp/directx-native"
git -C "$tmp/directx-native" fetch --depth=1 --no-tags https://github.com/osy/directx-native.git "$dxn"
git -C "$tmp/directx-native" checkout -q --detach FETCH_HEAD
test "$(git -C "$tmp/directx-native" rev-parse HEAD)" = "$dxn"
sdk="$(xcrun --sdk iphoneos --show-sdk-path)"
cc="$(xcrun --sdk iphoneos --find clang)"
python3 - "$tmp" "$sys" "$sdk" "$cc" <<'PY'
from pathlib import Path
import shutil,sys,yaml
tmp,sysroot,sdk,cc=map(Path,sys.argv[1:])
src=tmp/'src'
# All workers run inside this process. An unlinked, private file provides
# mmap and descriptor passing without requiring an iOS App Group.
unit=src/'src/mesa/util/anon_file.c'
text=unit.read_text()
start=text.index('#elif defined(__APPLE__)',text.index('os_create_anonymous_file('))
end=text.index('#elif defined(__OpenBSD__)',start)
assert 'shm_open(' in text[start:end]
text=text[:start]+'''#elif defined(__APPLE__)
   (void)debug_name;
   const char *dir = getenv("TMPDIR");
   char *name = NULL;
   if (!dir || !*dir || size < 0) {
      errno = EINVAL;
      return -1;
   }
   if (asprintf(&name, "%s/virgl-XXXXXX", dir) < 0)
      return -1;
   fd = mkstemp(name);
   if (fd >= 0 && (unlink(name) < 0 || fcntl(fd, F_SETFD, FD_CLOEXEC) < 0)) {
      int saved = errno;
      close(fd);
      free(name);
      errno = saved;
      return -1;
   }
   free(name);
'''+text[end:]
unit.write_text(text)
# Restrict pkg-config to the SDK libraries and pinned DirectX headers.
# Its upstream .pc files contain absolute paths to a different build host.
lib=tmp/'lib'
lib.mkdir()
view=tmp/'include'
view.mkdir()
for path in (sysroot/'include').iterdir():
    if path.name != 'directx-native':
        (view/path.name).symlink_to(path)
(view/'directx-native').symlink_to(tmp/'directx-native/include/directx-native')
assert 'PFN_dxn_set_executable_path' in (view/'directx-native/dxn_embedder.h').read_text()
for name,framework,version in [('epoxy','epoxy.0','1.5.9'),('vulkan','vulkan.1','1.4.337'),
                              ('directx-native-headers',None,'1.0')]:
    libs=''
    if framework:
        file=sysroot/'Frameworks'/(framework+'.framework')/framework
        if not file.is_file():raise SystemExit(f'Missing {file}')
        (lib/f'lib{name}.dylib').symlink_to(file)
        libs=f'-L"{lib}" -l{name}'
    inc = view
    (lib/f'{name}.pc').write_text(f"""Name: {name}
Description: UTM iOS dependency
Version: {version}
Libs: {libs}
Cflags: -I"{inc}"
epoxy_has_egl=1
epoxy_has_glx=0
""")
for header in [tmp/'directx-native/include/directx-native/dxn_embedder.h', sysroot/'include/epoxy/egl.h']:
    if not header.is_file():raise SystemExit(f'Missing {header}')
flags=['-target','arm64-apple-ios17.0','-isysroot',str(sdk)]
includes=['-I'+str(view)]
pkg=shutil.which('pkg-config')
if not pkg:raise SystemExit('pkg-config is required')
(tmp/'ios.ini').write_text(f"""[binaries]
c = '{cc}'
objc = '{cc}'
ar = '/usr/bin/ar'
strip = '/usr/bin/strip'
pkg-config = '{pkg}'
[host_machine]
system = 'darwin'
cpu_family = 'aarch64'
cpu = 'arm64'
endian = 'little'
[properties]
needs_exe_wrapper = true
has_function_pipe2 = false
has_function_dup3 = false
pkg_config_libdir = '{lib}'
[built-in options]
c_args = {flags+includes!r}
objc_args = {flags+includes!r}
c_link_args = {flags+['-Wl,-headerpad_max_install_names,-no_adhoc_codesign']!r}
objc_link_args = {flags+['-Wl,-headerpad_max_install_names,-no_adhoc_codesign']!r}
""")
PY
unset PKG_CONFIG_PATH PKG_CONFIG_SYSROOT_DIR
export PKG_CONFIG_LIBDIR="$tmp/lib"
meson setup "$tmp/obj" "$src" --prefix="$tmp/install" --cross-file="$tmp/ios.ini" \
    --wrap-mode=nodownload --buildtype=release --default-library=shared \
    -Dtests=false -Dplatforms=egl -Dcheck-gl-errors=false -Dvenus=true \
    -Dneptune=true -Dvulkan-dload=false -Drender-server-mode=thread -Drender-server-worker=thread
if ! meson compile -C "$tmp/obj" virglrenderer > "$tmp/log" 2>&1; then
    grep -E 'FAILED:|error:|Undefined symbols|ld: ' "$tmp/log" | head -60 || true
    tail -25 "$tmp/log"
    exit 1
fi
file="$out/virglrenderer.1"
cp -L "$tmp/obj/src/libvirglrenderer.1.dylib" "$file"
xcrun lipo "$file" -verify_arch arm64
xcrun install_name_tool -id @rpath/virglrenderer.1.framework/virglrenderer.1 "$file"
while IFS= read -r dep; do
    case "$dep" in
        */libepoxy*.dylib) new=epoxy.0 ;;
        */libvulkan*.dylib) new=vulkan.1 ;;
        /System/Library/*|/usr/lib/*|@rpath/virglrenderer.1.framework/virglrenderer.1|@rpath/epoxy.0.framework/epoxy.0|@rpath/vulkan.1.framework/vulkan.1) continue ;;
        *) echo "Unexpected link dependency $dep" >&2; exit 1 ;;
    esac
    xcrun install_name_tool -change "$dep" "@rpath/$new.framework/$new" "$file"
done < <(xcrun otool -L "$file" | awk 'NR>1 {print $1}')
xcrun otool -L "$file"
xcrun nm -gU "$file" > "$tmp/symbols.txt"
for sym in init create_handle_for_scanout context_create_fence resource_map; do
    grep -q " _virgl_renderer_$sym$" "$tmp/symbols.txt"
done
cp "$src/COPYING" "$out/virglrenderer.LICENSE"
(cd "$out" && shasum -a 256 virglrenderer.1 > virglrenderer.1.sha256)
