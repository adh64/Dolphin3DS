// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// std::thread on devkitARM goes through newlib's pthread_create, which calls libctru's
// __syscall_thread_create. That gives every thread a 32 KiB stack, the lowest priority (0x3F) and
// core 0, which is far too little stack for Dolphin's interpreter and software rasterizer and
// leaves the New 3DS' other cores idle. The link uses -Wl,--wrap=__syscall_thread_create so that
// newlib calls the function here instead.
//
// In the same way, libctru gets its own threads from __wrap_threadCreate.

#include "Dolphin3DS/ThreadHooks.h"

#include <cerrno>
#include <cstddef>
#include <string_view>

#include <3ds.h>

#include "Common/CTR/Cores.h"

struct __pthread_t;

namespace
{
constexpr size_t MIN_STACK_SIZE = 256 * 1024;
// The emulated CPU's thread is the one that the main thread starts. JitArm11 keeps eight bytes on
// the stack for each function call of the game: that's up to 400 KiB until the timing slice is
// over.
constexpr size_t CPU_STACK_SIZE = 512 * 1024;
constexpr s32 WORKER_PRIORITY = 0x30;  // Same as a normal application main thread.

u32 s_main_thread_id = 0;
s32 s_busy_priority = 0x32;

bool IsMainThread()
{
  u32 id = 0;
  return R_SUCCEEDED(svcGetThreadId(&id, CUR_THREAD_HANDLE)) && id == s_main_thread_id;
}
}  // namespace

namespace Dolphin3DS::ThreadHooks
{
void Initialize()
{
  svcGetThreadId(&s_main_thread_id, CUR_THREAD_HANDLE);

  // Horizon doesn't time-slice threads of the same priority: a thread that never waits keeps
  // its core until a higher-priority thread wakes up. The emulated CPU and the renderer never
  // wait, so they go below everything else: the main thread (0x30, input and showing frames),
  // libctru's APT thread (0x31, HOME button), and Dolphin's helper threads (0x30: disc reads,
  // audio). Those then run the moment they have work.
  s32 main_priority = WORKER_PRIORITY;
  svcGetThreadPriority(&main_priority, CUR_THREAD_HANDLE);
  if (main_priority > WORKER_PRIORITY)
    main_priority = WORKER_PRIORITY;
  s_busy_priority = main_priority + 2;
  if (s_busy_priority > 0x3F)
    s_busy_priority = 0x3F;
}
}  // namespace Dolphin3DS::ThreadHooks

extern "C" Thread __real_threadCreate(ThreadFunc entry, void* arg, size_t stack_size, int priority,
                                      int core, bool detached);

// libctru runs its own threads on core 0, where they'd interrupt the emulated CPU hundreds of times
// a second: the one for the GPU's events (whenever the GPU is done with something, and for each
// frame of both screens) and the one that feeds the DSP (200 times a second).
extern "C" Thread __wrap_threadCreate(ThreadFunc entry, void* arg, size_t stack_size, int priority,
                                      int core, bool detached)
{
  constexpr int GSP_PRIORITY = 0x1A;
  constexpr int NDSP_PRIORITY = 0x18;
  if (core == Common::CTR::USUAL_CORE)
  {
    if (priority == GSP_PRIORITY)
      core = Common::CTR::GetVideoCore();
    else if (priority == NDSP_PRIORITY)
      core = Common::CTR::GetHelperCore();
  }
  Thread thread = __real_threadCreate(entry, arg, stack_size, priority, core, detached);
  if (!thread && core != Common::CTR::USUAL_CORE)
  {
    thread =
        __real_threadCreate(entry, arg, stack_size, priority, Common::CTR::USUAL_CORE, detached);
  }
  return thread;
}

extern "C" int __wrap___syscall_thread_create(struct __pthread_t** thread, void* (*func)(void*),
                                              void* arg, void* stack_addr, size_t stack_size)
{
  if (stack_addr)
    return EINVAL;

  const bool is_from_main_thread = IsMainThread();
  const size_t min_stack_size = is_from_main_thread ? CPU_STACK_SIZE : MIN_STACK_SIZE;
  if (stack_size < min_stack_size)
    stack_size = min_stack_size;

  s32 priority = WORKER_PRIORITY;
  svcGetThreadPriority(&priority, CUR_THREAD_HANDLE);
  if (priority > WORKER_PRIORITY)
    priority = WORKER_PRIORITY;

  const int usual_core =
      is_from_main_thread ? Common::CTR::USUAL_CORE : Common::CTR::GetHelperCore();
  const int core = Common::CTR::TakeExpectedCore().value_or(usual_core);
  Thread t =
      threadCreate(reinterpret_cast<ThreadFunc>(func), arg, stack_size, priority, core, false);
  if (!t)
    return ENOMEM;

  *thread = reinterpret_cast<struct __pthread_t*>(t);
  return 0;
}

// Common::SetCurrentThreadName on the 3DS. Threads can't move between cores after they start, so
// only the priority changes here.
extern "C" void Dolphin3DS_OnThreadNamed(const char* name)
{
  static constexpr std::string_view BUSY_THREADS[] = {
      "Emuthread - Starting", "CPU thread",      "CPU-GPU thread",
      "FIFO player thread",   "FIFO-GPU thread", "Video thread",
  };
  const std::string_view thread_name = name;
  for (std::string_view busy : BUSY_THREADS)
  {
    if (thread_name == busy)
    {
      svcSetThreadPriority(CUR_THREAD_HANDLE, s_busy_priority);
      return;
    }
  }

  // The emulated CPU may have to wait for this one. It shares its core with threads that can be
  // busy for a while: to decompress what they read from the disc, or to mix what's played in the
  // next 20 ms (NDSPStream, WORKER_PRIORITY - 1). None of that is as urgent.
  if (thread_name == "DSP HLE work")
    svcSetThreadPriority(CUR_THREAD_HANDLE, WORKER_PRIORITY - 2);
  else if (thread_name == "Sound output")
    svcSetThreadPriority(CUR_THREAD_HANDLE, WORKER_PRIORITY - 1);
}
