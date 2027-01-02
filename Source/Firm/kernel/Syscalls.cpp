// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The system calls that libctru and Dolphin use, with the numbers, arguments and results of the
// 3DS's own system. Results start in r0 and r1.

#include "Syscalls.h"

#include <cstring>
#include <new>

#include "Crash.h"
#include "Files.h"
#include "Graphics.h"
#include "Lights.h"
#include "Memory.h"
#include "Scheduler.h"
#include "Services.h"
#include "Sound.h"
#include "Time.h"

extern "C" void GetAppStackAndLink(u32 out[2]);

namespace Firm
{
constexpr u32 RESULT_NOT_OWNER = 0xD8E0041F;
constexpr u32 RESULT_OUT_OF_RANGE = 0xD8E007FD;

constexpr u32 TLS_COMMAND = 0x80;
constexpr u32 DEFAULT_CORE = 0xFFFFFFFE;
constexpr u32 ANY_CORE = 0xFFFFFFFF;

// svcControlMemory and svcControlProcessMemory
constexpr u32 OPERATION_MASK = 0xFF;
constexpr u32 OPERATION_FREE = 1;
constexpr u32 OPERATION_ALLOCATE = 3;
constexpr u32 OPERATION_PROTECT = 6;
constexpr u32 OPERATION_LINEAR = 0x10000;

constexpr u32 LIMIT_MEMORY = 1;

static s64 GetTime(u32 low, u32 high)
{
  return static_cast<s64>(static_cast<u64>(high) << 32 | low);
}

static u32 ControlMemory(u32* r)
{
  const u32 operation = r[0];
  const u32 address = r[1];
  const u32 size = r[3];
  const u32 permissions = r[4];
  if (((address | size) & (PAGE_SIZE - 1)) != 0)
    return RESULT_INVALID_ADDRESS;
  r[1] = address;
  switch (operation & OPERATION_MASK)
  {
  case OPERATION_FREE:
    return FreeAppMemory(address, size) ? RESULT_OK : RESULT_INVALID_ADDRESS;
  case OPERATION_ALLOCATE:
    if (size == 0)
      return RESULT_OK;
    if ((operation & OPERATION_LINEAR) != 0)
    {
      r[1] = AllocateLinear(address, size, permissions);
      return r[1] != 0 ? RESULT_OK : RESULT_OUT_OF_MEMORY;
    }
    if (address < APP_HEAP_START || address >= APP_HEAP_END || size > APP_HEAP_END - address)
      return RESULT_INVALID_ADDRESS;
    return AllocateHeap(address, size, permissions) ? RESULT_OK : RESULT_OUT_OF_MEMORY;
  case OPERATION_PROTECT:
    return Protect(address, size, permissions) ? RESULT_OK : RESULT_INVALID_ADDRESS;
  default:
    return RESULT_NOT_IMPLEMENTED;
  }
}

static u32 CreateThreadForApp(u32* r)
{
  const u32 priority = r[0];
  u32 core = r[4];
  if (core == DEFAULT_CORE || core == ANY_CORE)
    core = 0;
  if (core >= NUM_CORES || priority >= NUM_PRIORITIES)
    return RESULT_OUT_OF_RANGE;
  Thread* const thread = CreateAppThread(r[1], r[2], r[3], static_cast<int>(priority), core);
  if (!thread)
    return RESULT_OUT_OF_MEMORY;
  r[1] = CreateHandle(thread);
  return RESULT_OK;
}

static u32 WaitForOne(u32* r)
{
  const ObjectReference object(r[0]);
  if (!object)
    return RESULT_INVALID_HANDLE;
  return WaitFor(object.Get(), TimeFromNow(GetTime(r[2], r[3])));
}

static u32 WaitForSeveral(u32* r)
{
  const u64 time = TimeFromNow(GetTime(r[0], r[4]));
  const u32* const handles = reinterpret_cast<const u32*>(r[1]);
  const u32 count = r[2];
  const bool all = (r[3] & 0xFF) != 0;
  if (count == 0)
  {
    SleepUntil(time);
    return RESULT_TIMEOUT;
  }
  if (count > MAX_WAIT_OBJECTS)
    return RESULT_OUT_OF_RANGE;
  Object* objects[MAX_WAIT_OBJECTS];
  alignas(ObjectReference) u8 memory[MAX_WAIT_OBJECTS][sizeof(ObjectReference)];
  u32 found = 0;
  for (; found < count; ++found)
  {
    auto* const reference = new (memory[found]) ObjectReference(handles[found]);
    objects[found] = reference->Get();
    if (!objects[found])
      break;
  }
  const u32 result =
      found == count ? WaitFor(objects, count, all, time, &r[1]) : RESULT_INVALID_HANDLE;
  for (u32 i = 0; i < found; ++i)
    reinterpret_cast<ObjectReference*>(memory[i])->~ObjectReference();
  return result;
}

static u32 GetSystemInfo(u32* r)
{
  const u32 type = r[1];
  const u32 parameter = r[2];
  r[1] = 0;
  r[2] = 0;
  switch (type)
  {
  case 0:  // Used memory. The regions are: all, applications, system, basic system.
    if (parameter <= 1)
      r[1] = FCRAM_SIZE - GetFreeMemory();
    return RESULT_OK;
  case 0x10000:  // Luma3DS's version, which means that svcCustomBackdoor works.
    r[1] = 1;
    return RESULT_OK;
  case SYSTEM_INFO_FIRM:
  {
    // 0: whether it's this system. From 1 on: two numbers for each display. 5: how long the FCRAM
    // takes, and how long the extra memory.
    const u32 what = parameter;
    if (what > 5)
      return RESULT_INVALID_ARGUMENT;
    const MemorySpeed speed = GetMemorySpeed();
    const u64 answer = what == 0 ? 1 :
                       what == 5 ? u64{speed.extra} << 32 | speed.main :
                                   DescribeDisplay((what - 1) / 2, (what - 1) % 2);
    r[1] = static_cast<u32>(answer);
    r[2] = static_cast<u32>(answer >> 32);
    return RESULT_OK;
  }
  default:
    return RESULT_INVALID_ARGUMENT;
  }
}

// The counters of events in this core. The numbers of the events are the hardware's own.
static u32 ControlPerformanceCounter(u32* r)
{
  enum Operation : u32
  {
    TURN_ON = 0,
    TURN_OFF = 1,
    GET_VALUE = 2,
    RESET = 5,
    SET_EVENT = 7,
  };
  constexpr u32 CYCLES = 2;  // The third counter. The first two count events.
  constexpr u32 CONTROL_ON = 1;
  constexpr u32 CONTROL_RESET = 6;
  constexpr u32 CONTROL_OVERFLOWS = 0x700;  // Writing 1 clears these.
  const u32 operation = r[0];
  const u32 counter = r[1];
  const u32 event = r[2];
  r[1] = 0;
  r[2] = 0;
  u32 control;
  __asm__ volatile("mrc p15, 0, %0, c15, c12, 0" : "=r"(control));
  control &= ~CONTROL_OVERFLOWS;
  switch (operation)
  {
  case TURN_ON:
    control |= CONTROL_ON;
    break;
  case TURN_OFF:
    control &= ~CONTROL_ON;
    break;
  case RESET:  // Nobody needs fewer than all of them.
    control |= CONTROL_RESET | CONTROL_OVERFLOWS;
    break;
  case SET_EVENT:
  {
    if (counter >= CYCLES)
      return RESULT_INVALID_ARGUMENT;
    const u32 shift = counter == 0 ? 20 : 12;
    control = (control & ~(0xFFu << shift)) | (event & 0xFF) << shift;
    break;
  }
  case GET_VALUE:
    if (counter == 0)
      __asm__ volatile("mrc p15, 0, %0, c15, c12, 2" : "=r"(r[1]));
    else if (counter == 1)
      __asm__ volatile("mrc p15, 0, %0, c15, c12, 3" : "=r"(r[1]));
    else if (counter == CYCLES)
      __asm__ volatile("mrc p15, 0, %0, c15, c12, 1" : "=r"(r[1]));
    return RESULT_OK;
  default:
    return RESULT_NOT_IMPLEMENTED;
  }
  __asm__ volatile("mcr p15, 0, %0, c15, c12, 0" : : "r"(control));
  return RESULT_OK;
}

static u32 GetLimits(const u32* r, bool current)
{
  s64* const values = reinterpret_cast<s64*>(r[0]);
  const u8* const names = reinterpret_cast<const u8*>(r[2]);
  const s32 count = static_cast<s32>(r[3]);
  for (s32 i = 0; i < count; ++i)
  {
    values[i] = 0;
    // (An enumeration of libctru's: one byte each.)
    if (names[i] == LIMIT_MEMORY)
      values[i] = current ? FCRAM_SIZE - GetFreeMemory() : FCRAM_SIZE;
  }
  return RESULT_OK;
}

static u32 MapSharedMemory(const u32* r)
{
  const ObjectReference object(r[0]);
  const SharedMemory* const memory = object.As<SharedMemory>(ObjectType::SharedMemory);
  const u32 address = r[1];
  if (!memory)
    return RESULT_INVALID_HANDLE;
  if (address % PAGE_SIZE != 0 || address < APP_SHARED_START ||
      address + memory->size > APP_SHARED_END)
  {
    return RESULT_INVALID_ADDRESS;
  }
  Map(address, memory->physical_address, memory->size, PERMISSION_READ | PERMISSION_WRITE);
  return RESULT_OK;
}

static u32 UnmapSharedMemory(const u32* r)
{
  const ObjectReference object(r[0]);
  const SharedMemory* const memory = object.As<SharedMemory>(ObjectType::SharedMemory);
  if (!memory)
    return RESULT_INVALID_HANDLE;
  if (r[1] < APP_SHARED_START || r[1] >= APP_SHARED_END)
    return RESULT_INVALID_ADDRESS;
  Unmap(r[1], memory->size);
  return RESULT_OK;
}

[[noreturn]] static void ExitApp()
{
  CloseAllFiles();
  Restart();
}

static u32 RunSyscall(u32 number, Frame* frame)
{
  u32* const r = frame->r;
  switch (number)
  {
  case 0x01:
    return ControlMemory(r);
  case 0x02:  // QueryMemory
  {
    const MemoryRegion region = QueryMemory(r[2]);
    constexpr u32 STATE_FREE = 0;
    constexpr u32 STATE_PRIVATE = 5;
    r[1] = region.start;
    r[2] = region.size;
    r[3] = region.permissions;
    r[4] = region.free ? STATE_FREE : STATE_PRIVATE;
    r[5] = 0;
    return RESULT_OK;
  }
  case 0x03:
    ExitApp();
  case 0x08:
    return CreateThreadForApp(r);
  case 0x09:
    ExitThread();
  case 0x0A:  // SleepThread
  {
    const s64 time = GetTime(r[0], r[1]);
    if (time == 0)
      Yield();
    else
      SleepUntil(TimeFromNow(time));
    return RESULT_OK;
  }
  case 0x0B:  // GetThreadPriority
  {
    const ObjectReference object(r[1]);
    const Thread* const thread = object.As<Thread>(ObjectType::Thread);
    if (!thread)
      return RESULT_INVALID_HANDLE;
    r[1] = static_cast<u32>(thread->priority);
    return RESULT_OK;
  }
  case 0x0C:  // SetThreadPriority
  {
    const ObjectReference object(r[0]);
    Thread* const thread = object.As<Thread>(ObjectType::Thread);
    if (!thread)
      return RESULT_INVALID_HANDLE;
    if (r[1] >= NUM_PRIORITIES)
      return RESULT_OUT_OF_RANGE;
    SchedulerLock lock;
    SetPriority(thread, r[1] < IDLE_PRIORITY ? static_cast<int>(r[1]) : IDLE_PRIORITY - 1);
    return RESULT_OK;
  }
  case 0x13:  // CreateMutex
  {
    Mutex* const mutex = CreateObject<Mutex>(ObjectType::Mutex);
    if ((r[1] & 0xFF) != 0)
      WaitFor(mutex);
    r[1] = CreateHandle(mutex);
    return RESULT_OK;
  }
  case 0x14:  // ReleaseMutex
  {
    const ObjectReference object(r[0]);
    Mutex* const mutex = object.As<Mutex>(ObjectType::Mutex);
    if (!mutex)
      return RESULT_INVALID_HANDLE;
    return ReleaseMutex(mutex) ? RESULT_OK : RESULT_NOT_OWNER;
  }
  case 0x15:  // CreateSemaphore
  {
    Semaphore* const semaphore = CreateObject<Semaphore>(ObjectType::Semaphore);
    semaphore->count = static_cast<s32>(r[1]);
    semaphore->maximum = static_cast<s32>(r[2]);
    r[1] = CreateHandle(semaphore);
    return RESULT_OK;
  }
  case 0x16:  // ReleaseSemaphore
  {
    const ObjectReference object(r[1]);
    Semaphore* const semaphore = object.As<Semaphore>(ObjectType::Semaphore);
    if (!semaphore)
      return RESULT_INVALID_HANDLE;
    s32 old_count;
    const bool released = ReleaseSemaphore(semaphore, static_cast<s32>(r[2]), &old_count);
    r[1] = static_cast<u32>(old_count);
    return released ? RESULT_OK : RESULT_OUT_OF_RANGE;
  }
  case 0x17:  // CreateEvent
  {
    const u32 type = r[1] & 0xFF;
    r[1] = CreateHandle(CreateEvent(type == 0 ? EventType::OneShot :
                                    type == 1 ? EventType::Sticky :
                                                EventType::Pulse));
    return RESULT_OK;
  }
  case 0x18:  // SignalEvent
  case 0x19:  // ClearEvent
  {
    const ObjectReference object(r[0]);
    if (!object.As<Object>(ObjectType::Event))
      return RESULT_INVALID_HANDLE;
    if (number == 0x18)
      Signal(object.Get());
    else
      Clear(object.Get());
    return RESULT_OK;
  }
  case 0x1F:
    return MapSharedMemory(r);
  case 0x20:
    return UnmapSharedMemory(r);
  case 0x21:  // CreateAddressArbiter
    r[1] = CreateHandle(CreateObject<Object>(ObjectType::AddressArbiter));
    return RESULT_OK;
  case 0x22:  // ArbitrateAddress
    return ArbitrateAddress(r[1], r[2] & 0xFF, static_cast<s32>(r[3]),
                            TimeFromNow(GetTime(r[4], r[5])));
  case 0x23:
    return CloseHandle(r[0]) ? RESULT_OK : RESULT_INVALID_HANDLE;
  case 0x24:
    return WaitForOne(r);
  case 0x25:
    return WaitForSeveral(r);
  case 0x27:  // DuplicateHandle
  {
    const ObjectReference object(r[1]);
    if (!object)
      return RESULT_INVALID_HANDLE;
    {
      SchedulerLock lock;
      Reference(object.Get());
    }
    r[1] = CreateHandle(object.Get());
    return RESULT_OK;
  }
  case 0x28:  // GetSystemTick
  {
    const u64 ticks = GetTicks();
    r[1] = static_cast<u32>(ticks >> 32);
    return static_cast<u32>(ticks);
  }
  case 0x2A:
    return GetSystemInfo(r);
  case 0x2D:  // ConnectToPort
    if (std::strcmp(reinterpret_cast<const char*>(r[1]), "srv:") != 0)
      return RESULT_NOT_FOUND;
    r[1] = CreateHandle(CreateSession(HandleServiceManager));
    return RESULT_OK;
  case 0x32:  // SendSyncRequest
  {
    const ObjectReference object(r[0]);
    Session* const session = object.As<Session>(ObjectType::Session);
    if (!session)
      return RESULT_INVALID_HANDLE;
    session->handler(session,
                     reinterpret_cast<u32*>(GetCurrentThread()->context.tls + TLS_COMMAND));
    return RESULT_OK;
  }
  case 0x35:  // GetProcessId
    r[1] = 1;
    return RESULT_OK;
  case 0x37:  // GetThreadId
  {
    const ObjectReference object(r[1]);
    const Thread* const thread = object.As<Thread>(ObjectType::Thread);
    if (!thread)
      return RESULT_INVALID_HANDLE;
    r[1] = thread->id;
    return RESULT_OK;
  }
  case 0x38:  // GetResourceLimit
    r[1] = CreateHandle(CreateObject<Object>(ObjectType::ResourceLimit));
    return RESULT_OK;
  case 0x39:
    return GetLimits(r, false);
  case 0x3A:
    return GetLimits(r, true);
  case 0x3C:  // Break
  {
    u32 stack_and_link[2];
    GetAppStackAndLink(stack_and_link);
    StopApp("Dolphin gave up", frame, stack_and_link[1], stack_and_link[0], r[0], 0);
  }
  case 0x3D:  // OutputDebugString
    return RESULT_OK;
  case 0x3E:
    return ControlPerformanceCounter(r);
  case 0x52:  // InvalidateProcessDataCache
    InvalidateCaches(r[1], r[2]);
    return RESULT_OK;
  case 0x53:  // StoreProcessDataCache
    CleanCaches(r[1], r[2]);
    return RESULT_OK;
  case 0x54:  // FlushProcessDataCache
    CleanAndInvalidateCaches(r[1], r[2]);
    return RESULT_OK;
  case 0x70:  // ControlProcessMemory
    if ((r[4] & OPERATION_MASK) != OPERATION_PROTECT)
      return RESULT_NOT_IMPLEMENTED;
    return Protect(r[1], r[3], r[5]) ? RESULT_OK : RESULT_INVALID_ADDRESS;
  case 0x80:  // CustomBackdoor
    return reinterpret_cast<u32 (*)(u32, u32, u32)>(r[0])(r[1], r[2], r[3]);
  case 0x93:  // InvalidateInstructionCacheRange
    CleanForCode(r[0], r[1]);
    return RESULT_OK;
  case SYSCALL_START_SOUND:
    return StartSound(r[0], r[1], r[2], r[3]) ? RESULT_OK : RESULT_INVALID_ARGUMENT;
  case SYSCALL_STOP_SOUND:
    StopSound();
    return RESULT_OK;
  case SYSCALL_SET_VOLUME:
    SetVolume(r[0]);
    return RESULT_OK;
  case SYSCALL_GET_SOUND_POSITION:
    return GetSoundPosition();
  case SYSCALL_SET_BRIGHTNESS:
    return SetBrightness(r[0], r[1]) ? RESULT_OK : RESULT_INVALID_ARGUMENT;
  case SYSCALL_STILL_RUNS:
    SetTimeOfHang(r[0]);
    return RESULT_OK;
  case SYSCALL_ALLOCATE_CODE:
    if (((r[0] | r[1]) & (PAGE_SIZE - 1)) != 0 || r[1] == 0 || r[0] < APP_START ||
        r[0] >= APP_HEAP_START || r[1] > APP_HEAP_START - r[0])
    {
      return RESULT_INVALID_ADDRESS;
    }
    return AllocateCode(r[0], r[1]) ? RESULT_OK : RESULT_OUT_OF_MEMORY;
  case SYSCALL_MAP_TWICE:
  case SYSCALL_UNMAP_SECOND:
    if (((r[0] | r[1] | r[2]) & (PAGE_SIZE - 1)) != 0 || r[1] == 0)
      return RESULT_INVALID_ADDRESS;
    return (number == SYSCALL_MAP_TWICE ? MapTwice(r[0], r[1], r[2]) : UnmapSecond(r[0], r[1])) ?
               RESULT_OK :
               RESULT_INVALID_ADDRESS;
  default:
    return RESULT_NOT_IMPLEMENTED;
  }
}

extern "C" void HandleSvc(u32 number, Frame* frame)
{
  frame->r[0] = RunSyscall(number, frame);
}
}  // namespace Firm
