#!/usr/bin/env bash
set -euo pipefail
b=build/wddm-tests
mkdir -p "$b"
cc=(clang -std=gnu11 -O2 -DHV_WDDM=1 -ffunction-sections -fdata-sections -Itests/arm64 -Icore -Ihost -Idevices -pthread -Wl,--gc-sections)
if [[ "$(uname -m)" == x86_64 ]]; then cc+=(-mcx16); fi
if [[ ${SANITIZE:-0} == 1 ]]; then cc+=(-fsanitize=address,undefined -fno-sanitize-recover=all -no-pie); fi
"${cc[@]}" tests/wddm/aperture.c devices/gpu3d_aperture.c -o "$b/aperture"
"${cc[@]}" tests/wddm/protocol.c devices/virtio.c devices/pcie.c devices/gpu3d_{aperture,caps,context,control}.c -o "$b/protocol"
"${cc[@]}" tests/wddm/pci.c devices/virtio.c devices/pcie.c -o "$b/pci"
"${cc[@]}" tests/wddm/fences.c devices/virtio.c devices/gpu3d_fences.c -o "$b/fences"
"${cc[@]}" tests/wddm/resources.c devices/gpu3d_{resources,blobs,transfer}.c -o "$b/resources"
"${cc[@]}" tests/wddm/device.c devices/gpu3d_*.c devices/{virtio_gpu,virtio,pcie,fb_display}.c -o "$b/device"
"${cc[@]}" -x c tests/wddm/presentation.c ios/Sources/Native/GpuStats.m -o "$b/presentation"
for suite in protocol pci aperture resources fences device presentation; do
    echo "== $suite"
    timeout 30 "$b/$suite"
done
