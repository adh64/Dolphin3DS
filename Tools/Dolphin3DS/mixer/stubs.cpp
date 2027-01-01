// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// What the DSP HLE needs of the rest of Dolphin, for the test of mixing beside the emulated CPU.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "Common/ChunkFile.h"
#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Common/Hash.h"
#include "Common/IOFile.h"
#include "Common/Logging/Log.h"
#include "Common/MsgHandler.h"
#include "Common/Swap.h"
#include "Common/Thread.h"
#define private public
#include "Core/CoreTiming.h"
#include "Core/HW/DSP.h"
#include "Core/HW/Memmap.h"
#include "Core/HW/SystemTimers.h"
#undef private
#include "Common/CTR/Cores.h"
#include "Core/Config/MainSettings.h"
#include "Core/Core.h"
#include "Core/DSPEmulator.h"
#include "Core/DolphinAnalytics.h"
#include "Core/System.h"
#include "test.h"

template <typename T>
static T& Storage()
{
  alignas(64) static unsigned char storage[sizeof(T)];
  return *reinterpret_cast<T*>(storage);
}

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
  return Storage<CoreTiming::CoreTimingManager>();
}
SystemTimers::SystemTimersManager& System::GetSystemTimers() const
{
  return Storage<SystemTimers::SystemTimersManager>();
}
Memory::MemoryManager& System::GetMemory() const
{
  return Storage<Memory::MemoryManager>();
}
DSP::DSPManager& System::GetDSP() const
{
  return Storage<DSP::DSPManager>();
}
void DisplayMessage(std::string message, int)
{
  std::printf("message: %s\n", message.c_str());
}
}  // namespace Core

u8 g_ram[RAM_SIZE];
u8 g_aram[ARAM_BYTES];
bool g_with_thread = false;
bool g_in_step = false;
u32 g_errors = 0;
u32 g_interrupts = 0;
u32 g_boot_crc = 0;
std::atomic<bool> g_hold_work = false;
std::thread::id g_cpu_thread;

namespace Memory
{
static bool InRam(u32 address, size_t size)
{
  return (address & 0x3FFFFFFF) + size <= RAM_SIZE;
}
u8* MemoryManager::GetPointerForRange(u32 address, size_t size) const
{
  for (int i = 0; g_hold_work && std::this_thread::get_id() != g_cpu_thread; ++i)
  {
    std::this_thread::sleep_for(std::chrono::microseconds(50));
    if (i == 20000 && g_hold_work.exchange(false))
    {
      std::printf("The game waited for the work too early.\n");
      ++g_errors;
    }
  }
  if (!InRam(address, size))
  {
    std::printf("bad range %08x %zx\n", address, size);
    ++g_errors;
    static u8 dummy[1 << 20];
    return dummy;
  }
  return g_ram + (address & 0x3FFFFFFF);
}
void MemoryManager::CopyFromEmu(void* data, u32 address, size_t size) const
{
  std::memcpy(data, GetPointerForRange(address, size), size);
}
void MemoryManager::CopyToEmu(u32 address, const void* data, size_t size)
{
  std::memcpy(GetPointerForRange(address, size), data, size);
}
u16 MemoryManager::Read_U16(u32 address) const
{
  u16 v;
  CopyFromEmu(&v, address, 2);
  return Common::swap16(v);
}
u32 MemoryManager::Read_U32(u32 address) const
{
  u32 v;
  CopyFromEmu(&v, address, 4);
  return Common::swap32(v);
}
void MemoryManager::Write_U16(u16 value, u32 address)
{
  value = Common::swap16(value);
  CopyToEmu(address, &value, 2);
}
void MemoryManager::Write_U32(u32 value, u32 address)
{
  value = Common::swap32(value);
  CopyToEmu(address, &value, 4);
}
}  // namespace Memory

namespace DSP
{
u8 DSPManager::ReadARAM(u32 address) const
{
  return g_aram[address % ARAM_BYTES];
}
void DSPManager::WriteARAM(u8 value, u32 address)
{
  g_aram[address % ARAM_BYTES] = value;
}
u8* DSPManager::GetARAMPtr() const
{
  return g_aram;
}
const u8* DSPManager::GetARAMRange(u32 address, u32 size) const
{
  const u32 offset = address % ARAM_BYTES;
  return offset + size <= ARAM_BYTES ? g_aram + offset : nullptr;
}
}  // namespace DSP

// The emulated time.
struct QueuedEvent
{
  s64 time;
  u64 order;
  CoreTiming::EventType* type;
  u64 userdata;
};
static std::vector<QueuedEvent> s_queue;
static std::vector<std::unique_ptr<CoreTiming::EventType>> s_types;
static std::vector<std::unique_ptr<std::string>> s_names;
static s64 s_now = 0;
static u64 s_order = 0;
static CoreTiming::EventType s_interrupt_event;
static CoreTiming::EventType s_dsp_event;
static DSPEmulator* s_updated_dsp = nullptr;

s64 Now()
{
  return s_now;
}
size_t EventsLeft()
{
  return s_queue.size();
}
void ResetTime()
{
  s_queue.clear();
  s_types.clear();
  s_names.clear();
  s_now = 0;
  s_order = 0;
  s_interrupt_event.callback = [](Core::System&, u64, s64) { ++g_interrupts; };
  s_updated_dsp = nullptr;
  s_dsp_event.callback = [](Core::System&, u64, s64) {
    s_updated_dsp->DSP_Update(0);
    s_queue.push_back({s_now + s_updated_dsp->DSP_UpdateRate(), s_order++, &s_dsp_event, 0});
  };
}
static void ScheduleDSP(s64 time)
{
  std::erase_if(s_queue, [](const QueuedEvent& e) { return e.type == &s_dsp_event; });
  if (s_updated_dsp)
    s_queue.push_back({time, s_order++, &s_dsp_event, 0});
}
void SetUpdatedDSP(DSPEmulator* dsp)
{
  s_updated_dsp = dsp;
  ScheduleDSP(s_now);
}
void Advance(s64 ticks)
{
  const s64 until = s_now + ticks;
  while (true)
  {
    const auto next = std::min_element(
        s_queue.begin(), s_queue.end(), [](const QueuedEvent& a, const QueuedEvent& b) {
          return a.time != b.time ? a.time < b.time : a.order < b.order;
        });
    if (next == s_queue.end() || next->time > until)
      break;
    const QueuedEvent event = *next;
    s_queue.erase(next);
    s_now = std::max(s_now, event.time);
    event.type->callback(Core::System::GetInstance(), event.userdata, 0);
  }
  s_now = until;
}
namespace CoreTiming
{
EventType* CoreTimingManager::RegisterEvent(const std::string& name, TimedCallback callback)
{
  s_names.push_back(std::make_unique<std::string>(name));
  s_types.push_back(std::make_unique<EventType>());
  s_types.back()->callback = std::move(callback);
  s_types.back()->name = s_names.back().get();
  return s_types.back().get();
}
void CoreTimingManager::ScheduleEvent(s64 cycles, EventType* type, u64 userdata, FromThread)
{
  s_queue.push_back({s_now + cycles, s_order++, type, userdata});
}
void CoreTimingManager::RemoveEvent(EventType* type)
{
  std::erase_if(s_queue, [&](const QueuedEvent& e) { return e.type == type; });
}
void CoreTimingManager::ForceExceptionCheck(s64)
{
}
u64 CoreTimingManager::GetTicks() const
{
  return s_now;
}
}  // namespace CoreTiming
void DSP::DSPManager::GenerateDSPInterruptFromDSPEmu(DSPInterruptType, int cycles)
{
  s_queue.push_back({s_now + cycles, s_order++, &s_interrupt_event, 0});
}

namespace SystemTimers
{
u32 SystemTimersManager::GetTicksPerSecond() const
{
  return 486000000;
}
u64 SystemTimersManager::GetFakeTimeBase() const
{
  return s_now / 12;
}
void SystemTimersManager::RescheduleDSP(u64 ticks)
{
  ScheduleDSP(ticks);
}
}  // namespace SystemTimers

namespace Common
{
namespace CTR
{
int GetHelperCore()
{
  return g_with_thread ? 3 : USUAL_CORE;
}

void ExpectSoundThread()
{
}
}  // namespace CTR
void SetCurrentThreadName(const char*)
{
}
u32 HashEctor(const u8*, size_t)
{
  return g_boot_crc;
}
u32 HashAdler32(const u8*, size_t)
{
  return 1;
}
bool MsgAlertFmtImpl(bool, MsgType, Log::LogType, const char* file, int line,
                     fmt::string_view format, const fmt::format_args& args)
{
  std::printf("%s:%d alert: %s\n", file, line, fmt::vformat(format, args).c_str());
  ++g_errors;
  return true;
}
namespace Log
{
void GenericLogFmtImpl(LogLevel level, LogType, const char* file, int line, fmt::string_view format,
                       const fmt::format_args& args)
{
  if (level <= LogLevel::LERROR || std::getenv("LOG"))
    std::printf("%s:%d %s\n", file, line, fmt::vformat(format, args).c_str());
}
}  // namespace Log
}  // namespace Common
namespace File
{
const std::string& GetUserPath(unsigned int)
{
  static const std::string path = "/tmp/none/";
  return path;
}
const std::string& GetSysDirectory()
{
  static const std::string path = SYS_DIRECTORY;
  return path;
}
u64 GetSize(const std::string& path)
{
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f)
    return 0;
  std::fseek(f, 0, SEEK_END);
  const u64 size = std::ftell(f);
  std::fclose(f);
  return size;
}
}  // namespace File

#include "Core/DSP/DSPCodeUtil.h"
DSPEmulator::~DSPEmulator() = default;
namespace DSP
{
bool DumpDSPCode(const u8*, size_t, u32)
{
  return true;
}
u32 DSPManager::GetARAMSize() const
{
  return ARAM_BYTES;
}
}  // namespace DSP
DolphinAnalytics& DolphinAnalytics::Instance()
{
  return Storage<DolphinAnalytics>();
}
void DolphinAnalytics::ReportGameQuirk(GameQuirk)
{
}
u32 Memory::MemoryManager::Read_U32_Swap(u32 address) const
{
  u32 v;
  CopyFromEmu(&v, address, 4);
  return v;
}
namespace Common
{
std::string GetStringT(const char* s)
{
  return s;
}
}  // namespace Common
namespace Config
{
const Info<bool> MAIN_DUMP_UCODE{{System::Main, "Core", "DumpUCode"}, false};
const Info<bool> MAIN_GAME_AHEAD_OF_VIDEO{{System::Main, "Core", "GameAheadOfVideo"}, true};
u64 GetConfigVersion()
{
  // Each time, so that nothing remembers a value.
  static u64 s_version = 0;
  return ++s_version;
}
std::optional<std::string> GetAsString(const Location& location)
{
  if (location.key == "GameAheadOfVideo" && g_in_step)
    return "False";
  return std::nullopt;
}
}  // namespace Config
bool TryParse(const std::string& text, bool* value)
{
  *value = text == "True";
  return true;
}
