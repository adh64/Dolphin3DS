// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// A thread that does one job after the other for another thread, which goes on with something else
// in the meantime.

#include <atomic>
#include <cstddef>

#include "Common/Event.h"

namespace Common::CTR
{
class Worker
{
public:
  using Function = void (*)(void* context);

  Worker() = default;
  ~Worker() { Stop(); }
  Worker(const Worker&) = delete;
  Worker& operator=(const Worker&) = delete;

  // Each job is a call of `function`. Returns false if there's no thread for it.
  bool Start(Function function, void* context, size_t stack_size, int priority, int core);
  // Waits for the job.
  void Stop();
  bool IsStarted() const { return m_thread != nullptr; }

  // The rest is for one thread only.

  // The last job has to be done. Whatever this thread has written is there for the next one.
  void Begin();
  // If so, whatever the job has written is there for this thread.
  bool IsDone() const { return !m_is_busy.load(std::memory_order_acquire); }
  void Wait();

private:
  static void Run(void* worker);

  void* m_thread = nullptr;
  Function m_function = nullptr;
  void* m_context = nullptr;
  Event m_has_job;
  Event m_has_finished;
  std::atomic<bool> m_is_busy = false;
  bool m_is_stopping = false;
};
}  // namespace Common::CTR
