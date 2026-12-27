# SPDX-License-Identifier: GPL-2.0-or-later
"""Order shared surfaces between D3D devices, and run the backend's threads
above the guest's CPUs."""
from pathlib import Path
import sys

EXPORTS = '''
#include "dxmt_shared_order.hpp"

extern "C" void
dxmt_set_submission_source(const dxmt_submission_source *ops) {
  dxmt::SharedOrder::get().source_ops.store(ops, std::memory_order_release);
}

extern "C" void
dxmt_order_stats(uint64_t out[dxmt::kOrderCounts]) {
  dxmt::SharedOrder::get().stats(out);
}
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
    header = Path(__file__).with_suffix('.inc').read_text(encoding='utf8')
    (src/'dxmt/dxmt_shared_order.hpp').write_text(
        header.replace('#pragma once\n', '#pragma once\n\n#include "Metal.hpp"\n', 1), encoding='utf8')
    edit(src/'dxmt/dxmt_texture.hpp', [
        ('#include "dxmt_allocation.hpp"\n', '#include "dxmt_allocation.hpp"\n#include "dxmt_shared_order.hpp"\n'),
        ('  TextureViewKey fullView;\n',
         '  TextureViewKey fullView;\n\n'
         '  /* Set before anyone else sees the texture, if it is memory other devices use too. */\n'
         '  std::unique_ptr<SharedHold> shared;\n'),
    ])
    note = '''    if (unlikely(texture->shared != nullptr))
      touchShared(*texture->shared, flags);
'''
    edit(src/'dxmt/dxmt_context.hpp', [
        ('''  template<PipelineStage stage = PipelineStage::Compute>
  WMT::Texture
  access(Rc<Texture> const &texture, unsigned level, unsigned slice, int flags) {
    auto allocation = texture->current();
''', '''  /* What the chunk being encoded does to surfaces other devices use too. */
  std::vector<SharedTouch> shared_touches;

  void
  touchShared(const SharedHold &hold, int flags) {
    const bool read = flags & ResourceAccess::Read, write = flags & ResourceAccess::Write;
    for (auto &touch : shared_touches) {
      if (touch.surface != hold.surface)
        continue;
      touch.read |= read;
      touch.write |= write;
      return;
    }
    shared_touches.push_back({hold.surface, read, write});
  }

  template<PipelineStage stage = PipelineStage::Compute>
  WMT::Texture
  access(Rc<Texture> const &texture, unsigned level, unsigned slice, int flags) {
    auto allocation = texture->current();
''' + note),
        ('''    assert(viewId);
    auto allocation = texture->current();
''', '''    assert(viewId);
    auto allocation = texture->current();
''' + note),
    ])
    edit(src/'dxmt/dxmt_command_queue.hpp', [
        ('    auto t1 = clock::now();\n    readback = enc.flushCommands(',
         '    order_shared(cmdbuf, enc);\n    auto t1 = clock::now();\n    readback = enc.flushCommands('),
        ('  uint64_t resource_initializer_event_id;\n',
         '  uint64_t resource_initializer_event_id;\n  SharedChunkOrder order;\n\n'
         '  void order_shared(WMT::CommandBuffer cmdbuf, ArgumentEncodingContext &enc);\n'),
        ('  WMT::Reference<WMT::SharedEvent> event;\n  std::uint64_t current_event_seq_id',
         '  WMT::Reference<WMT::SharedEvent> event;\n  QueueRef progress;\n  std::uint64_t current_event_seq_id'),
    ])
    edit(src/'dxmt/dxmt_command_queue.cpp', [
        ('CommandQueue::CommandQueue(WMT::Device device) :',
         '''void
CommandChunk::order_shared(WMT::CommandBuffer cmdbuf, ArgumentEncodingContext &enc) {
  SharedOrder::get().order(cmdbuf, queue->progress, order, enc.shared_touches, chunk_event_id);
}

CommandQueue::CommandQueue(WMT::Device device) :'''),
        ('  event = device.newSharedEvent();\n',
         '  event = device.newSharedEvent();\n'
         '  progress = std::make_shared<QueueProgress>(event);\n'
         '  SharedOrder::get().open(progress);\n'),
        ('  TRACE("Destructing command queue");\n',
         '  TRACE("Destructing command queue");\n  SharedOrder::get().close(progress);\n'),
        ('  chunk.resource_initializer_event_id = initializer.flushToWait();\n',
         '  chunk.resource_initializer_event_id = initializer.flushToWait();\n'
         '  SharedOrder::get().commit(progress, chunk.order, chunk_id);\n'),
        ('  cmdbuf.commit();\n\n  ready_for_commit.fetch_add',
         '  cmdbuf.commit();\n  progress->encoded.store(chunk.chunk_id);\n\n  ready_for_commit.fetch_add'),
        ('''chunk.attached_cmdbuf.error().description().getUTF8String());
''', '''chunk.attached_cmdbuf.error().description().getUTF8String());
      /* Its signal may never have run, and other devices can be waiting for it. */
      if (event.signaledValue() < chunk.chunk_event_id)
        event.signalValue(chunk.chunk_event_id);
'''),
    ])
    edit(src/'d3d11/d3d11_texture_shared_native.cpp', [
        ('  out_pod = {};\n',
         '  texture->shared = std::make_unique<SharedHold>(\n'
         '      pDevice->GetDXMTDevice().queue().progress, (uint8_t *)mapped + delta, import_fd < 0\n  );\n\n'
         '  out_pod = {};\n'),
        ('#include "dxmt_format.hpp"\n', '#include "dxmt_format.hpp"\n#include "dxmt_command_queue.hpp"\n'),
    ])
    edit(src/'d3d11/d3d11_texture_device.cpp', [
        ('      initialize(std::move(shm_allocation));\n',
         '''      /* The file is new, so it reads as zero already. A clear queued here
       * would run at this device's next commit, over whatever another device
       * has drawn by then. Initial data has to be in place before anyone else
       * can open the texture. */
      if (pInitialData) {
        initialize(std::move(shm_allocation));
        initializer.wait(initializer.flushToWait());
      } else {
        texture->rename(std::move(shm_allocation));
      }
'''),
    ])
    edit(src/'util/util_win32_compat.h', [
        ('''  dxmt::Logger::warn("SetThreadPriority not implemented.");
  return FALSE;
''', '''#ifdef __APPLE__
  /* Windows iOS modification: callers only ever name their own thread. At the
   * default class these ran below all of the guest's CPU threads, so drawing
   * waited whenever Windows was busy. */
  return pthread_set_qos_class_self_np(
             nPriority >= THREAD_PRIORITY_TIME_CRITICAL ? QOS_CLASS_USER_INTERACTIVE : QOS_CLASS_USER_INITIATED, 0
         ) == 0;
#else
  return FALSE;
#endif
'''),
        ('  dxmt::Logger::warn("GetCurrentThread not implemented.");\n', ''),
        ('#define THREAD_PRIORITY_TIME_CRITICAL 15\n',
         '#define THREAD_PRIORITY_TIME_CRITICAL 15\n#define THREAD_PRIORITY_HIGHEST 2\n'
         '#ifdef __APPLE__\n#include <pthread.h>\n#include <pthread/qos.h>\n#endif\n'),
    ])
    edit(src/'dxmt/dxmt_tasks.hpp', [
        ('SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);',
         'SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);'),
    ])
    unit = src/'dxmt-native/dxmt_native.cpp'
    unit.write_text(unit.read_text(encoding='utf8') + '\n' + EXPORTS, encoding='utf8')
    exports = src/'dxmt-native/dxmt_native.exports'
    exports.write_text(exports.read_text(encoding='utf8').rstrip('\n') +
                       '\n_dxmt_set_submission_source\n_dxmt_order_stats\n', encoding='utf8')


if __name__ == '__main__':
    patch(Path(sys.argv[1]))
