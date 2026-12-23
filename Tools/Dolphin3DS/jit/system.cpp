// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// A small Core::System for the JIT test: only the CPU, memory and timing parts exist.
#include "Core/System.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <sys/mman.h>

#include "Common/CTR/CTRMemory.h"
#include "Common/CTR/CpuProfile.h"
#include "Common/FPURoundMode.h"
#include "Common/HookableEvent.h"
#include "Common/Timer.h"
#include "Core/AchievementManager.h"
#include "Core/Config/MainSettings.h"
#include "Core/ConfigManager.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HLE/HLE.h"
#include "Core/HW/CPU.h"
#include "Core/HW/GPFifo.h"
#include "Core/HW/Memmap.h"
#include "Core/HW/ProcessorInterface.h"
#include "Core/HW/SystemTimers.h"
#include "Core/Host.h"
#include "Core/PowerPC/DrawCode/Skipper.h"
#include "Core/PowerPC/Interpreter/Interpreter.h"
#include "Core/PowerPC/JitArm11/JitArm11Memory.h"
#include "Core/PowerPC/JitInterface.h"
#include "Core/PowerPC/PowerPC.h"
#include "VideoCommon/CommandProcessor.h"
#include "VideoCommon/Fifo.h"
#include "VideoCommon/VideoEvents.h"
#include "harness.h"

namespace Core
{
struct System::Impl
{
  explicit Impl(System& system)
      : m_core_timing(system), m_cpu(system), m_memory(system), m_power_pc(system),
        m_mmu(system, m_memory, m_power_pc), m_system_timers(system),
        m_interpreter(system, m_power_pc.GetPPCState(), m_mmu, m_power_pc.GetBranchWatch(),
                      m_power_pc.GetSymbolDB()),
        m_jit_interface(system)
  {
  }
  VideoEvents m_video_events;
  CoreTiming::CoreTimingManager m_core_timing;
  CPU::CPUManager m_cpu;
  Memory::MemoryManager m_memory;
  PowerPC::PowerPCManager m_power_pc;
  PowerPC::MMU m_mmu;
  SystemTimers::SystemTimersManager m_system_timers;
  Interpreter m_interpreter;
  JitInterface m_jit_interface;
};
System::System() : m_impl{std::make_unique<Impl>(*this)}
{
}
System::~System() = default;
void System::Initialize()
{
}
CPU::CPUManager& System::GetCPU() const
{
  return m_impl->m_cpu;
}
CoreTiming::CoreTimingManager& System::GetCoreTiming() const
{
  return m_impl->m_core_timing;
}
Interpreter& System::GetInterpreter() const
{
  return m_impl->m_interpreter;
}
JitInterface& System::GetJitInterface() const
{
  return m_impl->m_jit_interface;
}
Memory::MemoryManager& System::GetMemory() const
{
  return m_impl->m_memory;
}
PowerPC::MMU& System::GetMMU() const
{
  return m_impl->m_mmu;
}
PowerPC::PowerPCManager& System::GetPowerPC() const
{
  return m_impl->m_power_pc;
}
PowerPC::PowerPCState& System::GetPPCState() const
{
  return m_impl->m_power_pc.GetPPCState();
}
PPCSymbolDB& System::GetPPCSymbolDB() const
{
  return m_impl->m_power_pc.GetSymbolDB();
}
SystemTimers::SystemTimersManager& System::GetSystemTimers() const
{
  return m_impl->m_system_timers;
}
VideoEvents& System::GetVideoEvents() const
{
  return m_impl->m_video_events;
}
// Only used to raise the interrupt of a write to uncached memory that isn't a whole word.
ProcessorInterface::ProcessorInterfaceManager& System::GetProcessorInterface() const
{
  alignas(16) static unsigned char storage[4096];
  return *reinterpret_cast<ProcessorInterface::ProcessorInterfaceManager*>(storage);
}

bool IsRunning(Core::System&)
{
  return true;
}
bool IsRunningOrStarting(Core::System&)
{
  return true;
}
bool IsCPUThread()
{
  return true;
}
bool IsGPUThread()
{
  return false;
}
bool IsHostThread()
{
  return false;
}
State GetState(Core::System&)
{
  return State::Running;
}
CPUThreadGuard::CPUThreadGuard(Core::System& system) : m_system(system), m_was_cpu_thread(true)
{
}
CPUThreadGuard::~CPUThreadGuard() = default;
bool GetIsThrottlerTempDisabled()
{
  return true;
}
void DisplayMessage(std::string message, int)
{
  fprintf(stderr, "OSD: %s\n", message.c_str());
}
void OnConfigChanged()
{
}
Common::EventHook AddOnStateChangedCallback(StateChangedCallbackFunc)
{
  return {};
}
}  // namespace Core

// --- Time ---

u32 g_ticks_per_second = 729'000'000;
double g_us_per_tick = 1e6 / g_ticks_per_second;

namespace Common
{
u64 Timer::NowUs()
{
  const u64 ticks = Core::System::GetInstance().GetCoreTiming().GetTicks();
  return static_cast<u64>(static_cast<double>(ticks) * g_us_per_tick);
}
u64 Timer::NowMs()
{
  return NowUs() / 1000;
}
SteadyAwakeClock::time_point SteadyAwakeClock::now()
{
  return time_point{std::chrono::microseconds{Timer::NowUs()}};
}
PrecisionTimer::PrecisionTimer() = default;
PrecisionTimer::~PrecisionTimer() = default;
}  // namespace Common

// The time base and decrementer aren't part of the comparison: simple versions.
namespace SystemTimers
{
SystemTimersManager::SystemTimersManager(Core::System& system) : m_system(system)
{
}
SystemTimersManager::~SystemTimersManager() = default;
u32 SystemTimersManager::GetTicksPerSecond() const
{
  return g_ticks_per_second;
}
void SystemTimersManager::DecrementerSet()
{
}
u32 SystemTimersManager::GetFakeDecrementer() const
{
  return 0x12345678;
}
void SystemTimersManager::TimeBaseSet()
{
  if (TIMER_RATIO != 12)
    return;
  auto& core_timing = m_system.GetCoreTiming();
  core_timing.SetFakeTBStartTicks(core_timing.GetTicks());
  core_timing.SetFakeTBStartValue(m_system.GetPowerPC().ReadFullTimeBaseValue());
}
u64 SystemTimersManager::GetFakeTimeBase() const
{
  if (TIMER_RATIO != 12)
    return 0x0000000123456789ull;
  const auto& core_timing = m_system.GetCoreTiming();
  return core_timing.GetFakeTBStartValue() +
         (core_timing.GetTicks() - core_timing.GetFakeTBStartTicks()) / 12;
}
}  // namespace SystemTimers

namespace ProcessorInterface
{
void ProcessorInterfaceManager::SetInterrupt(u32, bool)
{
}
}  // namespace ProcessorInterface

namespace HLE
{
std::map<u32, HookFunction> g_test_hooks;
std::map<u32, HookType> g_test_hook_types;
bool HasHook(u32 address, u32 size)
{
  auto it = g_test_hooks.lower_bound(address);
  return it != g_test_hooks.end() && it->first - address < size;
}
TryReplaceFunctionResult TryReplaceFunction(PPCSymbolDB&, u32 address, PowerPC::CoreMode)
{
  auto it = g_test_hooks.find(address);
  if (it == g_test_hooks.end())
    return {};
  return {g_test_hook_types[address], address};
}
void Execute(const Core::CPUThreadGuard& guard, u32, u32 hook_index)
{
  g_test_hooks[hook_index](guard);
}
void ExecuteFromJIT(u32 pc, u32 hook_index, Core::System& system)
{
  Execute(Core::CPUThreadGuard{system}, pc, hook_index);
}
u32 GetHookByAddress(u32 a)
{
  auto it = g_test_hooks.find(a);
  return it == g_test_hooks.end() ? 0 : a;
}
// (The only hook with a name in the test is DrawCode::FRAME_END_HOOK.)
void Patch(Core::System& system, u32 address, std::string_view)
{
  g_test_hooks[address] = DrawCode::OnFrameEndHook;
  g_test_hook_types[address] = HookType::Start;
  system.GetJitInterface().InvalidateICacheLine(address);
}
u32 UnPatch(Core::System& system, std::string_view)
{
  return u32(std::erase_if(g_test_hooks, [&](const auto& hook) {
    if (hook.second != DrawCode::OnFrameEndHook)
      return false;
    system.GetJitInterface().InvalidateICacheLine(hook.first);
    return true;
  }));
}
}  // namespace HLE

void Host_JitCacheInvalidation()
{
}
void Host_JitProfileDataWiped()
{
}
void Host_UpdateDisasmDialog()
{
}
void Host_PPCSymbolsChanged()
{
}
void Host_PPCBreakpointsChanged()
{
}

namespace Common::FPU
{
void SetSIMDMode(RoundMode, bool)
{
}
void SaveSIMDState()
{
}
void LoadSIMDState()
{
}
void LoadDefaultSIMDState()
{
}
}  // namespace Common::FPU

namespace Common::CTR
{
void* AllocateLargeBlock(size_t size)
{
  // The emulated memory goes where it is on the console.
  static bool first = true;
  void* const wanted = first && !getenv("ODDMEM") ? (void*)0x14FC0000 : nullptr;
  first = false;
  void* p = mmap(wanted, size, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS | (wanted ? MAP_FIXED_NOREPLACE : 0), -1, 0);
  return p == MAP_FAILED ? nullptr : p;
}
bool FreeLargeBlock(void*)
{
  return true;
}
size_t GetFreeAppMemory()
{
  return g_free_memory;
}
}  // namespace Common::CTR

// SConfig's constructor would drag in most of Dolphin; the JIT reads two bools of it.
namespace
{
alignas(16) unsigned char s_sconfig[sizeof(SConfig)];
}
SConfig* SConfig::m_Instance = reinterpret_cast<SConfig*>(s_sconfig);

#include "AudioCommon/AudioCommon.h"
#include "Common/Version.h"
#include "Core/Config/DefaultLocale.h"
#include "VideoCommon/VideoBackendBase.h"
std::string VideoBackendBase::GetDefaultBackendConfigName()
{
  return "";
}
namespace Config
{
DiscIO::Region GetDefaultRegion()
{
  return {};
}
}  // namespace Config
namespace Common
{
const std::string& GetScmUpdateTrackStr()
{
  static std::string s;
  return s;
}
}  // namespace Common
namespace AudioCommon
{
std::string GetDefaultSoundBackend()
{
  return "";
}
DPL2Quality GetDefaultDPL2Quality()
{
  return {};
}
}  // namespace AudioCommon

#include <vector>
#include "Core/HW/GPFifo.h"
#include "Core/MachineContext.h"
#include "Core/MemTools.h"
#include "Core/PowerPC/GDBStub.h"
namespace EMM
{
bool IsExceptionHandlerSupported()
{
  return false;
}
}  // namespace EMM
namespace GDBStub
{
bool IsActive()
{
  return false;
}
}  // namespace GDBStub
namespace Core
{
bool WantsDeterminism()
{
  return false;
}
}  // namespace Core
// The write-gather pipe: what would go to the GPU is recorded. As in GPFifo.cpp, the data is
// written to a buffer or to its place in the FIFO, which is somewhere else after each batch.
std::vector<unsigned char> g_gather;
unsigned g_gather_overflows = 0;
alignas(GPFifo::GATHER_PIPE_SIZE) decltype(g_test_fifo) g_test_fifo;
alignas(GPFifo::GPFifoManager) static unsigned char s_gpfifo[sizeof(GPFifo::GPFifoManager)];
GPFifo::GPFifoManager& Core::System::GetGPFifo() const
{
  return *reinterpret_cast<GPFifo::GPFifoManager*>(s_gpfifo);
}
namespace GPFifo
{
size_t GPFifoManager::GetGatherPipeCount()
{
  const auto& ppc_state = Core::System::GetInstance().GetPPCState();
  return ppc_state.gather_pipe_ptr - ppc_state.gather_pipe_base_ptr;
}
void GPFifoManager::SetGatherPipe(u8* base, size_t size)
{
  auto& ppc_state = Core::System::GetInstance().GetPPCState();
  ppc_state.gather_pipe_ptr = base + size;
  ppc_state.gather_pipe_base_ptr = base;
  ppc_state.gather_pipe_limit = base + GATHER_PIPE_BATCH_SIZE;
}
u8* GPFifoManager::FindPlaceInFifo()
{
  static u32 s_batches = 0;
  ++s_batches;
  return s_batches % 4 == 0 ? nullptr : &g_test_fifo[s_batches * 0x1A60 % TEST_FIFO_SIZE];
}
void GPFifoManager::Init()
{
  SetGatherPipe(m_gather_pipe, 0);
}
void GPFifoManager::ResetGatherPipe()
{
  SetGatherPipe(m_gather_pipe, 0);
}
void GPFifoManager::LeaveFifo()
{
  FastCheckGatherPipe();
  const size_t count = GetGatherPipeCount();
  memmove(m_gather_pipe, Core::System::GetInstance().GetPPCState().gather_pipe_base_ptr, count);
  SetGatherPipe(m_gather_pipe, count);
}
bool GPFifoManager::IsBNE() const
{
  return false;
}
void GPFifoManager::UpdateGatherPipe()
{
  const u8* const data = Core::System::GetInstance().GetPPCState().gather_pipe_base_ptr;
  size_t count = GetGatherPipeCount(), done = 0;
  if (count > sizeof(m_gather_pipe))
    ++g_gather_overflows;
  for (; count - done >= GATHER_PIPE_SIZE; done += GATHER_PIPE_SIZE)
    g_gather.insert(g_gather.end(), data + done, data + done + GATHER_PIPE_SIZE);
  u8* const place = FindPlaceInFifo();
  u8* const next = place ? place : m_gather_pipe;
  memmove(next, data + done, count - done);
  SetGatherPipe(next, count - done);
}
void GPFifoManager::FastCheckGatherPipe()
{
  if (GetGatherPipeCount() >= GATHER_PIPE_SIZE)
    UpdateGatherPipe();
}
void GPFifoManager::Write8(u8 v)
{
  auto& pointer = Core::System::GetInstance().GetPPCState().gather_pipe_ptr;
  *pointer = v;
  pointer += 1;
  if (GetGatherPipeCount() >= GATHER_PIPE_BATCH_SIZE)
    UpdateGatherPipe();
}
void GPFifoManager::Write16(u16 v)
{
  Write8(v >> 8);
  Write8(v);
}
void GPFifoManager::Write32(u32 v)
{
  Write16(v >> 16);
  Write16(v);
}
void GPFifoManager::Write64(u64 v)
{
  Write32(v >> 32);
  Write32(v);
}
void UpdateGatherPipe(GPFifoManager& m)
{
  m.UpdateGatherPipe();
}
void FastCheckGatherPipe(GPFifoManager& m)
{
  m.FastCheckGatherPipe();
}
}  // namespace GPFifo

alignas(16) static unsigned char s_fifo[sizeof(Fifo::FifoManager)];
Fifo::FifoManager& Core::System::GetFifo() const
{
  return *reinterpret_cast<Fifo::FifoManager*>(s_fifo);
}
namespace Fifo
{
void FifoManager::FlushGpu(FrameSkip::CpuWait)
{
  if (g_flush_gpu)
    g_flush_gpu();
}
void FifoManager::OnIdle()
{
}
}  // namespace Fifo

// All of the game's commands go to the GPU.
CommandProcessor::CommandProcessorManager& Core::System::GetCommandProcessor() const
{
  alignas(16) static unsigned char s_manager[sizeof(CommandProcessor::CommandProcessorManager)];
  static void* const s_filled = memset(s_manager, 0xFF, sizeof s_manager);
  return *static_cast<CommandProcessor::CommandProcessorManager*>(s_filled);
}

// Few PCs have 32-bit libraries for these. This doesn't make anything smaller, but the result can
// be read like any other.
#include <mbedtls/base64.h>
#include <zlib.h>
uLong crc32_z(uLong crc, const Bytef* data, size_t size)
{
  static const std::array<u32, 256> s_table = [] {
    std::array<u32, 256> table;
    for (u32 i = 0; i < table.size(); ++i)
    {
      table[i] = i;
      for (u32 bit = 0; bit < 8; ++bit)
        table[i] = table[i] >> 1 ^ (table[i] & 1 ? 0xEDB88320 : 0);
    }
    return table;
  }();
  if (!data)
    return 0;
  crc = ~crc;
  for (; size != 0; --size)
    crc = crc >> 8 ^ s_table[(crc ^ *data++) & 0xFF];
  return ~crc;
}
uLong compressBound(uLong size)
{
  return size + (size / 0xFFFF + 1) * 5 + 6;
}
int compress2(Bytef* out, uLongf* out_size, const Bytef* in, uLong size, int)
{
  Bytef* const start = out;
  *out++ = 0x78;
  *out++ = 0x01;
  u32 a = 1, b = 0;
  for (uLong i = 0; i < size; ++i)
  {
    a = (a + in[i]) % 65521;
    b = (b + a) % 65521;
  }
  do
  {
    const u32 length = std::min<uLong>(size, 0xFFFF);
    size -= length;
    for (const u32 value : {u32(size == 0), length, length >> 8, ~length, ~length >> 8})
      *out++ = Bytef(value);
    memcpy(out, in, length);
    out += length;
    in += length;
  } while (size != 0);
  for (const u32 value : {b >> 8, b, a >> 8, a})
    *out++ = Bytef(value);
  *out_size = out - start;
  return Z_OK;
}
int mbedtls_base64_encode(unsigned char* out, size_t, size_t* length, const unsigned char* in,
                          size_t size)
{
  static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  *length = 0;
  for (size_t i = 0; i < size; i += 3)
  {
    const size_t rest = size - i;
    const u32 bits = in[i] << 16 | (rest > 1 ? in[i + 1] << 8 : 0) | (rest > 2 ? in[i + 2] : 0);
    for (u32 k = 0; k < 4; ++k)
      out[(*length)++] = k > rest ? '=' : digits[bits >> (18 - 6 * k) & 0x3F];
  }
  return 0;
}

#include "Core/HW/DVD/DVDThread.h"
alignas(16) static unsigned char s_dvd_thread[sizeof(DVD::DVDThread)];
DVD::DVDThread& Core::System::GetDVDThread() const
{
  return *reinterpret_cast<DVD::DVDThread*>(s_dvd_thread);
}
namespace DVD
{
void DVDThread::WaitForLateRead()
{
}
}  // namespace DVD
