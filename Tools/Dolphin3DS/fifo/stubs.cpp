// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// What GPFifo.cpp, CommandProcessor.cpp and ProcessorInterface.cpp need of the rest of Dolphin, for
// the gather pipe test.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>

#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HW/GPFifo.h"
#include "Core/HW/Memmap.h"
#include "Core/HW/ProcessorInterface.h"
#include "Core/HW/SystemTimers.h"
#include "Core/HW/VideoInterface.h"
#include "Core/PowerPC/JitInterface.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/System.h"
#include "VideoCommon/CommandProcessor.h"
#include "VideoCommon/Fifo.h"
#include "VideoCommon/PixelEngine.h"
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
  explicit Impl(System& system)
      : m_processor_interface(system), m_command_processor(system), m_gp_fifo(system)
  {
  }
  ProcessorInterface::ProcessorInterfaceManager m_processor_interface;
  CommandProcessor::CommandProcessorManager m_command_processor;
  GPFifo::GPFifoManager m_gp_fifo;
};
System::System() : m_impl{std::make_unique<Impl>(*this)}
{
}
System::~System() = default;
void System::Initialize()
{
  m_separate_cpu_and_gpu_threads = true;
}
CoreTiming::CoreTimingManager& System::GetCoreTiming() const
{
  return Storage<CoreTiming::CoreTimingManager>();
}
ProcessorInterface::ProcessorInterfaceManager& System::GetProcessorInterface() const
{
  return m_impl->m_processor_interface;
}
CommandProcessor::CommandProcessorManager& System::GetCommandProcessor() const
{
  return m_impl->m_command_processor;
}
GPFifo::GPFifoManager& System::GetGPFifo() const
{
  return m_impl->m_gp_fifo;
}
PowerPC::PowerPCManager& System::GetPowerPC() const
{
  return Storage<PowerPC::PowerPCManager>();
}
PowerPC::PowerPCState& System::GetPPCState() const
{
  return GetPowerPC().GetPPCState();
}
Memory::MemoryManager& System::GetMemory() const
{
  return Storage<Memory::MemoryManager>();
}
Fifo::FifoManager& System::GetFifo() const
{
  return Storage<Fifo::FifoManager>();
}
PixelEngine::PixelEngineManager& System::GetPixelEngine() const
{
  return Storage<PixelEngine::PixelEngineManager>();
}
JitInterface& System::GetJitInterface() const
{
  return Storage<JitInterface>();
}
bool IsCPUThread()
{
  return true;
}
bool IsGPUThread()
{
  return false;
}
}  // namespace Core

u8 g_ram[RAM_SIZE];
u32 g_flushes, g_runs, g_checks;
namespace Memory
{
void MemoryManager::CopyToEmu(u32 address, const void* data, size_t size)
{
  if (address >= RAM_SIZE || size > RAM_SIZE - address)
  {
    printf("outside of RAM: %x %zx\n", address, size);
    exit(1);
  }
  memcpy(g_ram + address, data, size);
}
u8* MemoryManager::GetPointerForRange(u32 address, size_t size) const
{
  if (address >= RAM_SIZE || size > RAM_SIZE - address)
  {
    printf("outside of RAM: %x %zx\n", address, size);
    exit(1);
  }
  return g_ram + address;
}
}  // namespace Memory
namespace Fifo
{
void FifoManager::RunGpu()
{
  ++g_runs;
}
void FifoManager::FlushGpu(FrameSkip::CpuWait)
{
  ++g_flushes;
  ConsumeAll();
}
void FifoManager::SyncGPUForRegisterAccess(RegisterAccess)
{
}
void FifoManager::OnBreakpoint()
{
}
void FifoManager::WaitUntilReadsStop()
{
}
void FifoManager::CatchUp()
{
}
void FifoManager::ResetVideoBuffer()
{
}
}  // namespace Fifo
void PixelEngine::PixelEngineManager::ForgetEarlyFinish()
{
}
namespace CoreTiming
{
void CoreTimingManager::ForceExceptionCheck(s64)
{
  ++g_checks;
}
void CoreTimingManager::ScheduleEvent(s64, EventType*, u64, FromThread)
{
}
EventType* CoreTimingManager::RegisterEvent(const std::string&, TimedCallback)
{
  return nullptr;
}
}  // namespace CoreTiming
void JitInterface::CompileExceptionCheck(ExceptionType)
{
}
