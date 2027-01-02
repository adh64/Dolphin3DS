// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Threads and what they can wait for.
//
// Every thread belongs to one core. On each core the thread with the lowest priority number runs
// until it waits for something or a more important one is ready. One lock protects all of it: it is
// held for short moments only, with interrupts off, and a core that waits for it still answers
// requests of other cores (see CrossCall.h).

#pragma once

#include "Cpu.h"

namespace Firm
{
constexpr int NUM_PRIORITIES = 64;
constexpr int IDLE_PRIORITY = NUM_PRIORITIES - 1;
constexpr u32 TLS_SIZE = 0x200;
constexpr u32 MAX_WAIT_OBJECTS = 8;
constexpr u64 FOREVER = ~0ULL;

constexpr u32 RESULT_OK = 0;
constexpr u32 RESULT_TIMEOUT = 0x09401BFE;

struct Thread;
struct Object;

// What SvcEntry leaves on the kernel stack.
struct Frame
{
  u32 r[13];
  u32 unused;
  u32 pc;
  u32 cpsr;
};
static_assert(sizeof(Frame) == 64);

enum class ObjectType : u8
{
  None,
  Thread,
  Mutex,
  Semaphore,
  Event,
  AddressArbiter,
  SharedMemory,
  Session,
  ResourceLimit,
  Process,
};

enum class EventType : u8
{
  OneShot,  // Wakes one thread, then it's off again.
  Sticky,   // Stays on until somebody clears it.
  Pulse,    // Wakes all threads that wait right now.
};

// One thread waiting for one object.
struct WaitNode
{
  WaitNode* previous;
  WaitNode* next;
  Object* object;
  Thread* thread;
};

struct Object
{
  ObjectType type;
  EventType event_type;
  bool signaled;  // Events, and threads that have ended.
  u32 references;
  WaitNode* first_waiter;
  WaitNode* last_waiter;
};

struct Mutex : Object
{
  Thread* owner;
  u32 depth;
};

struct Semaphore : Object
{
  s32 count;
  s32 maximum;
};

struct SharedMemory : Object
{
  u32 physical_address;
  u32 size;
};

using ServiceHandler = void (*)(struct Session* session, u32* command);

// What the app sends commands to: a service, a file or a directory.
struct Session : Object
{
  ServiceHandler handler;
  void (*on_close)(Session* session);
  u32 data[4];
};

enum class ThreadState : u8
{
  Unused,
  Ready,
  Running,
  Waiting,
  Ended,
};

struct Thread : Object
{
  // The offsets are in Layout.h. Object comes first in memory, so Context starts behind it.
  struct alignas(8) Context
  {
    u32 stack_pointer;
    u32 user_registers[2];  // Stack pointer and link register of system mode.
    u32 tls;
    u32 fpscr;
    u32 unused;
    u64 fpu[16];
  } context;

  Thread* next;  // In a run queue, or among the threads that wait for an address.
  Thread* previous;
  Thread* next_timeout;
  u64 wake_up_time;
  ThreadState state;
  u8 core;
  bool has_timeout;
  bool wait_for_all;
  int priority;
  u32 id;
  u32 wait_result;
  u32 wait_index;
  u32 wait_count;
  WaitNode wait_nodes[MAX_WAIT_OBJECTS];
  u32 waiting_address;  // For svcArbitrateAddress, 0 if it's not waiting for one.
  u8* kernel_stack;
  const char* name;
};

struct Cpu
{
  Thread* current;
  Thread* idle;
  Thread* first[NUM_PRIORITIES];
  Thread* last[NUM_PRIORITIES];
  u64 ready;  // One bit per priority.
  Thread* first_timeout;
  bool need_to_reschedule;
};

extern Cpu g_cpus[NUM_CORES];

constexpr u32 MAX_THREADS = 44;
// For reports only. It may change or end at any time.
const Thread& GetThread(u32 index);

inline Thread* GetCurrentThread()
{
  return g_cpus[GetCore()].current;
}

// Interrupts off and the lock taken. Nests only through the functions that say so.
class SchedulerLock
{
public:
  SchedulerLock();
  ~SchedulerLock();
  SchedulerLock(const SchedulerLock&) = delete;
  SchedulerLock& operator=(const SchedulerLock&) = delete;

private:
  u32 m_interrupt_state;
};

// Makes the code that runs on this core right now into its idle thread.
void InitScheduler();

// The functions from here on need the lock.

// Runs the next thread if it's more important than the current one or if that one has to wait.
void Reschedule();
void WakeUp(Thread* thread, u32 result, u32 index);
// Lets the current thread wait until somebody calls WakeUp for it, and returns the result.
u32 WaitUntil(u64 time);
// Something about this object changed: wakes those that can go on.
void UpdateWaiters(Object* object);
void SetPriority(Thread* thread, int priority);
void SignalLocked(Object* event);
void Reference(Object* object);
void Release(Object* object);

// And these take it.

Thread* CreateAppThread(u32 entry, u32 argument, u32 stack_top, int priority, u32 core);
Thread* CreateKernelThread(const char* name, void (*function)(void*), void* argument, int priority,
                           u32 core);
extern "C" [[noreturn]] void ExitThread();
void Yield();
void SleepUntil(u64 time);
// The time is a number of ticks, or FOREVER.
u32 WaitFor(Object* const* objects, u32 count, bool all, u64 time, u32* index);
u32 WaitFor(Object* object, u64 time = FOREVER);
void Signal(Object* event);
void Clear(Object* event);
bool ReleaseMutex(Mutex* mutex);
bool ReleaseSemaphore(Semaphore* semaphore, s32 count, s32* old_count);

// 0 signals: wakes this many threads (negative: all). 1-4 wait, as in svcArbitrateAddress.
u32 ArbitrateAddress(u32 address, u32 type, s32 value, u64 time);

template <typename T>
T* CreateObject(ObjectType type);
Object* CreateEvent(EventType type);

// Called from the interrupt handler: threads whose time has come.
void CheckTimeouts();
bool NeedsReschedule();
void RescheduleFromInterrupt();
}  // namespace Firm
