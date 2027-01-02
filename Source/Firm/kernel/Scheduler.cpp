// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "Scheduler.h"

#include <cstring>
#include <new>

#include "Crash.h"
#include "CrossCall.h"
#include "Time.h"

namespace Firm
{
static_assert(offsetof(Thread, context.stack_pointer) == THREAD_STACK_POINTER);
static_assert(offsetof(Thread, context.user_registers) == THREAD_USER_REGISTERS);
static_assert(offsetof(Thread, context.tls) == THREAD_TLS);
static_assert(offsetof(Thread, context.fpscr) == THREAD_FPSCR);
static_assert(offsetof(Thread, context.fpu) == THREAD_FPU);

extern "C" {
void SwitchThreads(Thread* from, Thread* to);
void StartAppThread();
void StartKernelThread();
void BeginThread();
}

constexpr u32 MAX_SMALL_OBJECTS = 512;
constexpr u32 STACK_MARK = 0x4B435453;
constexpr u32 SYSTEM_MODE = 0x1F;
constexpr u32 FPSCR_AT_START = 0x3000000;  // Flush to zero and default NaN, as the 3DS's system.

Cpu g_cpus[NUM_CORES];

static Thread s_threads[MAX_THREADS];
// Far from the rest because of their size. They don't start with zeros.
__attribute__((section(".far"), aligned(8))) static u8 s_stacks[MAX_THREADS][KERNEL_STACK_SIZE];
// Thread local storage, where programs have the commands for services, among other things.
alignas(TLS_SIZE) static u8 s_tls[MAX_THREADS][TLS_SIZE];
static u32 s_next_thread_id = 1;

union SmallObject
{
  SmallObject* next_free;
  Mutex mutex;
  Semaphore semaphore;
  SharedMemory shared_memory;
  Session session;
};
static SmallObject s_small_objects[MAX_SMALL_OBJECTS];
static SmallObject* s_free_objects;
static u32 s_used_objects;

static volatile u32 s_lock;

SchedulerLock::SchedulerLock()
{
  m_interrupt_state = DisableInterrupts();
  while (AtomicExchange(&s_lock, 1) != 0)
  {
    do
    {
      AnswerCrossCalls();
    } while (s_lock != 0);
  }
  MemoryBarrier();
}

static void Unlock()
{
  MemoryBarrier();
  s_lock = 0;
}

SchedulerLock::~SchedulerLock()
{
  // In an interrupt handler, this happens at its end instead.
  if ((m_interrupt_state & INTERRUPTS_OFF) == 0 && g_cpus[GetCore()].need_to_reschedule)
    Reschedule();
  Unlock();
  RestoreInterrupts(m_interrupt_state);
}

static void AddToQueue(Cpu& cpu, Thread* thread, bool at_front)
{
  const int priority = thread->priority;
  if (!cpu.first[priority])
  {
    thread->previous = nullptr;
    thread->next = nullptr;
    cpu.first[priority] = thread;
    cpu.last[priority] = thread;
    cpu.ready |= 1ULL << priority;
  }
  else if (at_front)
  {
    thread->previous = nullptr;
    thread->next = cpu.first[priority];
    thread->next->previous = thread;
    cpu.first[priority] = thread;
  }
  else
  {
    thread->next = nullptr;
    thread->previous = cpu.last[priority];
    thread->previous->next = thread;
    cpu.last[priority] = thread;
  }
}

static void RemoveFromQueue(Cpu& cpu, Thread* thread)
{
  const int priority = thread->priority;
  if (thread->previous)
    thread->previous->next = thread->next;
  else
    cpu.first[priority] = thread->next;
  if (thread->next)
    thread->next->previous = thread->previous;
  else
    cpu.last[priority] = thread->previous;
  if (!cpu.first[priority])
    cpu.ready &= ~(1ULL << priority);
}

static int GetBestPriority(const Cpu& cpu)
{
  const u32 low = static_cast<u32>(cpu.ready);
  if (low != 0)
    return __builtin_ctz(low);
  const u32 high = static_cast<u32>(cpu.ready >> 32);
  return high != 0 ? 32 + __builtin_ctz(high) : NUM_PRIORITIES;
}

static void MakeReady(Thread* thread)
{
  Cpu& cpu = g_cpus[thread->core];
  thread->state = ThreadState::Ready;
  AddToQueue(cpu, thread, false);
  if (thread->priority >= cpu.current->priority && cpu.current->state == ThreadState::Running)
    return;
  cpu.need_to_reschedule = true;
  if (thread->core != GetCore())
    SendInterrupt(IPI_RESCHEDULE, 1u << thread->core);
}

void Reschedule()
{
  Cpu& cpu = g_cpus[GetCore()];
  cpu.need_to_reschedule = false;
  Thread* const old = cpu.current;
  const int best = GetBestPriority(cpu);
  if (old->state == ThreadState::Running)
  {
    if (best >= old->priority)
      return;
    old->state = ThreadState::Ready;
    AddToQueue(cpu, old, true);
  }
  Thread* const next = cpu.first[GetBestPriority(cpu)];
  RemoveFromQueue(cpu, next);
  next->state = ThreadState::Running;
  if (next == old)
    return;
  if (*reinterpret_cast<u32*>(old->kernel_stack) != STACK_MARK)
    Panic("A thread used up its kernel stack", reinterpret_cast<u32>(old->kernel_stack));
  cpu.current = next;
  SwitchThreads(old, next);
}

bool NeedsReschedule()
{
  return g_cpus[GetCore()].need_to_reschedule;
}

void RescheduleFromInterrupt()
{
  SchedulerLock lock;
  Reschedule();
}

// A new thread comes from Reschedule with the lock.
void BeginThread()
{
  Unlock();
}

static void RemoveTimeout(Thread* thread)
{
  if (!thread->has_timeout)
    return;
  thread->has_timeout = false;
  Thread** link = &g_cpus[thread->core].first_timeout;
  while (*link != thread)
    link = &(*link)->next_timeout;
  *link = thread->next_timeout;
}

static void AddTimeout(Thread* thread, u64 time)
{
  thread->has_timeout = true;
  thread->wake_up_time = time;
  Thread** link = &g_cpus[thread->core].first_timeout;
  while (*link && (*link)->wake_up_time <= time)
    link = &(*link)->next_timeout;
  thread->next_timeout = *link;
  *link = thread;
  // It's always the current thread, so this is the right core's timer.
  if (g_cpus[thread->core].first_timeout == thread)
    SetTimer(time);
}

static void AddWaiter(Object* object, WaitNode* node, Thread* thread)
{
  node->object = object;
  node->thread = thread;
  node->next = nullptr;
  node->previous = object->last_waiter;
  if (object->last_waiter)
    object->last_waiter->next = node;
  else
    object->first_waiter = node;
  object->last_waiter = node;
}

static void RemoveWaiters(Thread* thread)
{
  for (u32 i = 0; i < thread->wait_count; ++i)
  {
    WaitNode& node = thread->wait_nodes[i];
    if (node.previous)
      node.previous->next = node.next;
    else
      node.object->first_waiter = node.next;
    if (node.next)
      node.next->previous = node.previous;
    else
      node.object->last_waiter = node.previous;
  }
  thread->wait_count = 0;
}

void WakeUp(Thread* thread, u32 result, u32 index)
{
  RemoveTimeout(thread);
  RemoveWaiters(thread);
  thread->wait_result = result;
  thread->wait_index = index;
  MakeReady(thread);
}

u32 WaitUntil(u64 time)
{
  Thread* const thread = GetCurrentThread();
  thread->state = ThreadState::Waiting;
  if (time != FOREVER)
    AddTimeout(thread, time);
  Reschedule();
  return thread->wait_result;
}

static bool IsSignaled(Object* object, Thread* thread)
{
  switch (object->type)
  {
  case ObjectType::Mutex:
    return !static_cast<Mutex*>(object)->owner || static_cast<Mutex*>(object)->owner == thread;
  case ObjectType::Semaphore:
    return static_cast<Semaphore*>(object)->count > 0;
  default:
    return object->signaled;
  }
}

static void Acquire(Object* object, Thread* thread)
{
  switch (object->type)
  {
  case ObjectType::Mutex:
    static_cast<Mutex*>(object)->owner = thread;
    static_cast<Mutex*>(object)->depth++;
    break;
  case ObjectType::Semaphore:
    static_cast<Semaphore*>(object)->count--;
    break;
  case ObjectType::Event:
    if (object->event_type == EventType::OneShot)
      object->signaled = false;
    break;
  default:
    break;
  }
}

static bool CanGoOn(Thread* thread)
{
  for (u32 i = 0; i < thread->wait_count; ++i)
  {
    if (!IsSignaled(thread->wait_nodes[i].object, thread))
      return false;
  }
  return true;
}

void UpdateWaiters(Object* object)
{
  while (true)
  {
    // The most important one first, and of those the one that has waited longest.
    WaitNode* best = nullptr;
    for (WaitNode* node = object->first_waiter; node; node = node->next)
    {
      if ((!best || node->thread->priority < best->thread->priority) &&
          IsSignaled(object, node->thread) &&
          (!node->thread->wait_for_all || CanGoOn(node->thread)))
      {
        best = node;
      }
    }
    if (!best)
      return;
    Thread* const thread = best->thread;
    const u32 index = static_cast<u32>(best - thread->wait_nodes);
    if (thread->wait_for_all)
    {
      for (u32 i = 0; i < thread->wait_count; ++i)
        Acquire(thread->wait_nodes[i].object, thread);
    }
    else
    {
      Acquire(object, thread);
    }
    WakeUp(thread, RESULT_OK, index);
  }
}

u32 WaitFor(Object* const* objects, u32 count, bool all, u64 time, u32* index)
{
  SchedulerLock lock;
  Thread* const thread = GetCurrentThread();
  u32 signaled = 0;
  for (u32 i = 0; i < count; ++i)
  {
    if (!IsSignaled(objects[i], thread))
      continue;
    ++signaled;
    if (all)
      continue;
    Acquire(objects[i], thread);
    *index = i;
    return RESULT_OK;
  }
  if (all && signaled == count)
  {
    for (u32 i = 0; i < count; ++i)
      Acquire(objects[i], thread);
    *index = 0;
    return RESULT_OK;
  }
  if (time != FOREVER && time <= GetTicks())
    return RESULT_TIMEOUT;

  for (u32 i = 0; i < count; ++i)
    AddWaiter(objects[i], &thread->wait_nodes[i], thread);
  thread->wait_count = count;
  thread->wait_for_all = all;
  const u32 result = WaitUntil(time);
  *index = thread->wait_index;
  return result;
}

u32 WaitFor(Object* object, u64 time)
{
  u32 index;
  return WaitFor(&object, 1, false, time, &index);
}

void SignalLocked(Object* event)
{
  event->signaled = true;
  UpdateWaiters(event);
  if (event->event_type == EventType::Pulse)
    event->signaled = false;
}

void Signal(Object* event)
{
  SchedulerLock lock;
  SignalLocked(event);
}

void Clear(Object* event)
{
  SchedulerLock lock;
  event->signaled = false;
}

bool ReleaseMutex(Mutex* mutex)
{
  SchedulerLock lock;
  if (mutex->owner != GetCurrentThread())
    return false;
  if (--mutex->depth == 0)
  {
    mutex->owner = nullptr;
    UpdateWaiters(mutex);
  }
  return true;
}

bool ReleaseSemaphore(Semaphore* semaphore, s32 count, s32* old_count)
{
  SchedulerLock lock;
  *old_count = semaphore->count;
  if (count < 0 || count > semaphore->maximum - semaphore->count)
    return false;
  semaphore->count += count;
  UpdateWaiters(semaphore);
  return true;
}

// The threads that wait for an address. Lists by address keep the search short.
constexpr u32 ADDRESS_LISTS = 64;
static Thread* s_address_first[ADDRESS_LISTS];
static Thread* s_address_last[ADDRESS_LISTS];

static u32 GetAddressList(u32 address)
{
  return (address >> 2 ^ address >> 8 ^ address >> 14) % ADDRESS_LISTS;
}

static void RemoveFromAddressList(Thread* thread)
{
  const u32 list = GetAddressList(thread->waiting_address);
  if (thread->previous)
    thread->previous->next = thread->next;
  else
    s_address_first[list] = thread->next;
  if (thread->next)
    thread->next->previous = thread->previous;
  else
    s_address_last[list] = thread->previous;
  thread->waiting_address = 0;
}

u32 ArbitrateAddress(u32 address, u32 type, s32 value, u64 time)
{
  SchedulerLock lock;
  const u32 list = GetAddressList(address);
  if (type == 0)
  {
    for (s32 woken = 0; value < 0 || woken < value; ++woken)
    {
      Thread* best = nullptr;
      for (Thread* thread = s_address_first[list]; thread; thread = thread->next)
      {
        if (thread->waiting_address == address && (!best || thread->priority < best->priority))
          best = thread;
      }
      if (!best)
        break;
      RemoveFromAddressList(best);
      WakeUp(best, RESULT_OK, 0);
    }
    return RESULT_OK;
  }

  volatile u32* const word = reinterpret_cast<volatile u32*>(address);
  const bool decrement = type == 2 || type == 4;
  while (true)
  {
    const s32 current = static_cast<s32>(LoadExclusive(word));
    if (current >= value)
      return RESULT_OK;
    if (!decrement || StoreExclusive(word, static_cast<u32>(current - 1)) == 0)
      break;
  }
  if (type == 1 || type == 2)
    time = FOREVER;
  else if (time <= GetTicks())
    return RESULT_TIMEOUT;

  Thread* const thread = GetCurrentThread();
  thread->waiting_address = address;
  thread->next = nullptr;
  thread->previous = s_address_last[list];
  if (thread->previous)
    thread->previous->next = thread;
  else
    s_address_first[list] = thread;
  s_address_last[list] = thread;
  return WaitUntil(time);
}

void CheckTimeouts()
{
  SchedulerLock lock;
  Cpu& cpu = g_cpus[GetCore()];
  const u64 now = GetTicks();
  while (cpu.first_timeout && cpu.first_timeout->wake_up_time <= now)
  {
    Thread* const thread = cpu.first_timeout;
    if (thread->waiting_address != 0)
      RemoveFromAddressList(thread);
    WakeUp(thread, RESULT_TIMEOUT, 0);
  }
  SetTimer(cpu.first_timeout ? cpu.first_timeout->wake_up_time : FOREVER);
}

void Yield()
{
  SchedulerLock lock;
  Cpu& cpu = g_cpus[GetCore()];
  Thread* const thread = cpu.current;
  if (GetBestPriority(cpu) > thread->priority)
    return;
  thread->state = ThreadState::Ready;
  AddToQueue(cpu, thread, false);
  Reschedule();
}

void SleepUntil(u64 time)
{
  SchedulerLock lock;
  if (time > GetTicks())
    WaitUntil(time);
}

void SetPriority(Thread* thread, int priority)
{
  Cpu& cpu = g_cpus[thread->core];
  const bool queued = thread->state == ThreadState::Ready;
  if (queued)
    RemoveFromQueue(cpu, thread);
  thread->priority = priority;
  if (queued)
    MakeReady(thread);
  if (thread->state != ThreadState::Running || GetBestPriority(cpu) >= priority)
    return;
  cpu.need_to_reschedule = true;
  if (thread->core != GetCore())
    SendInterrupt(IPI_RESCHEDULE, 1u << thread->core);
}

const Thread& GetThread(u32 index)
{
  return s_threads[index];
}

static Thread* CreateThread(int priority, u32 core)
{
  for (u32 i = 0; i < MAX_THREADS; ++i)
  {
    Thread* const thread = &s_threads[i];
    if (thread->state != ThreadState::Unused)
      continue;
    std::memset(static_cast<void*>(thread), 0, sizeof(Thread));
    thread->type = ObjectType::Thread;
    thread->references = 1;  // Its own, until it ends.
    thread->core = static_cast<u8>(core);
    thread->priority = priority;
    thread->id = s_next_thread_id++;
    thread->context.fpscr = FPSCR_AT_START;
    thread->kernel_stack = s_stacks[i];
    thread->context.tls = reinterpret_cast<u32>(s_tls[i]);
    std::memset(s_tls[i], 0, TLS_SIZE);
    *reinterpret_cast<u32*>(thread->kernel_stack) = STACK_MARK;
    return thread;
  }
  return nullptr;
}

// What SwitchThreads takes off the stack: r4-r11 and where to go on.
static void SetStart(Thread* thread, u32* stack, void (*start)(), u32 r4, u32 r5)
{
  stack -= 9;
  std::memset(stack, 0, 9 * sizeof(u32));
  stack[0] = r4;
  stack[1] = r5;
  stack[8] = reinterpret_cast<u32>(start);
  thread->context.stack_pointer = reinterpret_cast<u32>(stack);
}

Thread* CreateAppThread(u32 entry, u32 argument, u32 stack_top, int priority, u32 core)
{
  SchedulerLock lock;
  // Nothing may be less important than the idle threads.
  Thread* const thread =
      CreateThread(priority < IDLE_PRIORITY ? priority : IDLE_PRIORITY - 1, core);
  if (!thread)
    return nullptr;
  Frame* const frame =
      reinterpret_cast<Frame*>(thread->kernel_stack + KERNEL_STACK_SIZE - sizeof(Frame));
  std::memset(frame, 0, sizeof(Frame));
  frame->r[0] = argument;
  frame->pc = entry & ~1u;
  frame->cpsr = SYSTEM_MODE | ((entry & 1) != 0 ? 0x20 : 0);
  thread->context.user_registers[0] = stack_top & ~7u;
  SetStart(thread, reinterpret_cast<u32*>(frame), StartAppThread, 0, 0);
  Reference(thread);  // For whoever asked for it.
  MakeReady(thread);
  return thread;
}

Thread* CreateKernelThread(const char* name, void (*function)(void*), void* argument, int priority,
                           u32 core)
{
  SchedulerLock lock;
  Thread* const thread = CreateThread(priority, core);
  if (!thread)
    Panic("Too many threads", 0);
  thread->name = name;
  SetStart(thread, reinterpret_cast<u32*>(thread->kernel_stack + KERNEL_STACK_SIZE),
           StartKernelThread, reinterpret_cast<u32>(function), reinterpret_cast<u32>(argument));
  MakeReady(thread);
  return thread;
}

void ExitThread()
{
  {
    SchedulerLock lock;
    Thread* const thread = GetCurrentThread();
    thread->state = ThreadState::Ended;
    thread->signaled = true;
    UpdateWaiters(thread);
    // Nobody can take over this thread's stack before the next thread has given the lock back.
    Release(thread);
    Reschedule();
  }
  Panic("An ended thread went on", 0);
}

void InitScheduler()
{
  const u32 core = GetCore();
  if (core == 0)
  {
    for (SmallObject& object : s_small_objects)
    {
      object.next_free = s_free_objects;
      s_free_objects = &object;
    }
  }
  SchedulerLock lock;
  Thread* const thread = CreateThread(IDLE_PRIORITY, core);
  thread->name = "idle";
  thread->state = ThreadState::Running;
  Cpu& cpu = g_cpus[core];
  cpu.current = thread;
  cpu.idle = thread;
}

void Reference(Object* object)
{
  ++object->references;
}

void Release(Object* object)
{
  if (--object->references != 0)
    return;
  if (object->type == ObjectType::Thread)
  {
    static_cast<Thread*>(object)->state = ThreadState::Unused;
    return;
  }
  object->type = ObjectType::None;
  SmallObject* const free = reinterpret_cast<SmallObject*>(object);
  free->next_free = s_free_objects;
  s_free_objects = free;
  --s_used_objects;
}

static void* AllocateObject(ObjectType type)
{
  SchedulerLock lock;
  SmallObject* const object = s_free_objects;
  if (!object)
    Panic("Too many objects", static_cast<u32>(type));
  s_free_objects = object->next_free;
  ++s_used_objects;
  std::memset(static_cast<void*>(object), 0, sizeof(SmallObject));
  return object;
}

template <typename T>
T* CreateObject(ObjectType type)
{
  T* const object = static_cast<T*>(AllocateObject(type));
  object->type = type;
  object->references = 1;
  return object;
}

template Object* CreateObject<Object>(ObjectType type);
template Mutex* CreateObject<Mutex>(ObjectType type);
template Semaphore* CreateObject<Semaphore>(ObjectType type);
template SharedMemory* CreateObject<SharedMemory>(ObjectType type);
template Session* CreateObject<Session>(ObjectType type);

Object* CreateEvent(EventType type)
{
  Object* const event = CreateObject<Object>(ObjectType::Event);
  event->event_type = type;
  return event;
}
}  // namespace Firm
