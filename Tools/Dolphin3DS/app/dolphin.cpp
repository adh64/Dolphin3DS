// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "app/dolphin.h"

#include <array>
#include <atomic>
#include <cstdio>
#include <map>
#include <memory>
#include <new>
#include <sys/iosupport.h>
#include <utility>
#include <variant>

#include "AudioCommon/AudioCommon.h"
#include "Common/CTR/BackgroundLog.h"
#include "Common/CTR/CTRInclude.h"
#include "Common/CTR/CTRMemory.h"
#include "Common/CTR/Cores.h"
#include "Common/CTR/CpuProfile.h"
#include "Common/CTR/Firm.h"
#include "Common/CTR/ProductTest.h"
#include "Common/CommonPaths.h"
#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Common/IniFile.h"
#include "Common/Logging/Log.h"
#include "Common/Logging/LogManager.h"
#include "Common/MsgHandler.h"
#include "Common/Version.h"
#include "Common/WindowSystemInfo.h"
#include "Core/Boot/Boot.h"
#include "Core/BootManager.h"
#include "Core/Config/DefaultLocale.h"
#include "Core/Config/MainSettings.h"
#include "Core/ConfigLoaders/BaseConfigLoader.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HW/DVD/ReadAhead.h"
#include "Core/HW/GCPad.h"
#include "Core/HW/SystemTimers.h"
#include "Core/HW/Wiimote.h"
#include "Core/IOS/FS/FileSystem.h"
#include "Core/NetPlayProto.h"
#include "Core/PowerPC/CPUCoreBase.h"
#include "Core/PowerPC/DrawCode/Skipper.h"
#include "Core/PowerPC/JitArm11/JitArm11.h"
#include "Core/PowerPC/JitInterface.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/System.h"
#include "DiscIO/DirectoryBlob.h"
#include "Dolphin3DS/ThreadHooks.h"
#include "Dolphin3DS/TraceReport.h"
#include "UICommon/UICommon.h"
#include "VideoBackends/Software/CTRGPU.h"
#include "VideoBackends/Software/SWCTRPresent.h"
#include "VideoCommon/CommandProcessor.h"
#include "VideoCommon/FrameSkip.h"
#include "VideoCommon/VideoBackendBase.h"
#include "app/console.h"

namespace
{
std::function<void()> s_start_up_work;
// What games need, but the list of games doesn't.
bool s_has_wii_settings = false;
bool s_has_controllers = false;
std::string s_game;
bool s_is_running = false;
bool s_is_paused = false;
int s_num_starts = 0;
int s_frame = 0;
u64 s_ticks = 0;
u32 s_drawn_frames = 0;
int s_report_frames = 0;

bool IsGame(const char* kind)
{
  return s_game.contains(kind);
}

class Cpu final : public CPUCoreBase
{
public:
  bool Init() override { return true; }
  void Shutdown() override {}
  void ClearCache() override {}
  void Run() override {}
  void SingleStep() override {}
  const char* GetName() const override { return "JitArm11"; }
};
Cpu s_cpu;

// An object that nobody uses more of than what's in here.
template <typename T>
T& GetEmpty()
{
  alignas(T) static std::array<u8, sizeof(T)> s_memory{};
  return *std::launder(reinterpret_cast<T*>(s_memory.data()));
}

// Dolphin.ini and so on, without the things that come from the Wii's own settings.
class IniLoader final : public Config::ConfigLayerLoader
{
public:
  IniLoader() : ConfigLayerLoader(Config::LayerType::Base) {}

  void Load(Config::Layer* layer) override
  {
    for (const auto& [system, file, is_saved] : FILES)
    {
      Common::IniFile ini;
      ini.Load(File::GetUserPath(file));
      for (const auto& section : ini.GetSections())
      {
        for (const auto& [key, value] : section.GetValues())
          layer->Set({system, section.GetName(), key}, value);
      }
    }
  }

  void Save(Config::Layer* layer) override
  {
    std::map<Config::System, Common::IniFile> inis;
    for (const auto& [location, value] : layer->GetLayerMap())
    {
      if (value)
        inis[location.system].GetOrCreateSection(location.section)->Set(location.key, *value);
    }
    for (const auto& [system, file, is_saved] : FILES)
    {
      if (is_saved)
        inis[system].Save(File::GetUserPath(file));
    }
  }

private:
  struct IniFile
  {
    Config::System system;
    unsigned int file;
    bool is_saved;
  };
  static constexpr IniFile FILES[] = {
      {Config::System::Main, F_DOLPHINCONFIG_IDX, true},
      {Config::System::GFX, F_GFXCONFIG_IDX, true},
      {Config::System::GCPad, F_GCPADCONFIG_IDX, false},
      {Config::System::WiiPad, F_WIIPADCONFIG_IDX, false},
  };
};
}  // namespace

namespace Emulator
{
std::string GetGame()
{
  return s_game;
}

bool IsRunning()
{
  return s_is_running;
}

bool IsPaused()
{
  return s_is_running && s_is_paused;
}

void SetStartUpWork(std::function<void()> work)
{
  s_start_up_work = std::move(work);
}

int GetNumStarts()
{
  return s_num_starts;
}
}  // namespace Emulator

// ---- Starting, running, and stopping a game ----

BootSessionData::BootSessionData() = default;
BootSessionData::BootSessionData(BootSessionData&&) = default;
BootSessionData& BootSessionData::operator=(BootSessionData&&) = default;
BootSessionData::~BootSessionData() = default;

BootParameters::BootParameters(Parameters&& parameters_, BootSessionData data)
    : parameters(std::move(parameters_)), boot_session_data(std::move(data))
{
}

std::unique_ptr<BootParameters> BootParameters::GenerateFromFile(std::string path,
                                                                 BootSessionData data)
{
  if (!File::Exists(path))
    return nullptr;
  return std::make_unique<BootParameters>(DFF{path}, std::move(data));
}

bool BootManager::BootCore(Core::System&, std::unique_ptr<BootParameters> boot,
                           const WindowSystemInfo&)
{
  if (!s_has_wii_settings || !s_has_controllers || !GetDeviceOpTab("romfs:"))
    Console::Fail("A game started before everything was ready for it");
  s_game = std::get<BootParameters::DFF>(boot->parameters).dff_path;
  ++s_num_starts;
  if (IsGame(Emulator::DOES_NOT_START))
  {
    PanicAlertFmt("This made-up game doesn't start.");
    return false;
  }
  s_frame = 0;
  s_is_paused = false;
  s_is_running = true;
  return true;
}

namespace Core
{
struct System::Impl
{
};
System::System() = default;
System::~System() = default;

void HostDispatchJobs(System&)
{
  using DrawCode::Skipper;
  using DrawCode::State;
  if (!s_is_running || s_is_paused)
    return;
  // Until then, it's still the time of the last game.
  if (s_frame == 0)
    s_ticks = 0;
  ++s_frame;
  if (IsGame(Emulator::FREEZES) && s_frame > 200)
    return;

  // First at full speed, then slower.
  constexpr u64 TICKS_PER_FRAME = 486'000'000 / 60;
  s_ticks += s_frame < 500 ? TICKS_PER_FRAME : TICKS_PER_FRAME / 2;
  if (s_frame % 2 == 0)
  {
    ++FrameSkip::s_frames_drawn;
    ++s_drawn_frames;
  }
  else
  {
    ++FrameSkip::s_frames_skipped;
  }

  static int s_recording = 0;
  if (Skipper::s_is_toggled.exchange(false))
  {
    s_recording = Skipper::GetState() == State::Off ? 90 : 0;
    Skipper::s_state = s_recording != 0 ? State::Recording : State::Off;
  }
  if (s_recording > 0 && --s_recording == 0)
  {
    Skipper::s_state = State::On;
    Skipper::s_percent = 59.6f;
    NOTICE_LOG_FMT(COMMON, "Boost: 60% of the game's code only draws");
  }

  if (s_frame % 300 == 0)
    WARN_LOG_FMT(IOS_WIIMOTE, "Something that isn't quite right");
  if (IsGame(Emulator::STOPS_BY_ITSELF) && s_frame == 100)
  {
    PanicAlertFmt("This made-up game went to an address where there's no code.");
    s_is_running = false;
  }
  if (IsGame(Emulator::RUNS_OUT_OF_MEMORY) && s_frame == 100)
    throw std::bad_alloc();
}

bool IsUninitialized(System&)
{
  return !s_is_running;
}

State GetState(System&)
{
  if (!s_is_running)
    return State::Uninitialized;
  return s_frame == 0 ? State::Starting : s_is_paused ? State::Paused : State::Running;
}

void SetState(System& system, State state, bool, bool)
{
  if (GetState(system) == State::Running || GetState(system) == State::Paused)
    s_is_paused = state == State::Paused;
}

void Stop(System&)
{
  s_is_running = false;
}

void Shutdown(System&)
{
}

CommandProcessor::CommandProcessorManager& System::GetCommandProcessor() const
{
  return GetEmpty<CommandProcessor::CommandProcessorManager>();
}
CoreTiming::CoreTimingManager& System::GetCoreTiming() const
{
  return GetEmpty<CoreTiming::CoreTimingManager>();
}
JitInterface& System::GetJitInterface() const
{
  return GetEmpty<JitInterface>();
}
PowerPC::PowerPCManager& System::GetPowerPC() const
{
  return GetEmpty<PowerPC::PowerPCManager>();
}
SystemTimers::SystemTimersManager& System::GetSystemTimers() const
{
  return GetEmpty<SystemTimers::SystemTimersManager>();
}
}  // namespace Core

u64 CoreTiming::CoreTimingManager::GetTicks() const
{
  return s_ticks;
}

u32 SystemTimers::SystemTimersManager::GetTicksPerSecond() const
{
  return 486'000'000;
}

PowerPC::CoreMode PowerPC::PowerPCManager::GetMode() const
{
  return CoreMode::JIT;
}

CPUCoreBase* JitInterface::GetCore() const
{
  return &s_cpu;
}

std::string JitArm11::s_code_file;
u32 JitArm11::s_build = 0;
void JitArm11::WaitForCodeFile()
{
}

namespace DrawCode
{
std::string Skipper::s_file;
std::atomic<bool> Skipper::s_is_toggled = false;
std::atomic<bool> Skipper::s_is_frozen = false;
std::atomic<State> Skipper::s_state = State::Off;
std::atomic<float> Skipper::s_percent = 0;
}  // namespace DrawCode

std::string Common::CTR::DescribeLostProducts()
{
  return "none";
}

// ---- The disc ----

bool DVD::ReadAhead::FreeMemory()
{
  return false;
}

// ---- Video ----

SW::CTR::PictureArea SW::CTR::GetPictureArea()
{
  return {40, 0, 360, 240};
}

void SW::CTR::SetStretched(bool is_stretched)
{
  Emulator::s_is_stretched = is_stretched;
}

void SW::CTR::SetPresentCallback(PresentCallback)
{
}

namespace SW::CTRGPU
{
void ShowFinishedPicture()
{
}

u32 GetFrameCount()
{
  return s_drawn_frames;
}

void RequestReport()
{
  s_report_frames = 5;
}

bool IsReportPending()
{
  return s_report_frames > 0 && --s_report_frames > 0;
}

void AllowGpuVertexTest()
{
}
}  // namespace SW::CTRGPU

// ---- What the settings' defaults come from ----

const std::string& Common::GetScmUpdateTrackStr()
{
  static const std::string s_track;
  return s_track;
}

std::string AudioCommon::GetDefaultSoundBackend()
{
  return BACKEND_NDSP;
}

AudioCommon::DPL2Quality AudioCommon::GetDefaultDPL2Quality()
{
  return DPL2Quality::High;
}

std::string VideoBackendBase::GetDefaultBackendConfigName()
{
  return "Software Renderer";
}

PowerPC::CPUCore PowerPC::DefaultCPUCore()
{
  return CPUCore::CachedInterpreter;
}

DiscIO::Region Config::GetDefaultRegion()
{
  return DiscIO::Region::NTSC_U;
}

// ---- What Dolphin does around a game ----

// None of the games here is a disc whose files are in a folder.
std::unique_ptr<DiscIO::DirectoryBlobReader> DiscIO::DirectoryBlobReader::Create(const std::string&)
{
  return nullptr;
}

void UICommon::SetUserDirectory(std::string path)
{
  File::SetUserPath(D_USER_IDX, std::move(path));
}

void UICommon::Init()
{
  if (s_start_up_work)
    s_start_up_work();
  Config::Init();
  Config::AddLayer(std::make_unique<IniLoader>());
  Common::Log::LogManager::Init();
}

void UICommon::Shutdown()
{
  Common::Log::LogManager::Shutdown();
  Config::Shutdown();
}

void UICommon::InitControllers(const WindowSystemInfo&)
{
  if (std::exchange(s_has_controllers, true))
    Console::Fail("InitControllers() was called twice");
}

void UICommon::ShutdownControllers()
{
  if (!std::exchange(s_has_controllers, false))
    Console::Fail("ShutdownControllers() was called without InitControllers()");
}

void ConfigLoaders::LoadSYSCONF()
{
  if (std::exchange(s_has_wii_settings, true))
    Console::Fail("LoadSYSCONF() was called twice");
}

void Pad::LoadConfig()
{
}

void Wiimote::LoadConfig()
{
}

// ---- What only the 3DS build has ----

namespace Common::CTR
{
int GetVideoCore()
{
  return 2;
}

int GetHelperCore()
{
  return 3;
}

int GetSoundCore()
{
  return 3;
}

bool Firm::IsBareMetal()
{
  return Console::IsBareMetal();
}

void Firm::SetStillRuns(u32)
{
}

void Firm::SetBrightness(u32 screen, u32 level)
{
  if (IsBareMetal())
    Emulator::s_brightness[screen] = level;
}

std::string Firm::DescribeDisplays()
{
  return "none";
}

std::string Firm::DescribeMemory()
{
  return "none";
}

size_t GetLargeBlockTotal()
{
  return 76 << 20;
}

void BackgroundLog::Start()
{
}

void BackgroundLog::Stop()
{
}

void BackgroundLog::Write(Log::LogType type, std::string text)
{
  GENERIC_LOG_FMT(type, Log::LogLevel::LNOTICE, "{}", text);
}

namespace CpuProfile
{
void Start(const std::atomic<u32>*)
{
}

void Stop()
{
}

std::array<u32, NUM_ACTIVITIES> GetSamples()
{
  std::array<u32, NUM_ACTIVITIES> samples;
  for (u32 i = 0; i < NUM_ACTIVITIES; ++i)
    samples[i] = s_frame * (i + 1);
  return samples;
}

std::array<u32, MAX_VIDEO_PHASES> GetVideoSamples()
{
  std::array<u32, MAX_VIDEO_PHASES> samples;
  for (u32 i = 0; i < MAX_VIDEO_PHASES; ++i)
    samples[i] = s_frame * (MAX_VIDEO_PHASES - i);
  return samples;
}

std::array<float, NUM_EVENTS> GetEventRates(Core)
{
  std::array<float, NUM_EVENTS> rates;
  rates.fill(0.3f);
  return rates;
}

std::string DescribeEvents(Core)
{
  return " unknown";
}
}  // namespace CpuProfile
}  // namespace Common::CTR

void Dolphin3DS::ThreadHooks::Initialize()
{
}

std::vector<FrameTrace::Entry> Dolphin3DS::TraceReport::Take(size_t)
{
  return {};
}

void Dolphin3DS::TraceReport::Log(const std::vector<FrameTrace::Entry>&)
{
}

extern "C" {
size_t Dolphin3DS_HeapInUseBytes()
{
  return 60 << 20;
}

ctru_u32 Dolphin3DS_HeapUsedBytes()
{
  return 66 << 20;
}

ctru_u32 Dolphin3DS_HeapCommittedBytes()
{
  return 71 << 20;
}

size_t Dolphin3DS_HeapCensus(char* out, size_t size, int, int)
{
  return std::snprintf(out, size,
                       "Blocks >= 64 KiB: 58, 25575 KiB of 31750 KiB in use\n"
                       "  2665 KiB @081d6460: 00696750 0029a580\n"
                       "  2048 KiB @08a50680: 006966d0 00200000\n"
                       "  1992 KiB @087db8c0: 006966d0 001f2340\n");
}
}
