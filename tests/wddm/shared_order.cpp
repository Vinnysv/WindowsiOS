// SPDX-License-Identifier: GPL-2.0-or-later
// Several D3D devices, each with a command ring, an encoder thread and a GPU
// queue, draw into and sample shared surfaces. A device must see whatever was
// issued before its own commit, whichever of those threads is running late.
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <random>
#include <thread>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace WMT {
struct EventState {
  std::atomic<uint64_t> value{0};
};
struct Event {
  std::shared_ptr<EventState> state;
};
struct SharedEvent : Event {
  uint64_t signaledValue() { return state->value.load(); }
  void signalValue(uint64_t v) { state->value.store(v); }
};
template <typename T> struct Reference : T {
  Reference() = default;
  Reference(const T &t) : T(t) {}
};
struct CommandBuffer {
  std::vector<std::pair<std::shared_ptr<EventState>, uint64_t>> *waits;
  void encodeWaitForEvent(Event event, uint64_t value) { waits->push_back({event.state, value}); }
};
} // namespace WMT

#include "../../scripts/dxmt_shared_order.inc"

using namespace dxmt;
using namespace std::chrono_literals;

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "shared_order.cpp:%d: %s\n", __LINE__, #x); std::abort(); } } while (0)

template <typename T> class Queue {
public:
  void push(T value) {
    { std::lock_guard<std::mutex> lock(mutex); items.push_back(std::move(value)); }
    ready.notify_one();
  }
  bool pop(T &out) {
    std::unique_lock<std::mutex> lock(mutex);
    ready.wait(lock, [&] { return closed || !items.empty(); });
    if (items.empty())
      return false;
    out = std::move(items.front());
    items.pop_front();
    return true;
  }
  void close() {
    { std::lock_guard<std::mutex> lock(mutex); closed = true; }
    ready.notify_all();
  }
private:
  std::mutex mutex;
  std::condition_variable ready;
  std::deque<T> items;
  bool closed = false;
};

struct Ring {
  std::atomic<uint32_t> tail{0xfffffff0u}, head{0xfffffff0u}; /* wraps early in every run */
  std::atomic<bool> running{true};
  std::atomic<int> refs{0};
};
static thread_local Ring *current_ring;

static const dxmt_submission_source source = {
    [](void) -> void * { if (current_ring) current_ring->refs++; return current_ring; },
    [](void *r) -> uint32_t { return ((Ring *)r)->tail.load(); },
    [](void *r) -> uint32_t { return ((Ring *)r)->head.load(); },
    [](void *r) -> int { return ((Ring *)r)->running.load(); },
    [](void *r) { ((Ring *)r)->refs--; },
};

struct Surface {
  std::atomic<uint64_t> drawn{0};  /* what the GPU has put there */
  std::atomic<uint64_t> issued{0}; /* the last drawing whose commit is in its writer's ring */
};

static std::atomic<uint64_t> stale_reads, reads;

class Device {
public:
  struct Op {
    const SharedHold *hold;
    Surface *surface;
    uint64_t draw;   /* 0: sample */
    uint64_t expect = 0;
  };
  struct Chunk {
    uint64_t id;
    std::vector<Op> ops;
    std::chrono::microseconds compile{0}, gpu{0};
    std::shared_ptr<SharedChunkOrder> order = std::make_shared<SharedChunkOrder>();
    std::vector<std::pair<std::shared_ptr<WMT::EventState>, uint64_t>> waits;
  };

  explicit Device(bool with_ring = true) {
    WMT::SharedEvent event;
    event.state = std::make_shared<WMT::EventState>();
    progress = std::make_shared<QueueProgress>(WMT::Reference<WMT::SharedEvent>(event));
    ring_thread = std::thread([this, with_ring] {
      current_ring = with_ring ? &ring : nullptr;
      SharedOrder::get().open(progress);
      opened.store(true);
      std::function<void()> command;
      while (commands.pop(command)) {
        command();
        ring.head++;
      }
    });
    while (!opened) std::this_thread::yield();
    encoder = std::thread([this] {
      Chunk chunk;
      while (chunks.pop(chunk)) {
        if (chunk.compile.count()) std::this_thread::sleep_for(chunk.compile);
        for (auto &op : chunk.ops) {
          bool known = false;
          for (auto &t : touches)
            if (t.surface == op.hold->surface) { t.read |= !op.draw; t.write |= !!op.draw; known = true; }
          if (!known) touches.push_back({op.hold->surface, !op.draw, !!op.draw});
        }
        SharedOrder::get().order(WMT::CommandBuffer{&chunk.waits}, progress, *chunk.order, touches, chunk.id);
        const uint64_t id = chunk.id;
        work.push(std::move(chunk));
        progress->encoded.store(id);
      }
    });
    gpu = std::thread([this] {
      Chunk chunk;
      while (work.pop(chunk)) {
        for (auto &[event, value] : chunk.waits)
          while (event->value.load() < value) std::this_thread::sleep_for(20us);
        if (chunk.gpu.count()) std::this_thread::sleep_for(chunk.gpu);
        for (auto &op : chunk.ops) {
          if (op.draw) {
            op.surface->drawn.store(op.draw);
          } else {
            reads++;
            if (op.surface->drawn.load() < op.expect) stale_reads++;
          }
        }
        progress->event.signalValue(chunk.id);
      }
    });
  }

  ~Device() {
    commands.close();
    ring_thread.join();
    chunks.close();
    encoder.join();
    SharedOrder::get().close(progress);
    work.close();
    gpu.join();
    progress.reset();
    CHECK(ring.refs.load() == 0 || !holds_alive);
  }

  void submit(std::function<void()> command) {
    commands.push(std::move(command));
    ring.tail++;
  }
  void slow(std::chrono::microseconds t) { submit([t] { std::this_thread::sleep_for(t); }); }
  void draw(const SharedHold &hold, Surface &s, uint64_t n) { submit([this, &hold, &s, n] { ops.push_back({&hold, &s, n}); }); }
  void sample(const SharedHold &hold, Surface &s) { submit([this, &hold, &s] { ops.push_back({&hold, &s, 0}); }); }
  void commit(std::chrono::microseconds compile = 0us, std::chrono::microseconds gpu_time = 0us) {
    submit([this, compile, gpu_time] {
      Chunk chunk;
      chunk.id = ++id;
      chunk.compile = compile;
      chunk.gpu = gpu_time;
      chunk.ops = std::move(ops);
      ops.clear();
      for (auto &op : chunk.ops)
        if (!op.draw) op.expect = op.surface->issued.load();
      SharedOrder::get().commit(progress, *chunk.order, chunk.id);
      chunks.push(std::move(chunk));
    });
  }
  void finish() {
    std::atomic<bool> done{false};
    uint64_t last = 0;
    submit([&] { last = id; done.store(true); });
    while (!done) std::this_thread::sleep_for(50us);
    while (progress->event.signaledValue() < last) std::this_thread::sleep_for(50us);
  }

  Ring ring;
  QueueRef progress;
  bool holds_alive = false;

private:
  std::atomic<bool> opened{false};
  uint64_t id = 0;
  std::vector<Op> ops;
  std::vector<SharedTouch> touches;
  Queue<std::function<void()>> commands;
  Queue<Chunk> chunks, work;
  std::thread ring_thread, encoder, gpu;
};

static uint64_t stat(SharedOrderCount which) {
  uint64_t out[kOrderCounts];
  SharedOrder::get().stats(out);
  return out[which];
}

/* A program draws once into a new surface and the compositor looks once. */
static void first_look(std::chrono::microseconds ring, std::chrono::microseconds compile, std::chrono::microseconds gpu, bool compositor_owns) {
  Device program, compositor;
  Surface s;
  SharedHold mine(program.progress, &s, !compositor_owns), theirs(compositor.progress, &s, compositor_owns);
  const uint64_t stale = stale_reads;
  if (ring.count()) program.slow(ring);
  program.draw(mine, s, 1);
  program.commit(compile, gpu);
  s.issued = 1;
  compositor.sample(theirs, s);
  compositor.commit();
  compositor.finish();
  CHECK(stale_reads == stale);
  program.finish();
}

static void idle_program_is_not_waited_for() {
  Device program, compositor;
  Surface s, other;
  SharedHold mine(program.progress, &s, true), theirs(compositor.progress, &s, false);
  SharedHold unrelated(program.progress, &other, true);
  program.draw(mine, s, 1);
  program.commit();
  s.issued = 1;
  program.finish();
  const uint64_t waits = stat(kOrderRingWaits) + stat(kOrderEncodeWaits) + stat(kOrderGpuWaits);
  for (int i = 0; i < 20; i++) {
    compositor.sample(theirs, s);
    compositor.commit();
  }
  compositor.finish();
  CHECK(stat(kOrderRingWaits) + stat(kOrderEncodeWaits) + stat(kOrderGpuWaits) == waits);

  /* Busy with something else for good: the waits turn brief, and stay bounded. */
  const auto start = std::chrono::steady_clock::now();
  for (int i = 0; i < 40; i++) program.slow(20ms);
  for (int i = 0; i < 30; i++) {
    compositor.sample(theirs, s);
    compositor.commit();
  }
  compositor.finish();
  const auto took = std::chrono::steady_clock::now() - start;
  CHECK(took < 3s);
  program.finish();

  /* And a new surface gets full attention again. */
  Surface fresh;
  SharedHold a(program.progress, &fresh, true), b(compositor.progress, &fresh, false);
  program.slow(60ms);
  program.draw(a, fresh, 1);
  program.commit();
  fresh.issued = 1;
  const uint64_t stale = stale_reads;
  compositor.sample(b, fresh);
  compositor.commit();
  compositor.finish();
  CHECK(stale_reads == stale);
  program.finish();
}

static void dead_program() {
  Device compositor;
  Surface s;
  SharedHold theirs(compositor.progress, &s, false);
  {
    Device program;
    SharedHold mine(program.progress, &s, true);
    program.draw(mine, s, 1);
    program.commit();
    s.issued = 1;
    program.finish();
    program.ring.tail += 100; /* submitted, never to run */
    program.ring.running = false;
    const auto start = std::chrono::steady_clock::now();
    compositor.sample(theirs, s);
    compositor.commit();
    compositor.finish();
    CHECK(std::chrono::steady_clock::now() - start < 200ms);
  }
  compositor.sample(theirs, s);
  compositor.commit();
  compositor.finish();
}

/* No ring to ask: what has been committed is still ordered. */
static void without_rings() {
  Device program(false), compositor(false);
  Surface s;
  SharedHold mine(program.progress, &s, true), theirs(compositor.progress, &s, false);
  program.draw(mine, s, 1);
  program.commit(5ms, 5ms);
  std::atomic<bool> committed{false};
  program.submit([&] { committed = true; });
  while (!committed) std::this_thread::yield();
  s.issued = 1;
  const uint64_t stale = stale_reads;
  compositor.sample(theirs, s);
  compositor.commit();
  compositor.finish();
  CHECK(stale_reads == stale);
  program.finish();
}

/* Everyone draws. A compositor samples all of it, and nothing may be missed or
   run out of time. Then the programs sample the compositor as well, and last
   each other. A circle of waits is broken where it would close, and only
   there may a sample be older than what was issued. */
enum Traffic { ToCompositor, BothWays, Everyone };
static void traffic(unsigned seed, Traffic kind) {
  constexpr int kDevices = 5, kEach = 2;
  const uint64_t stale = stale_reads, timeouts = stat(kOrderTimeouts), circles = stat(kOrderCircles);
  {
    std::vector<std::unique_ptr<Device>> devices;
    for (int i = 0; i < kDevices; i++) devices.push_back(std::make_unique<Device>());
    std::vector<Surface> surfaces(kDevices * kEach);
    std::vector<std::vector<std::unique_ptr<SharedHold>>> holds(kDevices);
    for (int d = 0; d < kDevices; d++)
      for (int s = 0; s < kDevices * kEach; s++)
        holds[d].push_back(std::make_unique<SharedHold>(devices[d]->progress, &surfaces[s], s / kEach == d));
    std::vector<std::thread> programs;
    for (int d = 0; d < kDevices; d++) {
      programs.emplace_back([&, d] {
        std::mt19937 random(seed * 100 + d);
        for (int frame = 1; frame <= 60; frame++) {
          if (random() % 6 == 0) devices[d]->slow(std::chrono::microseconds(random() % 1500));
          for (int k = 0; k < kEach; k++)
            devices[d]->draw(*holds[d][d * kEach + k], surfaces[d * kEach + k], frame);
          const int from = kind == Everyone || !d ? random() % (kDevices * kEach) : kind == BothWays ? random() % kEach : d * kEach;
          if (from / kEach != d) devices[d]->sample(*holds[d][from], surfaces[from]);
          devices[d]->commit(std::chrono::microseconds(random() % 8 ? 0 : random() % 1200), std::chrono::microseconds(random() % 200));
          for (int k = 0; k < kEach; k++) surfaces[d * kEach + k].issued = frame;
          std::this_thread::sleep_for(std::chrono::microseconds(random() % 800));
        }
      });
    }
    for (auto &p : programs) p.join();
    for (auto &d : devices) d->finish();
    holds.clear();
  }
  std::printf("  %s, seed %u: %llu stale, %llu timeouts, %llu circles\n", kind == Everyone ? "everyone" : kind == BothWays ? "both ways" : "to compositor", seed, (unsigned long long)(stale_reads - stale),
              (unsigned long long)(stat(kOrderTimeouts) - timeouts), (unsigned long long)(stat(kOrderCircles) - circles));
  CHECK(stat(kOrderTimeouts) == timeouts);
  CHECK(stale_reads - stale <= stat(kOrderCircles) - circles);
  if (kind == ToCompositor)
    CHECK(stale_reads == stale);
}

int main() {
  SharedOrder::get().source_ops = &source;
  first_look(0us, 0us, 0us, false);
  first_look(20ms, 0us, 0us, false);
  first_look(0us, 20ms, 0us, false);
  first_look(0us, 0us, 20ms, false);
  first_look(8ms, 8ms, 8ms, false);
  first_look(8ms, 8ms, 8ms, true);
  idle_program_is_not_waited_for();
  dead_program();
  without_rings();
  for (Traffic kind : {ToCompositor, BothWays, Everyone})
    for (unsigned seed = 1; seed <= 5; seed++) traffic(seed, kind);
  uint64_t out[kOrderCounts];
  SharedOrder::get().stats(out);
  std::printf("shared surface order passed: %llu samples, %llu ring, %llu encoder and %llu GPU waits, longest %llu us\n",
              (unsigned long long)reads, (unsigned long long)out[kOrderRingWaits], (unsigned long long)out[kOrderEncodeWaits],
              (unsigned long long)out[kOrderGpuWaits], (unsigned long long)out[kOrderLongestMicros]);
}
