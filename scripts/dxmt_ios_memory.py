# SPDX-License-Identifier: GPL-2.0-or-later
"""Adapt DXMT per-device heaps to concurrent WDDM clients on iPhone."""
from pathlib import Path
import sys


def edit(path, pairs):
    data=path.read_text(encoding='utf8')
    for old,new in pairs:
        if data.count(old)!=1:
            raise ValueError(f"unexpected source for {path.name} / {old[:60]}")
        data=data.replace(old,new)
    path.write_text(data,encoding='utf8')


def patch(src):
    # Every Windows D3D device owns its own set of staging, conversion and
    # initialization rings. Avoid reserving three 32 MiB buffers per device
    # on first use. The upstream ring still grows to fit large uploads.
    dxmt=src/'src/dxmt'
    edit(dxmt/'dxmt_resource_initializer.hpp',[
        ('kResourceInitializerGpuUploadHeapSize = 0x2000000; // 32MB',
         'kResourceInitializerGpuUploadHeapSize = 0x200000; // 2 MiB per active ring')
    ])
    edit(dxmt/'dxmt_context.hpp',[
        ('kCommandChunkGPUHeapSize = 0x400000;', 'kCommandChunkGPUHeapSize = 0x80000;'),
        ('kCommandChunkCPUHeapSize = 0x400000;', 'kCommandChunkCPUHeapSize = 0x100000;')
    ])
    edit(dxmt/'dxmt_ring_bump_allocator.hpp',[
        ('kStagingBlockSize = 0x2000000; // 32MB','kStagingBlockSize = 0x400000; // 4 MiB'),
        ('kStagingBlockLifetime = 300;', 'kStagingBlockLifetime = 30;'),
        # Let Metal own the memory. In particular a no-copy MTLBuffer
        # requires page-aligned storage and length, which malloc does not
        # promise. Never free Metal-owned contents in the Block destructor.
        ('''    ~Block() {
      if (mapped_address) {
        free(mapped_address);
        mapped_address = nullptr;
      }
    };''','''    ~Block() = default;'''),
        ('''    block.mapped_address = placed_buffer_ ? malloc(block_size) : nullptr;
    WMTBufferInfo info;
    info.options = buffer_info_;
    info.memory.set(block.mapped_address);
    info.length = block_size;
    block.buffer = device_.newBuffer(info);
    block.gpu_address = info.gpu_address;''',
         '''    WMTBufferInfo info{};
    info.options = static_cast<WMTResourceOptions>(buffer_info_ & WMTResourceCPUCacheModeWriteCombined);
    info.memory.set(nullptr);
    info.length = block_size;
    block.buffer = device_.newBuffer(info);
    block.mapped_address = placed_buffer_ ? info.memory.get_accessible_or_null() : nullptr;
    block.gpu_address = info.gpu_address;'''),
    ])
    # Keep options for valid private buffers. Retry CPU-visible allocation
    # failures using a plain shared allocation. Do not detach external memory.
    edit(src/'src/winemetal/unix/winemetal_unix.c',[
        ('    info->memory.ptr = [buffer storageMode] == MTLStorageModePrivate ? NULL : [buffer contents];',
         '''    if ((to_metal_resource_options(info->options) & MTLResourceStorageModeMask) == MTLResourceStorageModeShared &&
        (!buffer || ![buffer contents])) {
      [buffer release];
      buffer = [device newBufferWithLength:info->length options:MTLResourceStorageModeShared];
    }
    info->memory.ptr = [buffer storageMode] == MTLStorageModePrivate ? NULL : [buffer contents];'''),
        ('  memcpy((void *)((char *)[(id<MTLBuffer>)params->buffer contents] + params->offset), params->data.ptr, params->length);',
         '''  if (!params->length) return STATUS_SUCCESS;
  id<MTLBuffer> target = (id<MTLBuffer>)params->buffer;
  if (!target || !params->data.ptr || [target storageMode] == MTLStorageModePrivate ||
      params->offset > [target length] || params->length > [target length] - params->offset)
    return STATUS_UNSUCCESSFUL;
  void *base = [target contents];
  if (!base) return STATUS_UNSUCCESSFUL;
  memcpy((char *)base + params->offset, params->data.ptr, params->length);''')
    ])
    # Do not encode texture blits against an invalid staging allocation.
    edit(src/'src/d3d11/d3d11_context_impl.cpp',[
        (s, s+'\n      if (staging_buffer == nullptr) { ERR("Texture staging allocation failed"); return; }')
        for s in ['auto [staging_buffer, offset] = AllocateStagingBuffer(bytes_per_image * cmd.DstSize.depth, 16);',
                  'auto [staging_buffer, offset] = AllocateStagingBuffer(bytes_per_depth_slice * cmd.DstSize.depth, 16);']
    ])


if __name__=='__main__':
    patch(Path(sys.argv[1]))
