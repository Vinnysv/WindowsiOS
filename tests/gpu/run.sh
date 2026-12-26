#!/usr/bin/env bash
set -euo pipefail
b=build/gpu-check
mkdir -p "$b"
cc=(clang -std=gnu11 -Ihost -Idevices -Icore -Itests/arm64 -O2 -pthread)
cpp=(clang++ -std=c++17 -Ihost -Itools/graphics -O2 -pthread)
if [[ "${SANITIZE:-0}" == 1 ]]; then
    flags=(-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -fno-pie)
    cc+=("${flags[@]}" -no-pie)
    cpp+=("${flags[@]}" -no-pie)
fi
"${cc[@]}" -c host/gpu_validate.c -o "$b/gpu_validate.o"
"${cc[@]}" -c host/gpu_server.c -o "$b/gpu_server.o"
"${cc[@]}" tests/gpu/validate_test.c "$b/gpu_validate.o" -o "$b/validate"
"${cc[@]}" tests/gpu/server_test.c "$b/gpu_server.o" -o "$b/server"
"${cc[@]}" tests/gpu/damage_test.c -o "$b/damage"
"${cc[@]}" -ffunction-sections -fdata-sections tests/gpu/virtio_test.c devices/virtio.c devices/fb_display.c -Wl,--gc-sections -o "$b/virtio"
for file in guest demo reference; do
    "${cpp[@]}" "tests/gpu/$file"_test.cpp "$b/gpu_validate.o" -o "$b/$file"
done
"${cpp[@]}" tests/gpu/e2e.cpp "$b/gpu_server.o" "$b/gpu_validate.o" -o "$b/e2e"
for file in validate server damage virtio guest demo reference e2e; do
    echo "== $file"
    timeout 40 "$b/$file"
done
