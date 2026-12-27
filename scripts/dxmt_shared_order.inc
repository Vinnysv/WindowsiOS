/* Windows iOS modification: order shared surfaces between D3D devices.
 *
 * Every Windows process draws through its own D3D device here, and each device
 * has its own Metal queue, encoder thread and command ring. Nothing related
 * them. The desktop compositor could sample a window surface before the
 * program's drawing had run, and nothing made it look again until something
 * else changed there: a clock, an icon or a menu stayed blank until the pointer
 * went over it.
 *
 * A device now takes a surface as every command issued before its own commit
 * left it. At a commit it notes how far each other device has got. When the
 * commands are encoded, and only for the surfaces they touch, it lets those
 * devices catch up to that point and has the GPU wait for what they wrote. All
 * waits on the CPU are bounded. */
#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <time.h>
#include <unordered_map>
#include <utility>
#include <vector>

/* How far a device's command ring has been read, from the code that reads it.
 * Positions are 32 bit counters that wrap. */
extern "C" struct dxmt_submission_source {
  void *(*current)(void);               /* the calling thread's ring, retained, or null */
  uint32_t (*submitted)(void *ring);    /* end of what the program has written */
  uint32_t (*executed)(void *ring);     /* end of what has run */
  int (*running)(void *ring);
  void (*release)(void *ring);
};

namespace dxmt {

enum SharedOrderCount {
  kOrderRingWaits,     /* waited for another device's ring */
  kOrderEncodeWaits,   /* waited for another device's encoder thread */
  kOrderWaitMicros,
  kOrderTimeouts,      /* gave up, the surface may be stale */
  kOrderCircles,       /* did not wait for a device that was waiting for this one */
  kOrderGpuWaits,
  kOrderUseful,        /* a wait that brought new drawing */
  kOrderLate,          /* drawing issued before a reader's commit that the reader missed */
  kOrderLongestMicros,
  kOrderCounts
};

class QueueProgress {
public:
  explicit QueueProgress(WMT::Reference<WMT::SharedEvent> event) : event(std::move(event)) {}
  ~QueueProgress() {
    if (source)
      ops->release(source);
  }
  QueueProgress(const QueueProgress &) = delete;

  bool behind(uint32_t position) const {
    return source && ops->running(source) && (int32_t)(ops->executed(source) - position) < 0;
  }

  WMT::Reference<WMT::SharedEvent> event;
  const dxmt_submission_source *ops = nullptr;
  void *source = nullptr;
  std::atomic<uint64_t> committed{0}, encoded{0}; /* chunks */
  std::atomic<uint32_t> surfaces{0};              /* shared textures it holds */
  /* Waits for it that ran out in a row, and what the last one was for: once
   * the device gets there, it is worth waiting for again. */
  std::atomic<uint32_t> strikes{0}, struck_position{0};
  std::atomic<uint64_t> struck_chunk{0};
  std::atomic<bool> gone{false};

  /* Both guarded by SharedOrder::mutex: its chunks that are not encoded yet,
   * with where in its ring each was committed, and the device its encoder
   * thread is waiting for. */
  std::deque<std::pair<uint64_t, uint32_t>> pending;
  const QueueProgress *waiting_for = nullptr;
};

using QueueRef = std::shared_ptr<QueueProgress>;

/* Where the other devices were when a chunk was committed. */
struct QueueMark {
  QueueRef queue;
  uint64_t committed;
  uint32_t submitted;
};

struct SharedChunkOrder {
  std::vector<QueueMark> marks;
  uint32_t position = 0; /* of this device's own ring at the commit */
  void clear() { marks.clear(); }
};

class SharedSurface {
public:
  struct Use {
    QueueRef queue;
    uint64_t wrote = 0, read = 0; /* event values of the last chunks that did */
    uint32_t textures = 0;
    bool creator = false, writer = false;
    bool sampled = false;         /* another device read it, taking this ring up to `sampled_at` */
    uint32_t sampled_at = 0;
    uint32_t idle = 0;            /* waits in a row that brought nothing */
  };
  Use *find(const QueueProgress *queue) {
    for (auto &use : uses)
      if (use.queue.get() == queue)
        return &use;
    return nullptr;
  }
  std::vector<Use> uses; /* guarded by SharedOrder::mutex */
};

struct SharedTouch {
  std::shared_ptr<SharedSurface> surface;
  bool read, write;
};

class SharedOrder {
public:
  static SharedOrder &get() {
    static SharedOrder *order = new SharedOrder(); /* threads can outlive static destructors */
    return *order;
  }

  void open(const QueueRef &queue) {
    if (auto *ops = source_ops.load(std::memory_order_acquire)) {
      queue->ops = ops;
      queue->source = ops->current();
    }
    std::lock_guard<std::mutex> lock(mutex);
    queues.push_back(queue);
  }

  /* No chunk of it will be encoded from here on. */
  void close(const QueueRef &queue) {
    queue->gone.store(true);
    std::lock_guard<std::mutex> lock(mutex);
    queues.erase(std::remove(queues.begin(), queues.end(), queue), queues.end());
  }

  std::shared_ptr<SharedSurface> attach(const QueueRef &queue, const void *base, bool creator) {
    std::lock_guard<std::mutex> lock(mutex);
    auto &slot = surfaces[(uintptr_t)base];
    auto surface = slot.lock();
    if (!surface)
      slot = surface = std::make_shared<SharedSurface>();
    auto *use = surface->find(queue.get());
    if (!use) {
      surface->uses.push_back({});
      use = &surface->uses.back();
      use->queue = queue;
    }
    use->textures++;
    use->creator |= creator;
    queue->surfaces++;
    return surface;
  }

  void detach(const QueueRef &queue, const void *base, std::shared_ptr<SharedSurface> &surface) {
    std::lock_guard<std::mutex> lock(mutex);
    if (auto *use = surface->find(queue.get()))
      use->textures--;
    queue->surfaces--;
    prune(*surface);
    surface.reset();
    auto at = surfaces.find((uintptr_t)base);
    if (at != surfaces.end() && at->second.expired())
      surfaces.erase(at);
  }

  /* On the thread that commits, before the chunk becomes visible to anyone. */
  void commit(const QueueRef &self, SharedChunkOrder &chunk, uint64_t id) {
    chunk.clear();
    if (self->surfaces.load(std::memory_order_relaxed)) {
      chunk.position = self->source ? self->ops->executed(self->source) : 0;
      std::lock_guard<std::mutex> lock(mutex);
      for (auto &queue : queues)
        if (queue != self && queue->surfaces.load(std::memory_order_relaxed))
          chunk.marks.push_back({queue, queue->committed.load(), queue->source ? queue->ops->submitted(queue->source) : 0});
      while (!self->pending.empty() && self->pending.front().first <= self->encoded.load())
        self->pending.pop_front();
      self->pending.push_back({id, chunk.position});
    }
    self->committed.store(id);
  }

  /* On the encoder thread, once the chunk's commands have named what they
   * touch and before anything is encoded into its command buffer. */
  void order(
      WMT::CommandBuffer cmdbuf, const QueueRef &self, SharedChunkOrder &chunk, std::vector<SharedTouch> &touches,
      uint64_t event_value
  ) {
    if (touches.empty()) {
      chunk.clear();
      return;
    }
    catchUp(self, chunk, touches);

    std::vector<std::pair<QueueRef, uint64_t>> waits;
    {
      std::lock_guard<std::mutex> lock(mutex);
      for (auto &touch : touches) {
        for (auto &use : touch.surface->uses) {
          if (use.queue == self)
            continue;
          const uint64_t value = touch.write ? std::max(use.wrote, use.read) : use.wrote;
          if (value) {
            auto at = std::find_if(waits.begin(), waits.end(), [&](auto &w) { return w.first == use.queue; });
            if (at == waits.end())
              waits.push_back({use.queue, value});
            else
              at->second = std::max(at->second, value);
          }
          if (touch.read) {
            for (auto &mark : chunk.marks) {
              if (mark.queue != use.queue || !use.queue->source || use.queue->source == self->source)
                continue;
              use.sampled = true;
              use.sampled_at = mark.submitted;
            }
          }
        }
        auto *mine = touch.surface->find(self.get());
        if (!mine)
          continue;
        if (touch.read)
          mine->read = event_value;
        if (touch.write) {
          mine->wrote = event_value;
          mine->writer = true;
          if (mine->sampled && (int32_t)(mine->sampled_at - chunk.position) > 0) {
            count(kOrderLate);
            mine->idle = 0;
          }
          mine->sampled = false;
        }
        prune(*touch.surface);
      }
    }
    for (auto &[queue, value] : waits) {
      if (queue->event.signaledValue() >= value)
        continue;
      cmdbuf.encodeWaitForEvent(queue->event, value);
      count(kOrderGpuWaits);
    }
    touches.clear();
    chunk.clear();
  }

  void stats(uint64_t out[kOrderCounts]) {
    for (int i = 0; i < kOrderCounts; i++)
      out[i] = counts[i].load(std::memory_order_relaxed);
  }

  std::atomic<const dxmt_submission_source *> source_ops{nullptr};

private:
  /* A compositor that waits also holds the pointer up. A new surface is worth
   * more of that than a change to one that is on the screen already. */
  static constexpr uint64_t kFirstWait = 250'000'000, kLongWait = 100'000'000, kShortWait = 1'000'000;
  static constexpr uint32_t kIdleWaits = 8;

  struct Target {
    QueueMark *mark;
    bool brief;
    bool first;
    bool waited;
    std::vector<std::pair<SharedSurface *, uint64_t>> before;
  };

  void count(SharedOrderCount what, uint64_t n = 1) { counts[what].fetch_add(n, std::memory_order_relaxed); }

  static uint64_t now() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1'000'000'000 + (uint64_t)ts.tv_nsec;
  }

  static void prune(SharedSurface &surface) {
    auto &uses = surface.uses;
    uses.erase(std::remove_if(uses.begin(), uses.end(), [](auto &use) {
      return !use.textures && use.queue->event.signaledValue() >= std::max(use.wrote, use.read);
    }), uses.end());
  }

  template <typename Behind>
  bool poll(uint64_t deadline, Behind &&behind) {
    for (unsigned spins = 0; behind(); spins++) {
      if (now() >= deadline)
        return false;
      const struct timespec pause = {0, spins < 16 ? 10'000 : 50'000};
      nanosleep(&pause, nullptr);
    }
    return true;
  }

  /* Two programs can sample each other. An encoder thread that would close a
   * circle of waits goes on instead. */
  bool enter(QueueProgress &self, const QueueProgress &queue) {
    std::lock_guard<std::mutex> lock(mutex);
    for (auto *at = &queue; at; at = at->waiting_for)
      if (at == &self)
        return false;
    self.waiting_for = &queue;
    return true;
  }

  /* Only a device that can have drawn into a surface being read is worth
   * waiting for: those known to, or, before anyone has, whoever holds the
   * other end of it. */
  void catchUp(const QueueRef &self, SharedChunkOrder &chunk, std::vector<SharedTouch> &touches) {
    std::vector<Target> targets;
    if (chunk.marks.empty())
      return;
    {
      std::lock_guard<std::mutex> lock(mutex);
      for (auto &touch : touches) {
        if (!touch.read)
          continue;
        auto &uses = touch.surface->uses;
        const bool drawn = std::any_of(uses.begin(), uses.end(), [](auto &use) { return use.writer; });
        auto *mine = touch.surface->find(self.get());
        for (auto &use : uses) {
          if (use.queue == self || !(use.writer || (!drawn && !touch.write && (use.creator || (mine && mine->creator)))))
            continue;
          auto mark = std::find_if(chunk.marks.begin(), chunk.marks.end(), [&](auto &m) { return m.queue == use.queue; });
          if (mark == chunk.marks.end())
            continue;
          auto at = std::find_if(targets.begin(), targets.end(), [&](auto &t) { return t.mark == &*mark; });
          if (at == targets.end()) {
            targets.push_back({&*mark, true, false, false, {}});
            at = targets.end() - 1;
          }
          at->brief &= use.idle >= kIdleWaits;
          at->first |= !drawn;
          at->before.push_back({touch.surface.get(), use.wrote});
        }
      }
    }

    const uint64_t start = now();
    uint64_t waited = 0;
    for (auto &target : targets) {
      auto &queue = *target.mark->queue;
      const uint64_t from = now();
      if (queue.strikes.load() && !queue.behind(queue.struck_position.load()) && queue.encoded.load() >= queue.struck_chunk.load())
        queue.strikes.store(0);
      const uint64_t most = target.brief ? kShortWait : target.first ? kFirstWait : kLongWait;
      const uint64_t limit = std::max(kShortWait, most >> std::min(queue.strikes.load(), 6u));
      const uint64_t deadline = std::min(from + limit, start + kFirstWait);
      bool reached = true;
      uint64_t need = target.mark->committed;
      if (queue.source && queue.source != self->source) {
        if (queue.behind(target.mark->submitted)) {
          target.waited = true;
          count(kOrderRingWaits);
          reached = poll(deadline, [&] { return !queue.gone && queue.behind(target.mark->submitted); });
        }
        if (reached) { /* what it has committed on the way there */
          std::lock_guard<std::mutex> lock(mutex);
          for (auto &[id, position] : queue.pending)
            if ((int32_t)(position - target.mark->submitted) < 0)
              need = std::max(need, id);
        }
      }
      if (reached && !queue.gone && queue.encoded.load() < need) {
        if (!enter(*self, queue)) {
          count(kOrderCircles);
          continue;
        }
        target.waited = true;
        count(kOrderEncodeWaits);
        reached = poll(deadline, [&] { return !queue.gone && queue.encoded.load() < need; });
        std::lock_guard<std::mutex> lock(mutex);
        self->waiting_for = nullptr;
      }
      if (!target.waited)
        continue;
      waited += now() - from;
      if (reached) {
        queue.strikes.store(0);
      } else {
        count(kOrderTimeouts);
        if (!target.brief) {
          queue.struck_position.store(target.mark->submitted);
          queue.struck_chunk.store(need);
          queue.strikes++;
        }
      }
    }
    if (!waited)
      return;
    count(kOrderWaitMicros, waited / 1000);
    uint64_t longest = counts[kOrderLongestMicros].load();
    while (waited / 1000 > longest && !counts[kOrderLongestMicros].compare_exchange_weak(longest, waited / 1000)) {
    }

    std::lock_guard<std::mutex> lock(mutex);
    for (auto &target : targets) {
      if (!target.waited)
        continue;
      for (auto &[surface, before] : target.before) {
        auto *use = surface->find(target.mark->queue.get());
        if (!use)
          continue;
        if (use->wrote != before) {
          count(kOrderUseful);
          use->idle = 0;
        } else {
          use->idle++;
        }
      }
    }
  }

  std::mutex mutex;
  std::vector<QueueRef> queues;
  std::unordered_map<uintptr_t, std::weak_ptr<SharedSurface>> surfaces;
  std::atomic<uint64_t> counts[kOrderCounts] = {};
};

/* A texture's share of a surface. */
class SharedHold {
public:
  SharedHold(QueueRef queue, const void *base, bool creator) :
      queue(std::move(queue)),
      base(base),
      surface(SharedOrder::get().attach(this->queue, base, creator)) {}
  ~SharedHold() { SharedOrder::get().detach(queue, base, surface); }
  SharedHold(const SharedHold &) = delete;

  const QueueRef queue;
  const void *const base;
  std::shared_ptr<SharedSurface> surface;
};

} // namespace dxmt
