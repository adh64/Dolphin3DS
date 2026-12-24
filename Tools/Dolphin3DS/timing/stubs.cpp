// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// What VideoInterface.cpp, SystemTimers.cpp, DSP.cpp, AudioInterface.cpp, ProcessorInterface.cpp
// and CoreTiming.cpp need of the rest of Dolphin, for the tests of timed events and of IOS.
#include <cstdarg>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "AudioCommon/AudioCommon.h"
#include "AudioCommon/Mixer.h"
#include "AudioCommon/SoundStream.h"
#include "Common/MemoryUtil.h"
#include "Core/AchievementManager.h"
#include "Core/Config/MainSettings.h"
#include "Core/ConfigManager.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/DSPEmulator.h"
#include "Core/FifoPlayer/FifoPlayer.h"
#include "Core/HW/AudioInterface.h"
#include "Core/HW/DSP.h"
#include "Core/HW/DVD/DVDInterface.h"
#include "Core/HW/DVD/DVDThread.h"
#include "Core/HW/EXI/EXI_DeviceIPL.h"
#include "Core/HW/GPFifo.h"
#include "Core/HW/Memmap.h"
#include "Core/HW/ProcessorInterface.h"
#include "Core/HW/SI/SI.h"
#include "Core/HW/SystemTimers.h"
#include "Core/HW/VideoInterface.h"
#include "Core/HW/WII_IPC.h"
#include "Core/IOS/IOS.h"
#include "Core/Movie.h"
#include "Core/PatchEngine.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/System.h"
#include "DiscIO/Enums.h"
#include "VideoCommon/Fifo.h"
#include "VideoCommon/PerformanceMetrics.h"
#include "VideoCommon/VideoBackendBase.h"
#include "VideoCommon/VideoEvents.h"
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
      : m_core_timing(system), m_video_interface(system), m_system_timers(system), m_dsp(system),
        m_audio_interface(system), m_processor_interface(system),
#ifdef WITH_IOS
        m_wii_ipc(system)
#else
        m_dvd_interface(system)
#endif
  {
  }
  VideoEvents m_video_events;
  CoreTiming::CoreTimingManager m_core_timing;
  VideoInterface::VideoInterfaceManager m_video_interface;
  SystemTimers::SystemTimersManager m_system_timers;
  DSP::DSPManager m_dsp;
  AudioInterface::AudioInterfaceManager m_audio_interface;
  ProcessorInterface::ProcessorInterfaceManager m_processor_interface;
#ifdef WITH_IOS
  IOS::WiiIPC m_wii_ipc;
  std::unique_ptr<IOS::HLE::EmulationKernel> m_ios;
#else
  DVD::DVDInterface m_dvd_interface;
#endif
};
System::System() : m_impl{std::make_unique<Impl>(*this)}
{
}
System::~System() = default;
void System::Initialize()
{
}
CoreTiming::CoreTimingManager& System::GetCoreTiming() const
{
  return m_impl->m_core_timing;
}
VideoInterface::VideoInterfaceManager& System::GetVideoInterface() const
{
  return m_impl->m_video_interface;
}
SystemTimers::SystemTimersManager& System::GetSystemTimers() const
{
  return m_impl->m_system_timers;
}
DSP::DSPManager& System::GetDSP() const
{
  return m_impl->m_dsp;
}
AudioInterface::AudioInterfaceManager& System::GetAudioInterface() const
{
  return m_impl->m_audio_interface;
}
ProcessorInterface::ProcessorInterfaceManager& System::GetProcessorInterface() const
{
  return m_impl->m_processor_interface;
}
#ifdef WITH_IOS
IOS::WiiIPC& System::GetWiiIPC() const
{
  return m_impl->m_wii_ipc;
}
IOS::HLE::EmulationKernel* System::GetIOS() const
{
  return m_impl->m_ios.get();
}
void System::SetIOS(std::unique_ptr<IOS::HLE::EmulationKernel> ios)
{
  m_impl->m_ios = std::move(ios);
}
#else
DVD::DVDInterface& System::GetDVDInterface() const
{
  return m_impl->m_dvd_interface;
}
DVD::DVDThread& System::GetDVDThread() const
{
  return Storage<DVD::DVDThread>();
}
#endif
VideoEvents& System::GetVideoEvents() const
{
  return m_impl->m_video_events;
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
Movie::MovieManager& System::GetMovie() const
{
  return Storage<Movie::MovieManager>();
}
SerialInterface::SerialInterfaceManager& System::GetSerialInterface() const
{
  return Storage<SerialInterface::SerialInterfaceManager>();
}
Fifo::FifoManager& System::GetFifo() const
{
  return Storage<Fifo::FifoManager>();
}
FifoPlayer& System::GetFifoPlayer() const
{
  return Storage<FifoPlayer>();
}
PerformanceMetrics& System::GetPerfMetrics() const
{
  return Storage<PerformanceMetrics>();
}
SoundStream* System::GetSoundStream() const
{
  return &Storage<SoundStream>();
}
GPFifo::GPFifoManager& System::GetGPFifo() const
{
  return Storage<GPFifo::GPFifoManager>();
}

bool IsCPUThread()
{
  return true;
}
bool IsGPUThread()
{
  return false;
}
bool WantsDeterminism()
{
  return false;
}
bool GetIsThrottlerTempDisabled()
{
  return true;
}
Common::EventHook AddOnStateChangedCallback(StateChangedCallbackFunc)
{
  return {};
}
void OnConfigChanged()
{
}
void Callback_NewField(Core::System&)
{
  Trace("field", 0, 0);
}
void OnFrameEnd(Core::System&)
{
  Trace("frame end", 0, 0);
}
void UpdateInputGate(bool, bool)
{
}
CPUThreadGuard::CPUThreadGuard(Core::System& system) : m_system(system), m_was_cpu_thread(true)
{
}
CPUThreadGuard::~CPUThreadGuard() = default;
}  // namespace Core

namespace PowerPC
{
void PowerPCManager::CheckExternalExceptions()
{
}
u64 PowerPCManager::ReadFullTimeBaseValue() const
{
  return 0;
}
void PowerPCManager::WriteFullTimeBaseValue(u64)
{
}
}  // namespace PowerPC
#ifndef WITH_IOS
namespace Memory
{
u8* MemoryManager::GetPointerForRange(u32 address, size_t) const
{
  return reinterpret_cast<u8*>(address);
}
}  // namespace Memory

// The disc has made-up music everywhere.
static u32 s_num_silent = 0;
static CoreTiming::EventType* s_music_read = nullptr;
static void FinishReadingMusic(Core::System& system, u64 read, s64 cycles_late)
{
  std::vector<u8> data(static_cast<u32>(read));
  u32 value = static_cast<u32>(read >> 32);
  for (u8& byte : data)
    byte = static_cast<u8>((value += 0x3C6EF35F) >> 24);
  system.GetDVDInterface().FinishExecutingCommand(DVD::ReplyType::DTK, DVD::DIInterruptType::TCINT,
                                                  cycles_late, data);
}
namespace DVD
{
void DVDThread::Start()
{
  s_num_silent = 0;
  auto& core_timing = Core::System::GetInstance().GetCoreTiming();
  s_music_read = core_timing.RegisterEvent("FinishReadDVDThread", FinishReadingMusic);
}
bool DVDThread::HasDisc() const
{
  return g_has_disc;
}
void DVDThread::StartRead(u64 dvd_offset, u32 length, const DiscIO::Partition&, ReplyType,
                          s64 ticks_until_completion)
{
  Trace("reads music", static_cast<u32>(dvd_offset), length);
  Core::System::GetInstance().GetCoreTiming().ScheduleEvent(ticks_until_completion, s_music_read,
                                                            dvd_offset << 32 | length);
}
}  // namespace DVD
void Mixer::PushStreamingSamples(const s16* samples, size_t num_samples)
{
  u32 hash = 0;
  for (size_t i = 0; i < num_samples * 2; ++i)
    hash = hash * 31 + static_cast<u16>(samples[i]);
  if (hash != 0)
    s_num_silent = 0;
  else if (num_samples != 0)
    ++s_num_silent;
  // The mixer keeps up to 64 granules of 128 samples, which come in portions of at least 112. More
  // silence than that doesn't matter to it.
  if (num_samples != 0 && s_num_silent <= 76)
    Trace("music", static_cast<u32>(num_samples), hash);
}
#endif
namespace Movie
{
void MovieManager::FrameUpdate()
{
  Trace("movie", 0, 0);
}
}  // namespace Movie
u32 g_poll_lines = 0;
bool g_has_disc = false;
namespace SerialInterface
{
void SerialInterfaceManager::UpdateDevices()
{
  Trace("SI poll", 0, 0);
}
u32 SerialInterfaceManager::GetPollXLines()
{
  return g_poll_lines;
}
}  // namespace SerialInterface
namespace Fifo
{
void FifoManager::GpuMaySleep()
{
}
void FifoManager::FlushGpu(FrameSkip::CpuWait)
{
}
}  // namespace Fifo
bool FifoPlayer::IsRunningWithFakeVideoInterfaceUpdates() const
{
  return false;
}
void PerformanceMetrics::CountVBlank()
{
}
void VideoBackendBase::Video_OutputXFB(u32 address, u32 width, u32 stride, u32 height, u64 ticks)
{
  Trace("xfb", address, width ^ (stride << 8) ^ (height << 20) ^ static_cast<u32>(ticks));
}
VideoBackendBase* g_video_backend = &Storage<VideoBackendBase*>() == nullptr ?
                                        nullptr :
                                        reinterpret_cast<VideoBackendBase*>(&Storage<u64>());
std::string VideoBackendBase::GetDefaultBackendConfigName()
{
  return "";
}
namespace PatchEngine
{
bool ApplyFramePatches(Core::System&)
{
  return true;
}
}  // namespace PatchEngine
namespace ExpansionInterface
{
u32 CEXIIPL::GetEmulatedTime(Core::System&, u32)
{
  return 0;
}
}  // namespace ExpansionInterface

DSPEmulator::~DSPEmulator() = default;
namespace GPFifo
{
void GPFifoManager::FastCheckGatherPipe()
{
}
void GPFifoManager::ResetGatherPipe()
{
}
}  // namespace GPFifo
namespace PowerPC
{
CPUCore DefaultCPUCore()
{
  return CPUCore::Interpreter;
}
}  // namespace PowerPC
namespace Common
{
void* AllocateMemoryPages(size_t size)
{
  return calloc(1, size);
}
bool FreeMemoryPages(void* p, size_t)
{
  free(p);
  return true;
}
}  // namespace Common
namespace DiscIO
{
bool IsNTSC(Region region)
{
  return region != Region::PAL;
}
}  // namespace DiscIO
void Mixer::SetDMAInputSampleRateDivisor(unsigned int)
{
}
void Mixer::SetStreamInputSampleRateDivisor(unsigned int)
{
}
void Mixer::SetStreamingVolume(unsigned int, unsigned int)
{
}
void PerformanceMetrics::AdjustClockSpeed(s64, u32, u32)
{
}
void PerformanceMetrics::CountPerformanceMarker(s64, u32)
{
}
void PerformanceMetrics::CountThrottleSleep(DT)
{
}

class TestDSP final : public DSPEmulator
{
public:
  explicit TestDSP(Core::System& system) : m_system(system) {}
  bool IsLLE() const override { return false; }
  bool Initialize(bool, bool) override { return true; }
  void Shutdown() override {}
  void DoState(PointerWrap&) override {}
  void PauseAndLock() override {}
  void UnpauseAndUnlock() override {}
  void DSP_WriteMailBoxHigh(bool, u16) override {}
  void DSP_WriteMailBoxLow(bool, u16) override {}
  u16 DSP_ReadMailBoxHigh(bool) override { return 0; }
  u16 DSP_ReadMailBoxLow(bool) override { return 0; }
  u16 DSP_ReadControlRegister() override { return 0; }
  u16 DSP_WriteControlRegister(u16 value) override { return value; }
  void DSP_Update(int) override {}
  void DSP_StopSoundStream() override {}
  u32 DSP_UpdateRate() override { return m_system.GetSystemTimers().GetTicksPerSecond() / 1000; }

private:
  Core::System& m_system;
};
std::unique_ptr<DSPEmulator> CreateDSPEmulator(Core::System& system, bool)
{
  return std::make_unique<TestDSP>(system);
}

namespace AudioCommon
{
void SendAIBuffer(Core::System&, const short* samples, unsigned int num_samples)
{
  for (; num_samples != 0; num_samples -= 8)
  {
    // Zeros come from somewhere in the program instead of the address that the test asked for.
    const u32 address = reinterpret_cast<uintptr_t>(samples);
    AddBlock(address >= 0x40000000 ? address : 0);
    samples += 16;
  }
}
std::string GetDefaultSoundBackend()
{
  return "";
}
DPL2Quality GetDefaultDPL2Quality()
{
  return {};
}
}  // namespace AudioCommon
#include "Common/Version.h"
#include "Core/Config/DefaultLocale.h"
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
namespace
{
alignas(16) unsigned char s_sconfig[sizeof(SConfig)];
}
SConfig* SConfig::m_Instance = reinterpret_cast<SConfig*>(s_sconfig);
