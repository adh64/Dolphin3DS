// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Common/CTR/Worker.h"

#include "Common/CTR/CTRInclude.h"

namespace Common::CTR
{
bool Worker::Start(Function function, void* context, size_t stack_size, int priority, int core)
{
  if (m_thread)
    return true;
  m_function = function;
  m_context = context;
  m_is_stopping = false;
  m_has_job.Reset();
  m_thread = threadCreate(Run, this, stack_size, priority, core, false);
  return m_thread != nullptr;
}

void Worker::Stop()
{
  if (!m_thread)
    return;
  Wait();
  m_is_stopping = true;
  m_has_job.Set();
  const Thread thread = static_cast<Thread>(m_thread);
  threadJoin(thread, U64_MAX);
  threadFree(thread);
  m_thread = nullptr;
}

void Worker::Begin()
{
  m_has_finished.Reset();
  m_is_busy.store(true, std::memory_order_release);
  m_has_job.Set();
}

void Worker::Wait()
{
  while (!IsDone())
    m_has_finished.Wait();
}

void Worker::Run(void* any_worker)
{
  Worker& worker = *static_cast<Worker*>(any_worker);
  while (true)
  {
    worker.m_has_job.Wait();
    if (worker.m_is_stopping)
      return;
    worker.m_function(worker.m_context);
    worker.m_is_busy.store(false, std::memory_order_release);
    worker.m_has_finished.Set();
  }
}
}  // namespace Common::CTR
