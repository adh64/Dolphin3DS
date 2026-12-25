// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "disc/console.h"

#include <list>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <utility>

#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HW/DVD/FileMonitor.h"
#include "Core/HW/Memmap.h"
#include "Core/HW/SystemTimers.h"
#include "Core/System.h"

namespace Console
{
DVD::DVDThread* g_dvd_thread = nullptr;
std::function<void(DVD::ReplyType, DVD::DIInterruptType, std::span<const u8>)> g_on_reply;
std::function<void(u32 address, std::span<const u8> data)> g_on_copy;

static const std::thread::id s_cpu_thread = std::this_thread::get_id();

static s64 s_time = 0;
static std::list<CoreTiming::EventType> s_event_types;
static std::multimap<s64, std::pair<CoreTiming::EventType*, u64>> s_events;

bool RunNextEvent()
{
  if (s_events.empty())
    return false;
  const auto [time, event] = *s_events.begin();
  s_events.erase(s_events.begin());
  s_time = time;
  event.first->callback(Core::System::GetInstance(), event.second, 0);
  return true;
}

void ForgetEvents()
{
  s_events.clear();
  s_event_types.clear();
}

// (These are never used as such, only to call the functions below.)
template <typename T>
static T& Storage()
{
  alignas(64) static unsigned char storage[sizeof(T)];
  return *reinterpret_cast<T*>(storage);
}
}  // namespace Console

namespace Core
{
struct System::Impl
{
};
System::System() : m_impl{std::make_unique<Impl>()}
{
}
System::~System() = default;
CoreTiming::CoreTimingManager& System::GetCoreTiming() const
{
  return Console::Storage<CoreTiming::CoreTimingManager>();
}
DVD::DVDInterface& System::GetDVDInterface() const
{
  return Console::Storage<DVD::DVDInterface>();
}
DVD::DVDThread& System::GetDVDThread() const
{
  return *Console::g_dvd_thread;
}
Memory::MemoryManager& System::GetMemory() const
{
  return Console::Storage<Memory::MemoryManager>();
}
SystemTimers::SystemTimersManager& System::GetSystemTimers() const
{
  return Console::Storage<SystemTimers::SystemTimersManager>();
}
bool IsCPUThread()
{
  return std::this_thread::get_id() == Console::s_cpu_thread;
}
}  // namespace Core

namespace CoreTiming
{
EventType* CoreTimingManager::RegisterEvent(const std::string&, TimedCallback callback)
{
  return &Console::s_event_types.emplace_back(std::move(callback), nullptr);
}
void CoreTimingManager::ScheduleEvent(s64 cycles_into_future, EventType* event_type, u64 userdata,
                                      FromThread)
{
  Console::s_events.emplace(Console::s_time + cycles_into_future, std::pair(event_type, userdata));
}
u64 CoreTimingManager::GetTicks() const
{
  return Console::s_time;
}
}  // namespace CoreTiming

namespace SystemTimers
{
u32 SystemTimersManager::GetTicksPerSecond() const
{
  return 729'000'000;
}
}  // namespace SystemTimers

namespace Memory
{
void MemoryManager::CopyToEmu(u32 address, const void* data, size_t size)
{
  Console::g_on_copy(address, {static_cast<const u8*>(data), size});
}
}  // namespace Memory

namespace DVD
{
void DVDInterface::FinishExecutingCommand(ReplyType reply_type, DIInterruptType interrupt_type, s64,
                                          std::span<const u8> data)
{
  Console::g_on_reply(reply_type, interrupt_type, data);
}
void DVDInterface::SetDriveError(DriveError)
{
}
}  // namespace DVD

namespace FileMonitor
{
FileLogger::FileLogger() = default;
FileLogger::~FileLogger() = default;
void FileLogger::Log(const DiscIO::Volume&, const DiscIO::Partition&, u64)
{
}
}  // namespace FileMonitor
