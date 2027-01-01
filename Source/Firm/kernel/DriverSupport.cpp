// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// What libn3ds's drivers expect from the program around them: events, mutexes, waiting and caches.

#include "Crash.h"
#include "Interrupts.h"
#include "Memory.h"
#include "Scheduler.h"
#include "Time.h"

#include "arm11/drivers/interrupt.h"
#include "arm11/drivers/timer.h"
#include "debug.h"
#include "drivers/cache.h"
#include "kevent.h"
#include "kmutex.h"

namespace Firm
{
// The interrupts that a driver waits for with an event, by number.
static Object* s_events[128];

static void SignalEventOfInterrupt(u32 id)
{
  if (s_events[id])
    Signal(s_events[id]);
}
}  // namespace Firm

using namespace Firm;

extern "C" {
KHandle createEvent(bool one_shot)
{
  return reinterpret_cast<KHandle>(CreateEvent(one_shot ? EventType::OneShot : EventType::Sticky));
}

void deleteEvent(const KHandle event)
{
  SchedulerLock lock;
  Release(reinterpret_cast<Object*>(event));
}

void bindInterruptToEvent(const KHandle event, uint8_t id, uint8_t)
{
  s_events[id] = reinterpret_cast<Object*>(event);
  SetInterruptHandler(id, GetCore(), SignalEventOfInterrupt);
}

void unbindInterruptEvent(uint8_t id)
{
  IRQ_unregisterIsr(static_cast<Interrupt>(id));
  s_events[id] = nullptr;
}

KRes waitForEvent(const KHandle event)
{
  return WaitFor(reinterpret_cast<Object*>(event));
}

void signalEvent(const KHandle event, bool)
{
  Signal(reinterpret_cast<Object*>(event));
}

void clearEvent(const KHandle event)
{
  Clear(reinterpret_cast<Object*>(event));
}

KHandle createMutex()
{
  return reinterpret_cast<KHandle>(CreateObject<Mutex>(ObjectType::Mutex));
}

void deleteMutex(const KHandle mutex)
{
  SchedulerLock lock;
  Release(reinterpret_cast<Object*>(mutex));
}

KRes lockMutex(const KHandle mutex)
{
  return WaitFor(reinterpret_cast<Object*>(mutex));
}

KRes unlockMutex(const KHandle mutex)
{
  return ReleaseMutex(reinterpret_cast<Mutex*>(mutex)) ? RESULT_OK : ~0u;
}

// Drivers also wait before there are threads, or with interrupts off.
void TIMER_sleepUs(const u32 us)
{
  constexpr u32 SHORT = 20;
  const u32 state = DisableInterrupts();
  RestoreInterrupts(state);
  const Thread* const thread = GetCurrentThread();
  if (us < SHORT || (state & INTERRUPTS_OFF) != 0 || !thread || thread->priority == IDLE_PRIORITY)
    BusyWait(us);
  else
    SleepUntil(TimeFromNow(static_cast<s64>(us) * 1000));
}

void TIMER_sleepMs(const u32 ms)
{
  TIMER_sleepUs(ms * 1000);
}

void TIMER_sleepNs(const u64 ns)
{
  TIMER_sleepUs(static_cast<u32>(ns / 1000) + 1);
}

void cleanDCacheRange(const void* base, size_t size)
{
  CleanCaches(reinterpret_cast<u32>(base), size);
}

void flushDCacheRange(const void* base, size_t size)
{
  CleanAndInvalidateCaches(reinterpret_cast<u32>(base), size);
}

void panic()
{
  Panic("A driver stopped", reinterpret_cast<u32>(__builtin_return_address(0)));
}

void panicMsg(const char* const message)
{
  Panic(message, 0);
}
}
