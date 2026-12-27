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
thread=(tests/wddm/device_thread.c devices/gpu3d_*.c devices/{virtio_gpu,virtio,pcie,fb_display}.c)
"${cc[@]}" "${thread[@]}" -o "$b/device_thread"
"${cc[@]/-fsanitize=address,undefined/-fsanitize=thread}" "${thread[@]}" -o "$b/device_thread_races"
"${cc[@]}" -x c tests/wddm/presentation.c ios/Sources/Native/GpuStats.m -o "$b/presentation"
cxx=(clang++ -std=c++20 -g -O1 -pthread)
if [[ ${SANITIZE:-0} == 1 ]]; then cxx+=(-fsanitize=address,undefined -fno-sanitize-recover=all); fi
"${cxx[@]}" tests/wddm/shared_map.cpp -o "$b/shared_map"
"${cxx[@]/-fsanitize=address,undefined/-fsanitize=thread}" tests/wddm/shared_map.cpp -o "$b/shared_map_threads"
"${cc[@]}" tests/wddm/frame_queue.c -o "$b/frame_queue"
"${cc[@]}" tests/wddm/frame_path.c -lm -o "$b/frame_path"
"${cxx[@]}" tests/wddm/shared_order.cpp -o "$b/shared_order"
"${cxx[@]/-fsanitize=address,undefined/-fsanitize=thread}" tests/wddm/shared_order.cpp -o "$b/shared_order_threads"
# The older host disk code assumes Darwin's F_BARRIERFSYNC is present.
sed 's/fcntl(d->fd, F_BARRIERFSYNC)/fsync(d->fd)/' host/disk.c > "$b/disk.c"
disk=(tests/wddm/disk_queues.c devices/nvme.c devices/pcie.c "$b/disk.c")
"${cc[@]}" "${disk[@]}" -o "$b/disk_queues"
"${cc[@]/-fsanitize=address,undefined/-fsanitize=thread}" "${disk[@]}" -o "$b/disk_queues_threads"
for suite in protocol pci aperture resources fences device device_thread device_thread_races presentation frame_queue frame_path shared_map shared_map_threads shared_order shared_order_threads disk_queues disk_queues_threads; do
    echo "== $suite"
    # The thread sanitizer needs a fixed address layout.
    timeout 60 setarch "$(uname -m)" -R "$b/$suite"
done
