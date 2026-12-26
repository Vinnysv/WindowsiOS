# SPDX-License-Identifier: GPL-2.0-or-later
from pathlib import Path
import sys

def change(s, old, new, count=1):
    if s.count(old)!=count:
        raise ValueError(f'Unexpected upstream code: {old}')
    return s.replace(old,new)

def patch(root):
    c=root/'npt_context.c'
    t=change(c.read_text(), 'ctx->sync_queues[ring_idx]', 'ctx->sync_queues[NPT_EVENT_RING_BASE]',2)
    t=change(t, 'npt_queue_create(ctx, ring_idx);','npt_queue_create(ctx, NPT_EVENT_RING_BASE);')
    c.write_text(t)
    h=root/'npt_queue.h'
    h.write_text(change(h.read_text(),'struct npt_queue {','''struct npt_queue {
   int notify[2];
   bool waiting;'''))
    c=root/'npt_queue.c'
    t=c.read_text()
    start=t.index('static int\nnpt_wait_sync_fd(')
    end=t.index('static int\nnpt_queue_sync_thread_init(',start)
    t=t[:start]+Path(__file__).with_suffix('.c.inc').read_text()+'\n'+t[end:]
    t=change(t,'#include <poll.h>','#include <poll.h>\n#include <fcntl.h>')
    t=change(t, '   cnd_signal(&queue->sync_thread.cond);', '''   if (queue->waiting) {
      uint64_t token = 1;
      ssize_t n;
      do { n=write(queue->notify[1],&token,sizeof(token)); } while (n<0 && errno==EINTR);
      /* EAGAIN means that poll already has a wake pending. */
   } else {
      cnd_signal(&queue->sync_thread.cond);
   }''',2)
    t=change(t, '   ret = thrd_create(&queue->sync_thread.thread, npt_queue_thread, queue);', '''   ret = thrd_error;
   if (pipe(queue->notify)) goto fail_pipe;
   for (int i=0;i<2;i++) {
      int flags=fcntl(queue->notify[i],F_GETFL);
      if (flags<0 || fcntl(queue->notify[i],F_SETFL,flags|O_NONBLOCK)<0 ||
          fcntl(queue->notify[i],F_SETFD,FD_CLOEXEC)<0) goto fail_thrd_create;
   }
   ret = thrd_create(&queue->sync_thread.thread, npt_queue_thread, queue);''')
    t=change(t, 'fail_thrd_create:', '''fail_thrd_create:
   close(queue->notify[0]);
   close(queue->notify[1]);
fail_pipe:''')
    t=change(t, '   thrd_join(queue->sync_thread.thread, NULL);', '''   thrd_join(queue->sync_thread.thread, NULL);
   close(queue->notify[0]);
   close(queue->notify[1]);''')
    c.write_text(t)

if __name__=='__main__':
    patch(Path(sys.argv[1]))
