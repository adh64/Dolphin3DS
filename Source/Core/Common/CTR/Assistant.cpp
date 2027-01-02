// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Common/CTR/Assistant.h"

#include <atomic>
#include <mutex>

#include "Common/CTR/CTRInclude.h"
#include "Common/CTR/Cores.h"
#include "Common/Event.h"
#include "Common/Logging/Log.h"

namespace Common::CTR::Assistant
{
namespace
{
constexpr size_t STACK_SIZE = 32 * 1024;
// The video thread waits for it, so it goes first on its core.
constexpr int PRIORITY = 0x2E;

struct Work
{
  DoPart do_part;
  void* job;
  u32 num_parts;
};

Thread s_thread = nullptr;
Event s_has_work;
Event s_has_left;

std::mutex s_lock;
// These are only used with the lock.
bool s_is_open = false;  // the assistant may join in
bool s_is_busy = false;  // it has
bool s_is_stopping = false;
Work s_work{};

std::atomic<u32> s_next_part = 0;

void DoParts(const Work& work, Worker worker)
{
  while (true)
  {
    const u32 part = s_next_part.fetch_add(1, std::memory_order_relaxed);
    if (part >= work.num_parts)
      return;
    work.do_part(work.job, part, worker);
  }
}

void RunAssistant(void*)
{
  while (true)
  {
    s_has_work.Wait();
    Work work;
    {
      std::lock_guard lk(s_lock);
      if (s_is_stopping)
        return;
      if (!s_is_open)
        continue;
      s_is_busy = true;
      work = s_work;
    }
    DoParts(work, Worker::Assistant);
    {
      std::lock_guard lk(s_lock);
      s_is_busy = false;
    }
    s_has_left.Set();
  }
}
}  // namespace

void Start()
{
  if (s_thread)
    return;
  s_is_stopping = false;
  s_has_work.Reset();
  s_has_left.Reset();
  s_thread = threadCreate(RunAssistant, nullptr, STACK_SIZE, PRIORITY, GetHelperCore(), false);
  if (!s_thread)
    WARN_LOG_FMT(VIDEO, "The video thread's assistant didn't start");
}

void Stop()
{
  if (!s_thread)
    return;
  {
    std::lock_guard lk(s_lock);
    s_is_stopping = true;
  }
  s_has_work.Set();
  threadJoin(s_thread, U64_MAX);
  threadFree(s_thread);
  s_thread = nullptr;
}

void Run(u32 num_parts, DoPart do_part, void* job)
{
  const Work work{do_part, job, num_parts};
  if (!s_thread || num_parts < 2)
  {
    for (u32 part = 0; part < num_parts; ++part)
      do_part(job, part, Worker::Caller);
    return;
  }

  s_next_part.store(0, std::memory_order_relaxed);
  {
    std::lock_guard lk(s_lock);
    s_work = work;
    s_is_open = true;
  }
  s_has_work.Set();
  DoParts(work, Worker::Caller);

  // From here on, it can't join in any more. If it has, its last part may not be done yet.
  while (true)
  {
    {
      std::lock_guard lk(s_lock);
      s_is_open = false;
      if (!s_is_busy)
        return;
    }
    s_has_left.Wait();
  }
}
}  // namespace Common::CTR::Assistant
