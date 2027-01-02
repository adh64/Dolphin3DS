// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// A second core for the video thread's larger jobs, as long as they consist of parts that don't
// depend on each other. The video thread never has to rely on it: both take one part after the
// other, so if the assistant is late, there's just less left for it.

#include "Common/CommonTypes.h"

namespace Common::CTR::Assistant
{
// Who does a part. Each one has its own memory for what it needs in between.
enum class Worker : u32
{
  Caller,
  Assistant,
};
constexpr u32 NUM_WORKERS = 2;

// Without a thread for it, the caller of Run() does everything itself.
void Start();
void Stop();

// Does all parts from 0 to `num_parts` - 1, and returns when they're done. Only for one thread at a
// time. Whatever the assistant has written is there for the caller afterwards.
using DoPart = void (*)(void* job, u32 part, Worker worker);
void Run(u32 num_parts, DoPart do_part, void* job);

template <typename Job>
void Run(u32 num_parts, Job& job)
{
  Run(
      num_parts,
      [](void* any_job, u32 part, Worker worker) { (*static_cast<Job*>(any_job))(part, worker); },
      &job);
}
}  // namespace Common::CTR::Assistant
