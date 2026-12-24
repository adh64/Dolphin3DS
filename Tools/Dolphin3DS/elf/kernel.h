// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// What a whole 3DS program needs from the system, on top of guest.h: threads on four cores that
// take turns by priority, their locks and events, memory that grows, and time. With this, the
// program uses its own memory management, locks and file functions, not guest.h's stand-ins.
#pragma once

#include <algorithm>
#include <array>
#include <deque>
#include <random>

#include "guest.h"

class Kernel
{
public:
  static constexpr u64 NEVER = ~u64(0);
  // How many instructions a core runs in a second, which is also the unit of time in here. It's
  // what a New 3DS manages in Dolphin's code, more or less.
  static constexpr double SPEED = 500e6;

  struct KernelThread
  {
    enum class State
    {
      Ready,
      Sleeping,
      WaitingAtAddress,
      WaitingForThread,
      Ended,
    };
    std::string name;
    u32 id = 0;
    u32 handle = 0;
    int priority = 0x30;
    int core = 0;
    Arm::Context context{};
    State state = State::Ready;
    u64 wake_time = NEVER;
    u32 wait_address = 0;
    u32 wait_handle = 0;
    // The one with the lowest number has been waiting for its turn the longest.
    u64 order = 0;
  };

  Kernel(Guest& guest, u32 seed) : m_guest(guest), m_cpu(guest.cpu), m_random(seed)
  {
    m_code_end = m_cpu.ranges.front().last;
    std::erase_if(m_cpu.ranges, [](const Arm::Range& range) { return range.first >= HEAP; });
    m_cpu.ranges.push_back({THREAD_PAGES, THREAD_PAGES + 0x10000, true});
    m_cpu.ranges.push_back({FIRST_STACK - 0x10000, FIRST_STACK, true});
    m_cpu.svc = [this](Arm&, u32 number) { SystemCall(number); };
    m_watched_page.resize(1 << 20);

    KernelThread& main_thread = m_threads.emplace_back();
    main_thread.name = "main";
    main_thread.id = 39;
    main_thread.context = m_cpu.GetContext();
    main_thread.context.r[13] = FIRST_STACK - 0x100;
    main_thread.context.tls_register = THREAD_PAGES;
  }

  // What libctru does before main(), and the static constructors.
  bool StartProgram()
  {
    const double limit = GetSeconds() + 60;
    for (const char* const name :
         {"__sync_init", "__system_initSyscalls", "__system_allocateHeaps"})
    {
      if (!Call(m_guest.Symbol(name), limit))
        return false;
    }
    // The main thread's stack is a part of the heap.
    const u32 heap_start = m_guest.Symbol("fake_heap_start");
    const u32 stack_top =
        (m_cpu.Read<u32>(heap_start) + m_cpu.Read<u32>(m_guest.Symbol("__stacksize__")) + 7) & ~7u;
    m_cpu.Write<u32>(heap_start, stack_top);
    m_threads.front().context.r[13] = stack_top;
    return Call(m_guest.Symbol("archiveMountSdmc"), limit) &&
           Call(m_guest.Symbol("__libc_init_array"), limit);
  }

  // Calls a function on the main thread and runs all threads until it returns. Returns false if
  // that doesn't happen before `time_limit`, in seconds since the start.
  bool Call(u32 function, double time_limit, u32* result = nullptr)
  {
    m_threads.front().context.r[14] = Arm::RETURN_ADDRESS;
    m_threads.front().context.r[15] = function;
    while (!m_cpu.failed)
    {
      // The cores take turns with a few instructions each, and not always the same number.
      const u32 num_instructions = 20 + m_random() % 400;
      bool has_run = false;
      for (int core = 0; core < NUM_CORES; ++core)
      {
        const int thread = ChooseThread(core);
        m_on_core[core] = thread;
        if (thread < 0)
          continue;
        has_run = true;
        RunThread(thread, num_instructions);
        if (thread == 0 && m_threads.front().context.r[15] == Arm::RETURN_ADDRESS)
        {
          if (result)
            *result = m_threads.front().context.r[0];
          return true;
        }
      }
      if (has_run)
        m_time += num_instructions;
      else if (!SkipToNextThread())
        return Fail("No thread can go on");
      WakeThreads();
      if (GetSeconds() > time_limit)
        return Fail("The time is up");
    }
    return false;
  }

  double GetSeconds() const { return static_cast<double>(m_time) / SPEED; }
  u32 GetRandom() { return m_random(); }

  // For stand-ins of functions that take a while: lets the thread that has called it sleep.
  void Sleep(double seconds)
  {
    m_threads[m_current].state = KernelThread::State::Sleeping;
    m_threads[m_current].wake_time = m_time + static_cast<u64>(seconds * SPEED) + 1;
  }

  // Calls `function` whenever the program gets to this address, and then goes on with the program.
  void Watch(u32 address, std::function<void(Arm&)> function)
  {
    m_watches[address] = std::move(function);
    m_watched_page[address >> 12] = true;
  }

  void PrintThreads() const
  {
    static constexpr const char* STATES[] = {"ready", "sleeps", "waits for a lock or an event",
                                             "waits for a thread", "has ended"};
    for (const KernelThread& thread : m_threads)
    {
      if (thread.state == KernelThread::State::Ended)
        continue;
      std::printf("  thread %u \"%s\", core %d, priority %X: %s\n    %s\n", thread.id,
                  thread.name.c_str(), thread.core, thread.priority,
                  STATES[static_cast<int>(thread.state)],
                  m_guest.Where(thread.context.r[15]).c_str());
      PrintCallers(thread);
    }
  }

private:
  static constexpr int NUM_CORES = 4;
  static constexpr u32 HEAP = 0x08000000;
  static constexpr u32 LINEAR_HEAP = 0x14000000;
  static constexpr u32 FIRST_STACK = 0x10000000;
  static constexpr u32 THREAD_PAGES = Guest::TLS;
  static constexpr u32 THREAD_PAGE_SIZE = 0x200;
  // The answer to a wait that takes too long.
  static constexpr u32 TIMEOUT = 0x09401BFE;

  // The one with the highest priority. It goes on until it waits or a more urgent one is ready.
  int ChooseThread(int core) const
  {
    int best = m_on_core[core];
    if (best >= 0 && m_threads[best].state != KernelThread::State::Ready)
      best = -1;
    for (int i = 0; i < static_cast<int>(m_threads.size()); ++i)
    {
      const KernelThread& thread = m_threads[i];
      if (thread.state != KernelThread::State::Ready || thread.core != core)
        continue;
      if (best < 0 || thread.priority < m_threads[best].priority ||
          (best != m_on_core[core] && thread.priority == m_threads[best].priority &&
           thread.order < m_threads[best].order))
      {
        best = i;
      }
    }
    return best;
  }

  void RunThread(int index, u32 num_instructions)
  {
    m_current = index;
    m_cpu.SetContext(m_threads[index].context);
    m_has_yielded = false;
    for (u32 i = 0; i < num_instructions && !m_cpu.failed; ++i)
    {
      const u32 pc = m_cpu.r[15];
      if (pc == Arm::RETURN_ADDRESS)
        break;
      if (m_watched_page[pc >> 12])
      {
        if (const auto it = m_watches.find(pc); it != m_watches.end())
          it->second(m_cpu);
      }
      m_cpu.Step();
      if (m_threads[index].state != KernelThread::State::Ready || m_has_yielded)
        break;
    }
    m_threads[index].context = m_cpu.GetContext();
  }

  bool SkipToNextThread()
  {
    u64 next = NEVER;
    for (const KernelThread& thread : m_threads)
    {
      if (thread.state != KernelThread::State::Ended)
        next = std::min(next, thread.wake_time);
    }
    if (next == NEVER)
      return false;
    m_time = std::max(m_time, next);
    return true;
  }

  void WakeThreads()
  {
    for (KernelThread& thread : m_threads)
    {
      if (thread.state == KernelThread::State::Ready ||
          thread.state == KernelThread::State::Ended || thread.wake_time > m_time)
      {
        continue;
      }
      if (thread.state != KernelThread::State::Sleeping)
        thread.context.r[0] = TIMEOUT;
      MakeReady(thread);
    }
  }

  void MakeReady(KernelThread& thread)
  {
    thread.state = KernelThread::State::Ready;
    thread.wake_time = NEVER;
    thread.order = ++m_order;
  }

  bool Fail(const char* what)
  {
    std::printf("%s after %.3f seconds\n", what, GetSeconds());
    PrintThreads();
    return false;
  }

  void PrintCallers(const KernelThread& thread) const
  {
    constexpr int MAX_CALLERS = 14;
    constexpr u32 MAX_BYTES = 0x1800;
    int num_callers = 0;
    const u32 start = thread.context.r[13] & ~3u;
    for (u32 address = start; address < start + MAX_BYTES && num_callers < MAX_CALLERS;
         address += 4)
    {
      const u32 value = m_cpu.Read<u32>(address);
      if (value <= CODE || value >= m_code_end || value % 4 != 0)
        continue;
      const u32 call = m_cpu.Read<u32>(value - 4);
      if ((call & 0x0F000000) != 0x0B000000 && (call & 0x0FFFFFF0) != 0x012FFF30)
        continue;
      std::printf("      %s\n", m_guest.Where(value).c_str());
      ++num_callers;
    }
  }

  u64 GetWakeTime(u32 low, u32 high) const
  {
    const s64 nanoseconds = static_cast<s64>(static_cast<u64>(high) << 32 | low);
    constexpr s64 A_YEAR = s64(365) * 24 * 3600 * 1'000'000'000;
    if (nanoseconds < 0 || nanoseconds > A_YEAR)
      return NEVER;
    return m_time + static_cast<u64>(static_cast<double>(nanoseconds) * SPEED / 1e9) + 1;
  }

  void SystemCall(u32 number)
  {
    u32* const r = m_cpu.r;
    KernelThread& thread = m_threads[m_current];
    switch (number)
    {
    case 0x01:  // ControlMemory
      return ControlMemory();
    case 0x02:  // QueryMemory. It's only asked for the code.
      r[1] = CODE;
      r[2] = m_code_end - CODE;
      r[3] = r[4] = 5;
      r[5] = 0;
      break;
    case 0x08:  // CreateThread
    {
      KernelThread new_thread;
      const u32 page = THREAD_PAGES + THREAD_PAGE_SIZE * static_cast<u32>(m_threads.size());
      std::memset(m_cpu.mem + page, 0, THREAD_PAGE_SIZE);
      new_thread.name = "?";
      new_thread.id = 39 + static_cast<u32>(m_threads.size());
      new_thread.handle = m_next_handle += 0x8000;
      new_thread.priority = static_cast<int>(r[0]);
      new_thread.core = std::max(static_cast<int>(r[4]), 0);
      new_thread.context.r[0] = r[2];
      new_thread.context.r[13] = r[3];
      new_thread.context.r[15] = r[1];
      new_thread.context.tls_register = page;
      new_thread.order = ++m_order;
      r[1] = new_thread.handle;
      m_threads.push_back(std::move(new_thread));
      break;
    }
    case 0x09:  // ExitThread
      thread.state = KernelThread::State::Ended;
      for (KernelThread& other : m_threads)
      {
        if (other.state == KernelThread::State::WaitingForThread &&
            other.wait_handle == thread.handle)
        {
          other.context.r[0] = 0;
          MakeReady(other);
        }
      }
      return;
    case 0x0A:  // SleepThread. With 0, it's the next one's turn.
      if ((r[0] | r[1]) == 0)
      {
        thread.order = ++m_order;
        m_on_core[thread.core] = -1;
        m_has_yielded = true;
      }
      else
      {
        thread.state = KernelThread::State::Sleeping;
        thread.wake_time = GetWakeTime(r[0], r[1]);
      }
      break;
    case 0x0B:  // GetThreadPriority
      r[1] = static_cast<u32>(thread.priority);
      break;
    case 0x0C:  // SetThreadPriority
      thread.priority = static_cast<int>(r[1]);
      break;
    case 0x11:  // GetProcessorID
      r[0] = static_cast<u32>(thread.core);
      return;
    case 0x21:  // CreateAddressArbiter
    case 0x38:  // GetResourceLimit
      r[1] = m_next_handle += 0x8000;
      break;
    case 0x22:  // ArbitrateAddress
      ArbitrateAddress();
      break;
    case 0x23:  // CloseHandle
      break;
    case 0x24:  // WaitSynchronization1
      for (const KernelThread& other : m_threads)
      {
        if (other.handle != r[0] || other.state == KernelThread::State::Ended)
          continue;
        thread.state = KernelThread::State::WaitingForThread;
        thread.wait_handle = r[0];
        thread.wake_time = GetWakeTime(r[2], r[3]);
      }
      break;
    case 0x28:  // GetSystemTick
    {
      const u64 ticks = static_cast<u64>(GetSeconds() * 268'111'856);
      r[0] = static_cast<u32>(ticks);
      r[1] = static_cast<u32>(ticks >> 32);
      return;
    }
    case 0x2A:  // GetSystemInfo
      r[1] = r[2] = 0;
      break;
    case 0x37:  // GetThreadId
      r[1] = thread.id;
      break;
    case 0x39:  // GetResourceLimitLimitValues
      m_cpu.Write<u64>(r[0], MEMORY_SIZE);
      break;
    case 0x3A:  // GetResourceLimitCurrentValues
      m_cpu.Write<u64>(r[0], m_used_memory);
      break;
    case 0x3C:
      return m_cpu.Fail("svcBreak");
    default:
      return m_cpu.Fail("There's no system call " + std::to_string(number) + " here");
    }
    r[0] = 0;
  }

  // The heap only grows and shrinks at its end.
  void ControlMemory()
  {
    u32* const r = m_cpu.r;
    const u32 operation = r[0], address = r[1], size = r[3];
    constexpr u32 FREE = 1, ALLOCATE = 3, LINEAR = 0x10000;
    if ((operation & 0xFF) == ALLOCATE && (operation & LINEAR) != 0)
    {
      m_cpu.ranges.push_back({LINEAR_HEAP, LINEAR_HEAP + size, true});
      m_used_memory += size;
      r[1] = LINEAR_HEAP;
    }
    else if ((operation & 0xFF) == ALLOCATE && address == HEAP + m_heap_size)
    {
      std::memset(m_cpu.mem + address, 0, size);
      SetHeapSize(m_heap_size + size);
      r[1] = address;
    }
    else if ((operation & 0xFF) == FREE && address + size == HEAP + m_heap_size)
    {
      SetHeapSize(m_heap_size - size);
      r[1] = 0;
    }
    else
    {
      return m_cpu.Fail("ControlMemory");
    }
    r[0] = 0;
  }

  void SetHeapSize(u32 size)
  {
    std::erase_if(m_cpu.ranges, [](const Arm::Range& range) { return range.first == HEAP; });
    m_cpu.ranges.insert(m_cpu.ranges.begin(), {HEAP, HEAP + size, true});
    m_cpu.ForgetLastRange();
    m_used_memory = m_used_memory + size - m_heap_size;
    m_heap_size = size;
  }

  void ArbitrateAddress()
  {
    const u32* const r = m_cpu.r;
    const u32 address = r[1], type = r[2];
    const s32 value = static_cast<s32>(r[3]);
    constexpr u32 SIGNAL = 0, FIRST_WITH_TIMEOUT = 3;
    if (type == SIGNAL)
    {
      // Wakes up `value` threads, the most urgent ones first, or all of them.
      for (s32 i = 0; value < 0 || i < value; ++i)
      {
        KernelThread* next = nullptr;
        for (KernelThread& other : m_threads)
        {
          if (other.state == KernelThread::State::WaitingAtAddress &&
              other.wait_address == address &&
              (!next ||
               std::pair(other.priority, other.order) < std::pair(next->priority, next->order)))
          {
            next = &other;
          }
        }
        if (!next)
          break;
        next->context.r[0] = 0;
        MakeReady(*next);
      }
      return;
    }
    // Waits if there's less than `value` at the address. Types 2 and 4 also subtract one from it.
    const s32 current = m_cpu.Read<s32>(address);
    if (current >= value)
      return;
    if (type % 2 == 0)
      m_cpu.Write<s32>(address, current - 1);
    KernelThread& thread = m_threads[m_current];
    thread.state = KernelThread::State::WaitingAtAddress;
    thread.wait_address = address;
    thread.order = ++m_order;
    thread.wake_time = type >= FIRST_WITH_TIMEOUT ? GetWakeTime(r[4], r[5]) : NEVER;
  }

  static constexpr u32 CODE = 0x00100000;
  static constexpr u64 MEMORY_SIZE = 178 << 20;

  Guest& m_guest;
  Arm& m_cpu;
  std::mt19937 m_random;
  u32 m_code_end;
  u32 m_heap_size = 0;
  // The program itself, to begin with.
  u64 m_used_memory = 21 << 20;
  u32 m_next_handle = 0x00100011;

  std::deque<KernelThread> m_threads;
  std::array<int, NUM_CORES> m_on_core{-1, -1, -1, -1};
  int m_current = 0;
  bool m_has_yielded = false;
  u64 m_order = 0;
  u64 m_time = 0;

  std::unordered_map<u32, std::function<void(Arm&)>> m_watches;
  std::vector<bool> m_watched_page;
};
