# SPDX-License-Identifier: GPL-2.0-or-later
"""Map each shared surface once for all Windows clients in the app."""
from pathlib import Path
import sys

DECLARE = '''
extern "C" void *dxmt_shared_map(int fd, uint64_t offset, size_t size);
extern "C" void dxmt_shared_unmap(void *base, size_t size);
'''


def edit(path, pairs):
    text = path.read_text(encoding='utf8')
    for old, new in pairs:
        if text.count(old) != 1:
            raise ValueError(f'unexpected source for {path.name} / {old[:60]}')
        text = text.replace(old, new)
    path.write_text(text, encoding='utf8')


def patch(root):
    src = root/'src'
    edit(src/'d3d11/d3d11_texture_shared_native.cpp', [
        ('#include <directx-native/dxn_shm.h>\n', '#include <directx-native/dxn_shm.h>\n' + DECLARE),
        ('void *mapped = mmap(nullptr, mapped_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)map_floor);',
         'void *mapped = dxmt_shared_map(fd, map_floor, mapped_size);'),
        ('    munmap(mapped, mapped_size);', '    dxmt_shared_unmap(mapped, mapped_size);'),
    ])
    edit(src/'dxmt/dxmt_buffer.cpp', [
        ('#include <unistd.h>\n#endif\n', '#include <unistd.h>\n' + DECLARE + '#endif\n'),
        ('    munmap(mapping, length);', '    dxmt_shared_unmap(mapping, length);'),
        ('void *mapping = mmap(nullptr, backing_length, PROT_READ | PROT_WRITE, MAP_SHARED, owned_fd, 0);',
         'void *mapping = dxmt_shared_map(owned_fd, 0, backing_length);'),
        ('    munmap(mapping, backing_length);', '    dxmt_shared_unmap(mapping, backing_length);'),
    ])
    edit(src/'winemetal/unix/winemetal_unix.c', [
        ('/* Native-only (see winemetal.h): buffer over an existing page-aligned',
         'extern void dxmt_shared_unmap(void *base, size_t size);\n\n'
         '/* Native-only (see winemetal.h): buffer over an existing page-aligned'),
        ('munmap(ptr, len);', 'dxmt_shared_unmap(ptr, len);'),
    ])
    unit = src/'dxmt-native/dxmt_native.cpp'
    unit.write_text(unit.read_text(encoding='utf8') + '\n' +
                    Path(__file__).with_suffix('.inc').read_text(encoding='utf8'), encoding='utf8')
    exports = src/'dxmt-native/dxmt_native.exports'
    text = exports.read_text(encoding='utf8').rstrip('\n')
    exports.write_text(text + ''.join(f'\n_dxmt_shared_{x}' for x in ('map', 'unmap', 'stats')) + '\n', encoding='utf8')


if __name__ == '__main__':
    patch(Path(sys.argv[1]))
