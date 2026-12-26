/* SPDX-License-Identifier: MIT
 * All rings of a Neptune context share a waiter. A long-running GPU
 * operation only delays its own timeline. Only this worker removes items.
 * The producer owns a sync until it appends under the queue mutex. */
static int
npt_queue_thread(void *arg)
{
   struct npt_queue *q = arg;
   struct pollfd events[NPT_MAX_TIMELINES + 1];
   struct npt_queue_sync *heads[NPT_MAX_TIMELINES + 1];
   char thread_name[16];
   snprintf(thread_name, sizeof(thread_name), "npt-poll-%u", q->context->ctx_id);
   u_thread_setname(thread_name);
#if defined(__APPLE__)
   pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif

   mtx_lock(&q->sync_thread.mutex);
   while (!q->sync_thread.join) {
      /* Wait on a condition variable when no work is outstanding. A pipe
       * interrupts poll when a new timeline enters the active set. */
      if (list_is_empty(&q->sync_thread.syncs)) {
         cnd_wait(&q->sync_thread.cond, &q->sync_thread.mutex);
         continue;
      }
      uint64_t seen = 0;
      unsigned count = 1;
      int timeout = 1000;
      uint64_t now = npt_profile_now_ns();
      events[0] = (struct pollfd){ .fd=q->notify[0], .events=POLLIN };
      list_for_each_entry (struct npt_queue_sync, s, &q->sync_thread.syncs, head) {
         uint64_t bit = UINT64_C(1) << s->ring_idx;
         if (seen & bit) continue;
         seen |= bit;
         heads[count] = s;
         events[count++] = (struct pollfd){ .fd=s->sync_fd, .events=POLLIN };
         if (now >= s->deadline_ns || (s->sync_fd < 0 && !s->check_fence)) timeout = 0;
         else {
            uint64_t left = (s->deadline_ns - now + 999999) / 1000000;
            if (left < (uint64_t)timeout) timeout = (int)left;
         }
         if (s->check_fence) {
            if (npt_d3d12_gate_reached(s->check_fence,s->check_value)) timeout = 0;
            else if (timeout > 2) timeout = 2;
         }
      }
      q->waiting = true;
      mtx_unlock(&q->sync_thread.mutex);
      int rc = poll(events, count, timeout);
      int why = errno;
      if (rc > 0 && events[0].revents) npt_queue_drain_wakeups(q->notify[0]);
      if (rc < 0 && why != EINTR) {
         struct timespec pause = {0, 1000000};
         nanosleep(&pause, NULL);
      }
      mtx_lock(&q->sync_thread.mutex);
      q->waiting = false;
      if (q->sync_thread.join) break;
      if (rc < 0 && why == EINTR) continue;
      now = npt_profile_now_ns();
      for (unsigned i=1; i<count; ++i) {
         struct npt_queue_sync *s = heads[i];
         bool fire = rc > 0 && events[i].revents;
         if (fire) npt_queue_drain_wakeups(s->sync_fd);
         bool ready = s->check_fence ? npt_d3d12_gate_reached(s->check_fence,s->check_value)
                                     : (s->sync_fd < 0 || fire);
         if (!ready && now < s->deadline_ns) continue;
         if (!ready) npt_log("timeline %u exceeded device-lost deadline",s->ring_idx);
         list_del(&s->head);
         mtx_unlock(&q->sync_thread.mutex);
         npt_queue_sync_retire(q,s);
         mtx_lock(&q->sync_thread.mutex);
      }
   }
   mtx_unlock(&q->sync_thread.mutex);
   return 0;
}
