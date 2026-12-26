# SPDX-License-Identifier: GPL-2.0-or-later
"""Make native DXMT creation transactional and avoid disposable listener threads."""
from pathlib import Path
import sys
from dxmt_ios_memory import edit

def patch(root):
    base=root/'src/dxmt'
    unix=(root/'src/winemetal/unix/winemetal_unix.c').read_text()
    assert 'No runloop needed' in unix
    edit(base/'dxmt_command_queue.cpp',[
        ('#define ASYNC_ENCODING 1','#include <new>\n#include <system_error>\n#define ASYNC_ENCODING 1'),
        ('''    encodeThread([this]() { this->EncodingThread(); }),
    finishThread([this]() { this->WaitForFinishThread(); }),''',
         '''    stopped(false),'''),
        ('''    shared_event_listener(SharedEventListener_create()),
    event_listener_thread([this]() { SharedEventListener_start(this->shared_event_listener); }),''',
         '''    shared_event_listener(NULL_OBJECT_HANDLE),'''),
        ('''    } catch (const std::invalid_argument &) {
    }
  }
}''','''    } catch (const std::invalid_argument &) {
    }
  }

  // All queues, event state and chunks must exist before either worker
  // can observe the object. No joinable thread may escape a failed ctor.
  if (!commandQueue.handle || !event.handle) throw std::bad_alloc();
  shared_event_listener = SharedEventListener_create();
  if (!shared_event_listener) throw std::bad_alloc();
  try {
    finishThread = dxmt::thread([this]() { this->WaitForFinishThread(); });
    encodeThread = dxmt::thread([this]() { this->EncodingThread(); });
  } catch (...) {
    stopped.store(true);
    ready_for_commit.fetch_add(1);
    ready_for_commit.notify_one();
    if (finishThread.joinable()) finishThread.join();
    SharedEventListener_destroy(shared_event_listener);
    throw;
  }
}'''),
        ('  event_listener_thread.join();','  // DXMT_NATIVE delivers Metal events on a dispatch queue.'),
        ('    auto &chunk = chunks[internal_seq % kCommandChunkCount];\n    if (chunk.attached_cmdbuf.status()',
         '    auto finish_pool = WMT::MakeAutoreleasePool();\n    auto &chunk = chunks[internal_seq % kCommandChunkCount];\n    if (chunk.attached_cmdbuf.status()')
    ])
    edit(base/'dxmt_command_queue.hpp',[('  dxmt::thread event_listener_thread;','')])
    edit(base/'dxmt_fence.cpp',[
        ('''    shared_event_listener_(SharedEventListener_create()),
    event_listener_thread_([this]() { SharedEventListener_start(this->shared_event_listener_); }) {};''',
         '    shared_event_listener_(SharedEventListener_create()) {};'),
        ('''  // FIXME: potential deadlock if a device is created and immediately destroyed
  std::this_thread::sleep_for(std::chrono::milliseconds(10));
  SharedEventListener_destroy(shared_event_listener_);
  event_listener_thread_.join();''',
         '  SharedEventListener_destroy(shared_event_listener_);')
    ])
    edit(base/'dxmt_fence.hpp',[('  dxmt::thread event_listener_thread_;','')])
    # A single initial shader worker is sufficient for idle UI devices. Grow
    # active clients on demand without failing their already queued work.
    edit(base/'dxmt_tasks.hpp',[
        ('''  max_threads = dxmt::thread::hardware_concurrency() * 2;
  workers_.reserve(max_threads);
  threads = 2;''',
         '''  max_threads = 4;
  workers_.reserve(max_threads);
  threads = 1;'''),
        ('''    workers_.emplace_back([this]() { worker_func(); });
    threads++;''',
         '''    try {
      workers_.emplace_back([this]() { worker_func(); });
      threads++;
    } catch (...) {
      max_threads = threads;
    }'''),
        ('''  destroyed.store(true);
  worker_cond_.notify_all();''','''  {
    std::unique_lock<dxmt::mutex> lock(worker_mutex_);
    destroyed.store(true);
  }
  worker_cond_.notify_all();''')
    ])
    edit(root/'src/d3d11/d3d11.cpp',[
        ('#include <exception>','#include <exception>\n#include <new>\n#include <system_error>'),
        ('''  } catch (const MTLD3DError &e) {
    Logger::err("D3D11CoreCreateDevice: Failed to create D3D11 device");
    return E_FAIL;
  }''',
         '''  } catch (const std::bad_alloc &) {
    return E_OUTOFMEMORY;
  } catch (const std::system_error &) {
    return E_OUTOFMEMORY;
  } catch (...) {
    return E_FAIL;
  }''')
    ])

if __name__=='__main__':
    patch(Path(sys.argv[1]))
