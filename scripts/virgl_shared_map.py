# SPDX-License-Identifier: GPL-2.0-or-later
"""Use the D3D backend's single mapping per shared file in virglrenderer."""
from pathlib import Path
import sys

HEADER = '''
/* Windows iOS modification: every context lives in one process. Map a shared
 * file once for all of them, through the table in the D3D backend. */
void *virgl_shared_map(int fd, size_t size);
void virgl_shared_unmap(void *base, size_t size);
'''

BODY = '''
/* Windows iOS modification, see virgl_util.h. */
#include <dlfcn.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/mman.h>

static void *(*backend_map)(int, uint64_t, size_t);
static void (*backend_unmap)(void *, size_t);
static pthread_once_t backend_once = PTHREAD_ONCE_INIT;

static void
find_backend_map(void)
{
   const char *path = getenv("NPT_D3D11_LIBRARY_PATH");
   void *lib = path ? dlopen(path, RTLD_NOW | RTLD_LOCAL | RTLD_NOLOAD) : NULL;
   void *map = lib ? dlsym(lib, "dxmt_shared_map") : NULL;
   void *unmap = lib ? dlsym(lib, "dxmt_shared_unmap") : NULL;
   if (map && unmap) {
      backend_map = (void *(*)(int, uint64_t, size_t))map;
      backend_unmap = (void (*)(void *, size_t))unmap;
   } else {
      fprintf(stderr, "virgl: shared surfaces are mapped separately\\n");
   }
}

void *
virgl_shared_map(int fd, size_t size)
{
   pthread_once(&backend_once, find_backend_map);
   return backend_map ? backend_map(fd, 0, size)
                      : mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
}

void
virgl_shared_unmap(void *base, size_t size)
{
   pthread_once(&backend_once, find_backend_map);
   if (backend_unmap)
      backend_unmap(base, size);
   else
      munmap(base, size);
}
'''


def edit(path, pairs):
    text = path.read_text(encoding='utf8')
    for old, new, count in pairs:
        if text.count(old) != count:
            raise ValueError(f'unexpected source for {path.name} / {old[:60]}')
        text = text.replace(old, new)
    path.write_text(text, encoding='utf8')


def patch(root):
    src = root/'src'
    edit(src/'virgl_util.h', [('#include "virglrenderer.h"\n', '#include "virglrenderer.h"\n' + HEADER, 1)])
    unit = src/'virgl_util.c'
    unit.write_text(unit.read_text(encoding='utf8') + BODY, encoding='utf8')
    edit(src/'neptune/npt_context.c', [
        ('#include "util/anon_file.h"\n', '#include "util/anon_file.h"\n#include "virgl_util.h"\n', 1),
        ('munmap(res->u.data, res->size);', 'virgl_shared_unmap(res->u.data, res->size);', 1),
        ('void *data = mmap(NULL, blob_size, PROT_WRITE | PROT_READ, MAP_SHARED, fd, 0);',
         'void *data = virgl_shared_map(fd, blob_size);', 1),
        ('munmap(data, blob_size);', 'virgl_shared_unmap(data, blob_size);', 2),
        ('res->u.data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);',
         'res->u.data = virgl_shared_map(fd, size);', 1),
        ('         munmap(res->u.data, size);', '         virgl_shared_unmap(res->u.data, size);', 1),
    ])
    edit(src/'virglrenderer.c', [
        ('map = mmap(NULL, res->map_size, PROT_WRITE | PROT_READ, MAP_SHARED, fd, 0);',
         'map = virgl_shared_map(fd, res->map_size);', 1),
        ('         ret = munmap(res->mapped, res->map_size);',
         '         virgl_shared_unmap(res->mapped, res->map_size);', 1),
    ])
    edit(src/'vrend/vrend_metal.m', [
        ('#include "vrend_metal.h"\n', '#include "vrend_metal.h"\n#include "virgl_util.h"\n', 1),
        ('void *shm_ptr = mmap(NULL, map_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);',
         'void *shm_ptr = virgl_shared_map(fd, map_size);', 1),
        ('                                  munmap(ptr, length);',
         '                                  virgl_shared_unmap(ptr, length);', 1),
        ('      munmap(shm_ptr, map_size);', '      virgl_shared_unmap(shm_ptr, map_size);', 1),
    ])


if __name__ == '__main__':
    patch(Path(sys.argv[1]))
