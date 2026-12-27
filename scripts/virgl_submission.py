# SPDX-License-Identifier: GPL-2.0-or-later
"""Tell the D3D backend how far each command ring has got, keep the renderer's
threads above the guest's CPUs, and name the commands that take long."""
from pathlib import Path
import sys

RING = '''
/* Windows iOS modification: the D3D backend orders the devices of different
 * programs (dxmt_shared_order.hpp) and needs to see how far a ring has got.
 * What it holds can outlive the ring. */
struct npt_submission {
   pthread_mutex_t lock;
   struct npt_ring *ring; /* NULL once it is gone */
   atomic_uint refs;
};

struct npt_submission_ops {
   void *(*current)(void);
   uint32_t (*submitted)(void *ring);
   uint32_t (*executed)(void *ring);
   int (*running)(void *ring);
   void (*release)(void *ring);
};

static struct npt_submission *
npt_submission_create(struct npt_ring *ring)
{
   struct npt_submission *s = calloc(1, sizeof(*s));
   if (s) {
      pthread_mutex_init(&s->lock, NULL);
      s->ring = ring;
      atomic_init(&s->refs, 1);
   }
   return s;
}

static void
npt_submission_release(void *opaque)
{
   struct npt_submission *s = opaque;
   if (s && atomic_fetch_sub(&s->refs, 1) == 1) {
      pthread_mutex_destroy(&s->lock);
      free(s);
   }
}

static void
npt_submission_detach(struct npt_ring *ring)
{
   struct npt_submission *s = ring->submission;
   if (!s)
      return;
   pthread_mutex_lock(&s->lock);
   s->ring = NULL;
   pthread_mutex_unlock(&s->lock);
   npt_submission_release(s);
}

static void *
npt_submission_current(void)
{
   struct npt_ring *ring = npt_ring_thread_current;
   if (!ring || !ring->submission)
      return NULL;
   atomic_fetch_add(&ring->submission->refs, 1);
   return ring->submission;
}

static uint32_t
npt_submission_submitted(void *opaque)
{
   struct npt_submission *s = opaque;
   pthread_mutex_lock(&s->lock);
   const uint32_t at = s->ring ? atomic_load_explicit(s->ring->control.tail, memory_order_acquire) : 0;
   pthread_mutex_unlock(&s->lock);
   return at;
}

static uint32_t
npt_submission_executed(void *opaque)
{
   struct npt_submission *s = opaque;
   pthread_mutex_lock(&s->lock);
   const uint32_t at = s->ring ? atomic_load_explicit(s->ring->control.head, memory_order_acquire) : 0;
   pthread_mutex_unlock(&s->lock);
   return at;
}

static int
npt_submission_running(void *opaque)
{
   struct npt_submission *s = opaque;
   pthread_mutex_lock(&s->lock);
   const int running = s->ring && s->ring->started && !s->ring->context->cs_fatal_error;
   pthread_mutex_unlock(&s->lock);
   return running;
}

void
npt_submission_register(void *set)
{
   static const struct npt_submission_ops ops = {
      .current = npt_submission_current,
      .submitted = npt_submission_submitted,
      .executed = npt_submission_executed,
      .running = npt_submission_running,
      .release = npt_submission_release,
   };
   if (set)
      ((void (*)(const struct npt_submission_ops *))set)(&ops);
   else
      fprintf(stderr, "virgl: the D3D backend cannot order shared surfaces\\n");
}

/* A command that holds its program up. The guest sees these as a slow driver,
 * so say which they are, but not forever. */
#define NPT_SLOW_COMMAND_NS (20ull * 1000 * 1000)
static void
npt_ring_note_slow(const struct npt_ring *ring, uint32_t type, uint64_t ns)
{
   static atomic_uint lines;
   if (ns < NPT_SLOW_COMMAND_NS || atomic_fetch_add_explicit(&lines, 1, memory_order_relaxed) >= 1500)
      return;
   fprintf(stderr, "virgl: context %u command %u took %u ms\\n", ring->context->ctx_id, type,
           (unsigned)(ns / 1000000));
}
'''

THREAD = '''
#ifdef __APPLE__
    /* Windows iOS modification: all of these serve a program that waits. At
     * the default class they ran below every guest CPU. */
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
'''


def edit(path, pairs):
    text = path.read_text(encoding='utf8')
    for old, new, *count in pairs:
        if text.count(old) != (count[0] if count else 1):
            raise ValueError(f'unexpected source for {path.name} / {old[:60]}')
        text = text.replace(old, new)
    path.write_text(text, encoding='utf8')


def patch(root):
    src = root/'src'
    edit(src/'neptune/npt_ring.h', [
        ('struct npt_ring {\n   uint64_t id;\n',
         'struct npt_submission;\n/* set: the backend\'s dxmt_set_submission_source, or NULL. */\n'
         'void\nnpt_submission_register(void *set);\n\n'
         'struct npt_ring {\n   uint64_t id;\n   struct npt_submission *submission;\n'),
    ])
    edit(src/'neptune/npt_ring.c', [
        ('static inline void *\nget_resource_pointer(', RING.lstrip('\n') + '\nstatic inline void *\nget_resource_pointer('),
        ('   /* Safe to call unconditionally; no-op when profiling is disabled. */\n',
         '   ring->submission = npt_submission_create(ring);\n\n'
         '   /* Safe to call unconditionally; no-op when profiling is disabled. */\n'),
        ('   assert(!ring->started);\n   npt_profile_unregister_ring(ring);\n',
         '   assert(!ring->started);\n   npt_submission_detach(ring);\n   npt_profile_unregister_ring(ring);\n'),
        ('''      uint64_t t0 = 0;
      if (prof_enabled) {
         struct npt_command_header peek;
         npt_cs_decoder_peek(dec, sizeof(peek), &peek, sizeof(peek));
         cmd_type = peek.cmd_type;
         t0 = npt_profile_now_ns();
      }
''', '''      uint64_t t0 = 0;
      {
         struct npt_command_header peek;
         npt_cs_decoder_peek(dec, sizeof(peek), &peek, sizeof(peek));
         cmd_type = peek.cmd_type;
         t0 = npt_ring_now();
      }
'''),
        ('''      if (prof_enabled) {
         const uint64_t dispatch_ns = npt_profile_now_ns() - t0;
''', '''      npt_ring_note_slow(ring, cmd_type, npt_ring_now() - t0);
      if (prof_enabled) {
         const uint64_t dispatch_ns = npt_ring_now() - t0;
'''),
        # The efficiency cores suit a Mac whose guest records on many threads.
        # Here they would only put a program's drawing behind its own CPUs.
        ('   ring->qos_utility =\n      atomic_load_explicit(&ctx->multi_ring, memory_order_acquire);\n',
         '   ring->qos_utility = false;\n'),
        ('''      if (unlikely(!ring->qos_utility) &&
          atomic_load_explicit(&ctx->multi_ring, memory_order_acquire)) {
         pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
         ring->qos_utility = true;
      }
''', '''      /* Windows iOS modification: no ring moves to the efficiency cores. */
'''),
    ])
    edit(src/'neptune/npt_library.c', [
        ('#include "npt_library.h"\n', '#include "npt_library.h"\n#include "npt_ring.h"\n'),
        ('''         /* Optional. */
         lib->pfn_D3D11On12CreateDevice =
''', '''         npt_submission_register(npt_library_embedder_sym_optional(
            lib->d3d11_module, "dxmt_", "set_submission_source"));
         /* Optional. */
         lib->pfn_D3D11On12CreateDevice =
'''),
    ])
    edit(src/'mesa/compat/c11/threads_posix.h', [
        ('#include <pthread.h>\n', '#include <pthread.h>\n#ifdef __APPLE__\n#include <pthread/qos.h>\n#endif\n'),
        ('    struct impl_thrd_param pack = *((struct impl_thrd_param *)p);\n    free(p);\n',
         '    struct impl_thrd_param pack = *((struct impl_thrd_param *)p);\n    free(p);\n' + THREAD.lstrip('\n')),
    ])


if __name__ == '__main__':
    patch(Path(sys.argv[1]))
