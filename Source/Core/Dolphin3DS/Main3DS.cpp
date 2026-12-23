// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Dolphin3DS: Dolphin for the New Nintendo 3DS (homebrew, devkitARM/libctru).
//
// Top screen: status text, then the emulated picture. Bottom screen: game list and controls.

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>

#include "Common/CTR/BackgroundLog.h"
#include "Common/CTR/CTRInclude.h"
#include "Common/CTR/CTRMemory.h"
#include "Common/CTR/Cores.h"
#include "Common/CTR/CpuProfile.h"
#include "Common/CTR/InputDebug.h"
#include "Common/CommonPaths.h"
#include "Common/CommonTypes.h"
#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Common/Hash.h"
#include "Common/Logging/Log.h"
#include "Common/WindowSystemInfo.h"
#include "Core/Boot/Boot.h"
#include "Core/BootManager.h"
#include "Core/Config/MainSettings.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HW/SystemTimers.h"
#include "Core/PowerPC/CPUCoreBase.h"
#include "Core/PowerPC/DrawCode/Skipper.h"
#include "Core/PowerPC/JitArm11/JitArm11.h"
#include "Core/PowerPC/JitInterface.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/System.h"
#include "UICommon/UICommon.h"
#include "VideoBackends/Software/CTRGPU.h"
#include "VideoCommon/CommandProcessor.h"
#include "VideoCommon/FrameSkip.h"

#include "Dolphin3DS/BottomScreen.h"
#include "Dolphin3DS/CpuBenchmark.h"
#include "Dolphin3DS/Fatal.h"
#include "Dolphin3DS/Frontend.h"
#include "Dolphin3DS/GameList.h"
#include "Dolphin3DS/MemoryMode.h"
#include "Dolphin3DS/Present.h"
#include "Dolphin3DS/Settings.h"
#include "Dolphin3DS/Storage.h"
#include "Dolphin3DS/ThreadHooks.h"
#include "Dolphin3DS/TraceReport.h"

// The heap and linear heap sizes are managed by HeapCTR.cpp.

// libctru carves the main thread's stack out of the heap; its 32 KiB default is far too small for
// Dolphin's config loading and boot path, which run on this thread.
extern "C" ctru_u32 __stacksize__;
extern "C" ctru_u32 __ctru_heap_size;  // libctru; HeapCTR.cpp keeps it up to date.
// HeapCensus.cpp
extern "C" size_t Dolphin3DS_HeapInUseBytes(void);
extern "C" size_t Dolphin3DS_HeapCensus(char* out, size_t out_size, int max_entries,
                                        int max_callers);
ctru_u32 __stacksize__ = 1024 * 1024;

namespace CpuProfile = Common::CTR::CpuProfile;

namespace
{
PrintConsole s_top_console;
PrintConsole s_bottom_console;

std::atomic<bool> s_stop_requested{false};
std::atomic<bool> s_menu_open{false};
std::mutex s_status_lock;
std::string s_status_line;

constexpr const char* VERSION_STRING = "Dolphin3DS (Dolphin port for New 3DS)";

// A checksum of the program's code, which tells in dolphin.log which build wrote it.
u32 GetCodeChecksum()
{
  MemInfo code;
  PageInfo page;
  if (R_FAILED(svcQueryMemory(&code, &page, reinterpret_cast<uintptr_t>(&GetCodeChecksum))))
    return 0;
  return Common::ComputeCRC32(reinterpret_cast<const u8*>(uintptr_t{code.base_addr}), code.size);
}

u32 WaitForKeys(u32 mask)
{
  while (aptMainLoop())
  {
    hidScanInput();
    const u32 down = hidKeysDown();
    if (down & mask)
      return down;
    gfxFlushBuffers();
    gfxSwapBuffers();
    gspWaitForVBlank();
  }
  return 0;
}

// Returns true if the user chose to exit.
bool CheckMemoryMode(const Dolphin3DS::MemoryMode::MemoryInfo& memory)
{
  if (Dolphin3DS::MemoryMode::HasExtendedMemory(memory))
    return false;

  consoleSelect(&s_top_console);
  std::printf(
      "\n\x1b[33mDolphin3DS needs a New 3DS.\x1b[0m\nIts CIA asks for the 178 MB mode, but\n"
      "this console gave it %lu MiB.\n\n B: continue anyway (will likely fail)\n"
      " START: exit\n",
      static_cast<unsigned long>(memory.app_region_size >> 20));
  return !(WaitForKeys(KEY_B | KEY_START) & KEY_B);
}

void PrintStatus(const char* fmt, const std::string& arg = {})
{
  consoleSelect(&s_bottom_console);
  std::printf(fmt, arg.c_str());
}

// Mounts the RomFS that carries Dolphin's Sys files, then tidies an SD card set up by an earlier
// build (unpacked Sys/, data in User/).
void PrepareStorage()
{
  Dolphin3DS::Storage::MountBundledFiles();

  bool printed = false;
  Dolphin3DS::Storage::MigrateOldLayout([&printed](const std::string& line) {
    consoleSelect(&s_bottom_console);
    std::printf("%s\n", line.c_str());
    gfxFlushBuffers();
    gfxSwapBuffers();
    printed = true;
  });
  if (printed)
    std::printf("\n");
}

// Follows a button press from the 3DS to the game in dolphin.log: every change of the link and the
// gate, and a held button every few seconds. Counters are per second.
void LogInput(bool is_wii, double seconds, std::array<u32, 3>* last_counts)
{
  namespace InputDebug = Common::CTR::InputDebug;
  const u32 reads = InputDebug::s_device_reads.load(std::memory_order_relaxed);
  const u32 gc_polls = InputDebug::s_gc_polls.load(std::memory_order_relaxed);
  const u32 wii_updates = InputDebug::s_wii_updates.load(std::memory_order_relaxed);
  const auto rate = [seconds](u32 now, u32 before) {
    return unsigned(double(now - before) / seconds + 0.5);
  };
  const unsigned reads_rate = rate(reads, (*last_counts)[0]);
  const unsigned game_rate =
      is_wii ? rate(wii_updates, (*last_counts)[2]) : rate(gc_polls, (*last_counts)[1]);
  *last_counts = {reads, gc_polls, wii_updates};

  const u32 keys = InputDebug::s_keys_held.load(std::memory_order_relaxed) & 0xFFFFF;
  const int gate = InputDebug::s_gate.load(std::memory_order_relaxed);
  const int link = is_wii ? InputDebug::s_wii_link.load(std::memory_order_relaxed) :
                            InputDebug::s_gc_connected.load(std::memory_order_relaxed);
  const u32 game_buttons = is_wii ? InputDebug::s_wii_buttons.load(std::memory_order_relaxed) :
                                    InputDebug::s_gc_buttons.load(std::memory_order_relaxed);

  static int s_logged_state = -100;
  static u64 s_last_press_log = 0;
  const int state = link * 4 + (gate + 1);
  const u64 now = osGetTime();
  if (state != s_logged_state || (keys != 0 && now - s_last_press_log >= 3000))
  {
    NOTICE_LOG_FMT(CONTROLLERINTERFACE,
                   "Input: 3DS keys {:05X} ({}/s), gate {}, {} {}, game buttons {:04X} ({}/s)",
                   keys, reads_rate, gate, is_wii ? "Wii Remote link" : "GC pad connected", link,
                   game_buttons, game_rate);
    s_logged_state = state;
    if (keys != 0)
      s_last_press_log = now;
  }
}

// The panel's last six lines: where the time goes, and how much there is to do. The same goes into
// dolphin.log from time to time.
class LoadPanel
{
public:
  // How far the game has got, by this console's clock.
  struct Progress
  {
    double seconds;       // by the clock
    double game_seconds;  // by the game's own clock
    u32 frames;           // drawn
  };

  explicit LoadPanel(const Progress& progress)
      : m_last(Read(progress)), m_last_logged(m_last), m_last_speed(progress)
  {
  }

  // Call once per panel update.
  void Update(const Progress& progress)
  {
    namespace Screen = Dolphin3DS::BottomScreen;
    using FrameSkip::Phase;
    const Interval interval{m_last, Read(progress)};

    char line[64];
    std::snprintf(line, sizeof(line), "Cmd %.0f St %.0f Vtx %.0f Tex %.0f Copy %.0f GPU %.0f %%",
                  interval.VideoShare(Phase::Commands), interval.VideoShare(Phase::State),
                  interval.VideoShare(Phase::Vertices), interval.VideoShare(Phase::Textures),
                  interval.VideoShare(Phase::Copies), interval.VideoShare(Phase::GpuWait));
    Screen::SetPanelLine(4, line, "\x1b[90m");
    std::snprintf(line, sizeof(line), "Video %.0f%% Drawn %.0f%% Waits %.0f%% JIT %.0f%%",
                  interval.Share(&Counters::video_us), interval.DrawnShare(),
                  interval.Share(&Counters::cpu_wait_us), interval.Share(&Counters::jit_us));
    Screen::SetPanelLine(5, line, "\x1b[90m");

    ShowCpuTime(interval);
    ShowCpuEvents();

    std::snprintf(line, sizeof(line), "Frame %.0f draws>%.0f %.1fk tris %.0f tex",
                  interval.PerFrame(&Counters::draws), interval.PerFrame(&Counters::batches),
                  interval.PerFrame(&Counters::vertices) / 3000.0,
                  interval.PerFrame(&Counters::textures));
    Screen::SetPanelLine(8, line, "\x1b[90m");
    std::snprintf(line, sizeof(line), "%.0fk cmds/s %.0f waits/s",
                  interval.PerSecond(&Counters::commands) / 1000.0, interval.WaitsPerSecond());
    Screen::SetPanelLine(9, line, "\x1b[90m");
    m_last = interval.now;
    AddSpeed(progress);
  }

  // Writes the averages since the last time into dolphin.log.
  void Log(const Progress& progress)
  {
    using FrameSkip::Phase;
    const Interval interval{m_last_logged, Read(progress)};
    const auto& fifo = Core::System::GetInstance().GetCommandProcessor().GetFifo();
    std::string text = fmt::format(
        "Profile: {:.2f}% speed for {:.0f} s, {:.2f} of {:.2f} frames/s drawn\n  Every {} "
        "seconds, in %:{}\n  Video {:.1f}%: "
        "commands {:.1f}% state {:.1f}% vertices {:.1f}% textures {:.1f}% copies {:.1f}% 3DS GPU "
        "{:.1f}%\n  Each frame: {:.0f} draws in {:.0f} batches, {:.1f}k triangles, {:.1f} "
        "textures\n"
        "  {:.0f}k commands/s, FIFO {} KiB, {:.0f} KiB/s in {:.0f} pieces/s\n"
        "  The CPU waited {:.1f}% of the time:{}\n  Sound:{}\n  Video core events {}",
        interval.Speed(), interval.Seconds(), interval.PerSecond(&Counters::frames_drawn),
        interval.PerSecond(&Counters::frames_drawn) + interval.PerSecond(&Counters::frames_skipped),
        SPEED_INTERVAL, m_speeds, interval.Share(&Counters::video_us),
        interval.VideoShare(Phase::Commands), interval.VideoShare(Phase::State),
        interval.VideoShare(Phase::Vertices), interval.VideoShare(Phase::Textures),
        interval.VideoShare(Phase::Copies), interval.VideoShare(Phase::GpuWait),
        interval.PerFrame(&Counters::draws), interval.PerFrame(&Counters::batches),
        interval.PerFrame(&Counters::vertices) / 3000.0, interval.PerFrame(&Counters::textures),
        interval.PerSecond(&Counters::commands) / 1000.0,
        (fifo.CPEnd.load(std::memory_order_relaxed) -
         fifo.CPBase.load(std::memory_order_relaxed)) >>
            10,
        interval.PerSecond(&Counters::fifo_bytes) / 1024.0,
        interval.PerSecond(&Counters::fifo_pieces), interval.Share(&Counters::cpu_wait_us),
        interval.DescribeWaits(), interval.DescribeSound(),
        CpuProfile::DescribeEvents(CpuProfile::Core::Video));
    Common::CTR::BackgroundLog::Write(Common::Log::LogType::VIDEO, std::move(text));
    m_last_logged = interval.now;
    m_speeds.clear();
  }

private:
  // A report is about minutes, in which a game can do many different things. So it also lists how
  // fast each part of that time was.
  static constexpr int SPEED_INTERVAL = 5;  // seconds

  void AddSpeed(const Progress& progress)
  {
    const double seconds = progress.seconds - m_last_speed.seconds;
    if (seconds < SPEED_INTERVAL)
      return;
    fmt::format_to(std::back_inserter(m_speeds), " {:.0f}",
                   (progress.game_seconds - m_last_speed.game_seconds) / seconds * 100.0);
    m_last_speed = progress;
  }

  struct Counters
  {
    Progress progress;

    // Microseconds of the video thread working, of the emulated CPU waiting for it, and of the JIT
    // compiling.
    u64 video_us;
    u64 cpu_wait_us;
    u64 jit_us;

    u32 draws;
    u32 batches;
    u32 vertices;
    u32 textures;
    u32 fifo_bytes;
    u32 fifo_pieces;
    u32 commands;
    u32 frames_drawn;
    u32 frames_skipped;

    // How often the emulated CPU waited for each FrameSkip::CpuWait, and for how many microseconds.
    std::array<u32, FrameSkip::NUM_CPU_WAITS> waits;
    std::array<u32, FrameSkip::NUM_CPU_WAITS> wait_times;

    u32 sound_count;
    u32 sound_voices;
    u32 sound_time;
    u32 sound_delay;

    // How often the two threads were found doing what.
    std::array<u32, CpuProfile::NUM_ACTIVITIES> cpu_samples;
    std::array<u32, CpuProfile::MAX_VIDEO_PHASES> video_samples;
  };

  static Counters Read(const Progress& progress)
  {
    constexpr auto get = [](const auto& counter) {
      return counter.load(std::memory_order_relaxed);
    };
    std::array<u32, FrameSkip::NUM_CPU_WAITS> waits;
    std::array<u32, FrameSkip::NUM_CPU_WAITS> wait_times;
    for (size_t i = 0; i < waits.size(); ++i)
    {
      waits[i] = get(FrameSkip::s_cpu_waits[i].count);
      wait_times[i] = get(FrameSkip::s_cpu_waits[i].time_us);
    }
    return {.progress = progress,
            .video_us = get(FrameSkip::s_gpu_busy_us),
            .cpu_wait_us = get(FrameSkip::s_cpu_wait_us),
            .jit_us = JitArm11::GetCompileTime(),
            .draws = get(FrameSkip::s_draws),
            .batches = get(FrameSkip::s_batches),
            .vertices = get(FrameSkip::s_vertices),
            .textures = get(FrameSkip::s_textures_converted),
            .fifo_bytes = get(FrameSkip::s_fifo_bytes),
            .fifo_pieces = get(FrameSkip::s_fifo_pieces),
            .commands = get(FrameSkip::s_commands),
            .frames_drawn = get(FrameSkip::s_frames_drawn),
            .frames_skipped = get(FrameSkip::s_frames_skipped),
            .waits = waits,
            .wait_times = wait_times,
            .sound_count = get(CpuProfile::s_sound_work.count),
            .sound_voices = get(CpuProfile::s_sound_work.voices),
            .sound_time = get(CpuProfile::s_sound_work.time),
            .sound_delay = get(CpuProfile::s_sound_work.delay),
            .cpu_samples = CpuProfile::GetSamples(),
            .video_samples = CpuProfile::GetVideoSamples()};
  }

  // The time between two readings. Shares are in percent of it.
  struct Interval
  {
    double Seconds() const { return now.progress.seconds - before.progress.seconds; }
    double Speed() const
    {
      return (now.progress.game_seconds - before.progress.game_seconds) / Seconds() * 100.0;
    }
    double Share(u64 Counters::*time) const
    {
      return double(now.*time - before.*time) / (Seconds() * 1'000'000.0) * 100.0;
    }
    double PerSecond(u32 Counters::*counter) const
    {
      return double(now.*counter - before.*counter) / Seconds();
    }
    double PerFrame(u32 Counters::*counter) const
    {
      return double(now.*counter - before.*counter) /
             std::max(now.progress.frames - before.progress.frames, 1u);
    }
    // How many of the frames were drawn.
    double DrawnShare() const
    {
      const u32 drawn = now.frames_drawn - before.frames_drawn;
      const u32 skipped = now.frames_skipped - before.frames_skipped;
      return drawn * 100.0 / std::max(drawn + skipped, 1u);
    }
    double WaitsPerSecond() const
    {
      u32 waits = 0;
      for (size_t i = 0; i < now.waits.size(); ++i)
        waits += now.waits[i] - before.waits[i];
      return waits / Seconds();
    }
    std::string DescribeWaits() const
    {
      std::string text;
      for (size_t i = 0; i < now.waits.size(); ++i)
      {
        const u32 count = now.waits[i] - before.waits[i];
        if (count == 0)
          continue;
        fmt::format_to(std::back_inserter(text), " {} {:.1f}% ({:.1f}/s)",
                       FrameSkip::GetName(static_cast<FrameSkip::CpuWait>(i)),
                       (now.wait_times[i] - before.wait_times[i]) / (Seconds() * 10'000.0),
                       count / Seconds());
      }
      return text;
    }
    std::string DescribeSound() const
    {
      const u32 count = now.sound_count - before.sound_count;
      if (count == 0)
        return " not on another core";
      const auto average = [count](u32 total) { return double(total) / count; };
      return fmt::format(" {:.1f} times/s, {:.2f} ms each (at most {:.2f}) for {:.1f} voices, "
                         "started after {:.3f} ms",
                         count / Seconds(), average(now.sound_time - before.sound_time) / 1000.0,
                         CpuProfile::s_sound_work.longest_time.exchange(0) / 1000.0,
                         average(now.sound_voices - before.sound_voices),
                         average(now.sound_delay - before.sound_delay) / 1000.0);
    }
    double CpuShare(CpuProfile::Activity activity) const
    {
      return SampleShare(now.cpu_samples, before.cpu_samples, static_cast<size_t>(activity));
    }
    double VideoShare(FrameSkip::Phase phase) const
    {
      return SampleShare(now.video_samples, before.video_samples, static_cast<size_t>(phase));
    }

    template <size_t N>
    static double SampleShare(const std::array<u32, N>& now, const std::array<u32, N>& before,
                              size_t index)
    {
      u32 total = 0;
      for (size_t i = 0; i < N; ++i)
        total += now[i] - before[i];
      return double(now[index] - before[index]) * 100.0 / std::max(total, 1u);
    }

    const Counters& before;
    const Counters now;
  };

  // What the emulated CPU's thread did, apart from waiting for video and compiling.
  static void ShowCpuTime(const Interval& interval)
  {
    using CpuProfile::Activity;
    const auto share = [&](Activity activity) { return interval.CpuShare(activity); };
    char line[64];
    std::snprintf(line, sizeof(line), "Game %.0f HW %.0f Regs %.0f FIFO %.0f Snd %.0f Int %.0f %%",
                  share(Activity::Game), share(Activity::Events), share(Activity::Memory),
                  share(Activity::Fifo), share(Activity::Audio), share(Activity::Interpreter));
    Dolphin3DS::BottomScreen::SetPanelLine(6, line, "\x1b[90m");
  }

  // What slows the emulated CPU's core down, for each 1000 of its cycles: how many instructions it
  // got done, how many cycles it had to wait for instructions and for data, and cache misses.
  static void ShowCpuEvents()
  {
    using CpuProfile::Event;
    const auto rates = CpuProfile::GetEventRates(CpuProfile::Core::EmulatedCpu);
    const auto rate = [&rates](Event event) { return double(rates[size_t(event)]) * 1000.0; };
    if (rate(Event::Instructions) < 0.0)
      return;
    char line[64];
    std::snprintf(line, sizeof(line), "Core: %.0f done %.0f code %.0f data I%.0f D%.0f",
                  rate(Event::Instructions), rate(Event::WaitingForInstructions),
                  rate(Event::WaitingForData), rate(Event::InstructionCacheMisses),
                  rate(Event::DataReadMisses) + rate(Event::DataWriteMisses));
    Dolphin3DS::BottomScreen::SetPanelLine(7, line, "\x1b[90m");
  }

  Counters m_last;
  Counters m_last_logged;
  Progress m_last_speed;
  std::string m_speeds;  // since the last report
};

// SELECT while a game runs: a tap makes the game faster, holding it down stops the game.
class SelectButton
{
public:
  enum class Action
  {
    None,
    Tap,
    Hold,
  };

  // After hidScanInput().
  Action Update(u64 now)
  {
    constexpr u64 HOLD_TIME_MS = 800;
    if ((hidKeysDown() & KEY_SELECT) != 0)
      m_pressed_at = now;
    if (!m_pressed_at)
      return Action::None;
    if ((hidKeysHeld() & KEY_SELECT) == 0)
    {
      m_pressed_at.reset();
      return Action::Tap;
    }
    return now - *m_pressed_at >= HOLD_TIME_MS ? Action::Hold : Action::None;
  }

private:
  std::optional<u64> m_pressed_at;
};

bool IsJitRunning(Core::System& system)
{
  if (system.GetPowerPC().GetMode() != PowerPC::CoreMode::JIT)
    return false;
  const CPUCoreBase* const core = system.GetJitInterface().GetCore();
  return core && std::string_view(core->GetName()) == "JitArm11";
}

// On the screen, Core/PowerPC/DrawCode is called "Boost".
void ShowBoost(Core::System& system)
{
  using DrawCode::Skipper;
  using DrawCode::State;
  constexpr int ROW = 10;
  const auto show = [](const std::string& text, const char* color) {
    Dolphin3DS::BottomScreen::SetPanelLine(ROW, "Boost: " + text, color);
  };
  if (!IsJitRunning(system))
    return show("needs the JIT", nullptr);
  switch (Skipper::GetState())
  {
  case State::Off:
    return show("off, tap SELECT for more speed", nullptr);
  case State::Recording:
    return show("watching the game, please wait", "\x1b[33m");
  case State::On:
    return show(fmt::format("on, unseen frames take {:.0f}% less", Skipper::GetPercent()),
                "\x1b[32m");
  case State::NothingFound:
    return show("on, nothing to leave out here", nullptr);
  case State::Failed:
    return show("off, see below", "\x1b[31m");
  }
}

// For things that Dolphin finds out about a game, and would have to find out again without them.
std::string GetCacheFile(const Dolphin3DS::GameList::Entry& entry, std::string_view folder)
{
  if (entry.game_id.empty())
    return {};
  return fmt::format("{}{}/{}.bin", File::GetUserPath(D_CACHE_IDX), folder, entry.game_id);
}

// Where the memory went, in dolphin.log, each time Dolphin's own use has grown by a good bit: the
// heap, the big blocks (emulated RAM, ARAM, FIFO), and which allocations fill the heap.
void LogMemoryUse(size_t* logged_heap_use)
{
  constexpr size_t STEP = 4 * 1024 * 1024;
  const size_t heap_use = Dolphin3DS_HeapInUseBytes();
  if (heap_use < *logged_heap_use + STEP)
    return;
  *logged_heap_use = heap_use;

  static char census[4096];
  Dolphin3DS_HeapCensus(census, sizeof(census), 24, 6);
  NOTICE_LOG_FMT(COMMON,
                 "Memory: {} KiB free, heap {} KiB, big blocks {} KiB, linear {} KiB free\n{}",
                 osGetMemRegionFree(MEMREGION_APPLICATION) >> 10, __ctru_heap_size >> 10,
                 Common::CTR::GetLargeBlockTotal() >> 10, linearSpaceFree() >> 10, census);
}

void RunGame(const Dolphin3DS::GameList::Entry& entry, const WindowSystemInfo& wsi)
{
  namespace Screen = Dolphin3DS::BottomScreen;
  auto& system = Core::System::GetInstance();

  consoleSelect(&s_bottom_console);
  consoleClear();
  std::printf("Booting %s\n%s\n\n", entry.title.c_str(), entry.path.c_str());

  std::unique_ptr<BootParameters> boot = BootParameters::GenerateFromFile(entry.path);
  if (!boot)
  {
    std::printf("\x1b[31mCould not read this file.\x1b[0m\nPress B.\n");
    WaitForKeys(KEY_B);
    return;
  }

  // Bottom screen while the game runs: a fixed panel (game, speed, memory), and Dolphin's
  // warnings and errors scrolling underneath it.
  const bool is_wii = entry.platform == "Wii";
  Screen::EnterGameLayout();
  Screen::SetPanelLine(0, entry.title, "\x1b[36m");
  Screen::SetPanelLine(1, std::string(is_wii ? "Wii" : "GameCube") + "   Hold SELECT to stop");
  Screen::SetPanelLine(2, "Starting...");
  Screen::Print("Tap SELECT to switch Boost on or off.\n"
                "With it, the game is faster, but stands\nstill for some seconds now and then.\n\n"
                "Hold buttons a bit longer than usual:\nthe slower the game runs, the less\n"
                "often it reads them.\n\n");
  if (is_wii)
  {
    Screen::Print("Wii Remote: touch screen = pointer,\nX/Y = 1/2, ZL/ZR = -/HOME, START = +,\n"
                  "C-Stick = shake, Circle Pad/L/R =\nNunchuk stick/Z/C.\n\n");
  }
  else
  {
    Screen::Print("GameCube pad: same buttons, ZL/ZR = Z.\n\n");
  }

  const u32 code_checksum = GetCodeChecksum();
  NOTICE_LOG_FMT(
      COMMON,
      "Dolphin3DS, code {:08x}: video on core {}, sound, disc reads and the like on core "
      "{}",
      code_checksum, std::max(Common::CTR::GetVideoCore(), 0),
      std::max(Common::CTR::GetHelperCore(), 0));
  Dolphin3DS::LogCpuSpeed();

  Dolphin3DS::Present::EnterEmulationMode();
  s_stop_requested = false;
  // Draw at least every fourth frame.
  FrameSkip::s_max_skip = 3;
  DrawCode::Skipper::SetFile(GetCacheFile(entry, "Boost"));
  JitArm11::SetCodeFile(GetCacheFile(entry, "JIT"), code_checksum);

  Common::CTR::BackgroundLog::Start();
  if (!BootManager::BootCore(system, std::move(boot), wsi))
  {
    Common::CTR::BackgroundLog::Stop();
    Screen::Print("\x1b[31mBoot failed.\x1b[0m\nPress B.\n");
    WaitForKeys(KEY_B);
    Dolphin3DS::Present::LeaveEmulationMode();
    Screen::LeaveGameLayout();
    return;
  }

  // Speed is measured from emulated CPU time here rather than from Dolphin's own speed meter,
  // which needs two samples within one second and so goes blank below ~0.1% speed.
  constexpr u64 PANEL_INTERVAL_MS = 1000;
  // Reports of the speed and of what takes the time, in dolphin.log: the first after a minute, in
  // case the game doesn't get much further.
  constexpr u64 FIRST_PROFILE_MS = 60'000;
  constexpr u64 PROFILE_INTERVAL_MS = 300'000;
  constexpr size_t NUM_TRACE_ENTRIES = 200;
  static_assert(FrameSkip::NUM_PHASES <= CpuProfile::MAX_VIDEO_PHASES);
  CpuProfile::Start(&FrameSkip::s_phase);
  const auto get_progress = [&system]() -> LoadPanel::Progress {
    return {.seconds = double(osGetTime()) / 1000.0,
            .game_seconds = double(system.GetCoreTiming().GetTicks()) /
                            double(system.GetSystemTimers().GetTicksPerSecond()),
            .frames = Dolphin3DS::Present::GetFrameCount()};
  };
  u64 next_profile = osGetTime() + FIRST_PROFILE_MS;
  u64 last_tick = osGetTime();
  LoadPanel::Progress last_progress = get_progress();
  LoadPanel load_panel(last_progress);
  SelectButton select_button;
  const auto log_profile = [&](size_t num_trace_entries) {
    const auto trace = Dolphin3DS::TraceReport::Take(num_trace_entries);
    JitArm11::RequestProfile();
    load_panel.Log(get_progress());
    Dolphin3DS::TraceReport::Log(trace);
    next_profile = osGetTime() + PROFILE_INTERVAL_MS;
  };
  size_t logged_heap_use = 0;
  bool first_sample = true;
  std::array<u32, 3> last_input_counts{
      Common::CTR::InputDebug::s_device_reads.load(std::memory_order_relaxed),
      Common::CTR::InputDebug::s_gc_polls.load(std::memory_order_relaxed),
      Common::CTR::InputDebug::s_wii_updates.load(std::memory_order_relaxed)};
  while (aptMainLoop())
  {
    if (Dolphin3DS::Fatal::InProgress())
    {
      svcSleepThread(50'000'000LL);
      continue;
    }
    hidScanInput();
    const SelectButton::Action select = select_button.Update(osGetTime());
    if (select == SelectButton::Action::Hold)
      s_stop_requested = true;
    if (s_stop_requested)
      break;
    if (select == SelectButton::Action::Tap && IsJitRunning(system) &&
        DrawCode::Skipper::GetState() != DrawCode::State::Recording)
    {
      // First, a report about the time before that, to compare it with the next one.
      log_profile(NUM_TRACE_ENTRIES);
      DrawCode::Skipper::Toggle();
    }

    Core::HostDispatchJobs(system);
    if (Core::IsUninitialized(system))
      break;

    Dolphin3DS::Present::PresentPendingFrame();

    const u64 now = osGetTime();
    if (now - last_tick >= PANEL_INTERVAL_MS)
    {
      const LoadPanel::Progress progress = get_progress();
      const double seconds = std::max(progress.seconds - last_progress.seconds, 0.001);
      const double game_seconds = progress.game_seconds;
      const double speed = (game_seconds - last_progress.game_seconds) / seconds * 100.0;
      char line[64];
      if (first_sample)
      {
        std::snprintf(line, sizeof(line), "Speed --   Game time %u:%04.1f",
                      unsigned(game_seconds / 60), std::fmod(game_seconds, 60.0));
      }
      else
      {
        std::snprintf(line, sizeof(line), "Speed %.2f%%   Game time %u:%04.1f", speed,
                      unsigned(game_seconds / 60), std::fmod(game_seconds, 60.0));
      }
      Screen::SetPanelLine(2, line);

      const char* cpu = "interp";
      if (system.GetPowerPC().GetMode() == PowerPC::CoreMode::JIT)
        cpu = IsJitRunning(system) ? "JIT" : "cached";
      const char* video = "SW";
      if (SW::CTRGPU::IsRunning())
        video = SW::CTRGPU::IsDrawingVertices() ? "GPU" : "compat";
      Screen::SetPanelLine(
          1, fmt::format("{}  {}  {}  Hold SELECT to stop", is_wii ? "Wii" : "GC", cpu, video));
      ShowBoost(system);

      std::snprintf(line, sizeof(line), "Frames %lu (%.2f/s) Free %lu Heap %lu MB",
                    static_cast<unsigned long>(progress.frames),
                    double(progress.frames - last_progress.frames) / seconds,
                    static_cast<unsigned long>(osGetMemRegionFree(MEMREGION_APPLICATION) >> 20),
                    static_cast<unsigned long>(__ctru_heap_size >> 20));
      Screen::SetPanelLine(3, line);
      LogMemoryUse(&logged_heap_use);

      if (!first_sample)
      {
        load_panel.Update(progress);
      }
      else
      {
        std::string status;
        {
          std::lock_guard lk(s_status_lock);
          status = s_status_line;
        }
        Screen::SetPanelLine(4, status);
      }
      LogInput(is_wii, seconds, &last_input_counts);

      first_sample = false;
      last_progress = progress;
      last_tick = now;
    }
    if (now >= next_profile)
      log_profile(NUM_TRACE_ENTRIES);
    gspWaitForVBlank();
  }

  Screen::SetPanelLine(2, "Stopping...");
  if (s_stop_requested && !Core::IsUninitialized(system))
  {
    // For the log: what has taken the time since the last report, what happened in the last frames,
    // and what the picture on the screen is made of. The game has to draw one more for that, if it
    // can.
    constexpr u64 MAX_REPORT_TIME_MS = 3000;
    constexpr size_t MANY_TRACE_ENTRIES = 700;
    log_profile(MANY_TRACE_ENTRIES);
    SW::CTRGPU::RequestReport();
    const u64 start = osGetTime();
    while (SW::CTRGPU::IsReportPending() && osGetTime() - start < MAX_REPORT_TIME_MS)
    {
      Core::HostDispatchJobs(system);
      gspWaitForVBlank();
    }
  }
  // (Compiled code may take a few seconds.)
  Screen::SetPanelLine(2, "Stopping and saving, please wait...");
  Core::Stop(system);
  Core::Shutdown(system);
  CpuProfile::Stop();
  Common::CTR::BackgroundLog::Stop();
  FrameSkip::s_max_skip = 0;
  Dolphin3DS::Present::LeaveEmulationMode();
  Screen::LeaveGameLayout();
}

void DrawGameList(const std::vector<Dolphin3DS::GameList::Entry>& games, size_t cursor)
{
  consoleSelect(&s_bottom_console);
  consoleClear();
  std::printf("\x1b[36mGames in %s\x1b[0m\n\n", Dolphin3DS::Settings::GamesDir().c_str());
  if (games.empty())
  {
    std::printf(
        "No games found.\nCopy GameCube or Wii .iso/.rvz/.wbfs\nfiles to the folder above.\n");
  }
  constexpr size_t VISIBLE = 21;
  const size_t first = cursor >= VISIBLE ? cursor - VISIBLE + 1 : 0;
  for (size_t i = first; i < games.size() && i < first + VISIBLE; ++i)
  {
    const auto& game = games[i];
    std::printf("%s%-3s %.33s\x1b[0m\n", i == cursor ? "\x1b[47;30m" : "", game.platform.c_str(),
                game.title.c_str());
  }
  std::printf("\x1b[27;0HY: CPU %s   R: video %s", Dolphin3DS::Settings::CPUCoreName(),
              Dolphin3DS::Settings::RendererName());
  std::printf("\x1b[28;0HL: dual core %s", Dolphin3DS::Settings::DualCoreName());
  std::printf("\x1b[29;0HA: boot  X: rescan  START: exit");
}

void ShowTopScreenInfo(const Dolphin3DS::MemoryMode::MemoryInfo& memory)
{
  consoleSelect(&s_top_console);
  consoleClear();
  std::printf("\x1b[36m%s\x1b[0m\n%s\n\n", VERSION_STRING, Dolphin3DS::Settings::RootDir().c_str());
  std::printf("%s\n\n", Dolphin3DS::MemoryMode::Describe(memory).c_str());
  std::printf("Free memory: %lu MiB\n\n",
              static_cast<unsigned long>(osGetMemRegionFree(MEMREGION_APPLICATION) >> 20));
  std::printf("What to expect:\n"
              " - GameCube and Wii games start and run, but\n"
              "   well below full speed.\n"
              " - The bottom screen shows the speed.\n"
              " - Tap SELECT while a game runs to switch Boost\n"
              "   on, which makes it faster.\n\n"
              "If a game hangs or looks wrong, try the other\n"
              "settings below its name: dual core first, then\n"
              "the CPU and the video renderer.\n");
}
}  // namespace

namespace Dolphin3DS::Frontend
{
bool IsMenuOpen()
{
  return s_menu_open.load();
}

void RequestStop()
{
  s_stop_requested = true;
}

void SetStatusLine(const std::string& line)
{
  std::lock_guard lk(s_status_lock);
  s_status_line = line;
}
}  // namespace Dolphin3DS::Frontend

int main()
{
  gfxInitDefault();
  consoleInit(GFX_TOP, &s_top_console);
  consoleInit(GFX_BOTTOM, &s_bottom_console);
  Dolphin3DS::Fatal::Install(&s_bottom_console);

  // New 3DS: 804 MHz and the L2 cache.
  osSetSpeedupEnable(true);

  const Dolphin3DS::MemoryMode::MemoryInfo memory = Dolphin3DS::MemoryMode::Query();
  ShowTopScreenInfo(memory);

  if (CheckMemoryMode(memory))
  {
    gfxExit();
    Dolphin3DS::Fatal::MarkCleanExit();
    return 0;
  }

  PrepareStorage();

  std::string error;
  if (!Dolphin3DS::Settings::EnsureDirectories(&error))
  {
    PrintStatus("\x1b[31m%s\x1b[0m\n\nPress START to exit.\n", error);
    WaitForKeys(KEY_START);
    gfxExit();
    Dolphin3DS::Fatal::MarkCleanExit();
    return 1;
  }

  Dolphin3DS::ThreadHooks::Initialize();

  PrintStatus("Starting Dolphin...\n");
  UICommon::SetUserDirectory(Dolphin3DS::Settings::UserDir());
  Dolphin3DS::Settings::ApplyUserLayout();
  Dolphin3DS::Settings::PrepareLogFile();
  UICommon::Init();
  Dolphin3DS::Settings::EnableLogFile();
  Dolphin3DS::BottomScreen::InstallLogListener();
  Dolphin3DS::Settings::ApplyFirstRunDefaults();

  WindowSystemInfo wsi;
  wsi.type = WindowSystemType::Headless;
  UICommon::InitControllers(wsi);
  Dolphin3DS::Present::Initialize();

  std::vector<Dolphin3DS::GameList::Entry> games =
      Dolphin3DS::GameList::Scan(Dolphin3DS::Settings::GamesDir());
  size_t cursor = 0;
  DrawGameList(games, cursor);

  while (aptMainLoop())
  {
    if (Dolphin3DS::Fatal::InProgress())
    {
      svcSleepThread(50'000'000LL);
      continue;
    }
    hidScanInput();
    const u32 down = hidKeysDown();
    if (down & KEY_START)
      break;

    bool redraw = false;
    if ((down & KEY_DOWN) && cursor + 1 < games.size())
    {
      ++cursor;
      redraw = true;
    }
    if ((down & KEY_UP) && cursor > 0)
    {
      --cursor;
      redraw = true;
    }
    if (down & KEY_Y)
    {
      Dolphin3DS::Settings::CycleCPUCore();
      redraw = true;
    }
    if (down & KEY_R)
    {
      Dolphin3DS::Settings::CycleRenderer();
      redraw = true;
    }
    if (down & KEY_L)
    {
      Dolphin3DS::Settings::CycleDualCore();
      redraw = true;
    }
    if (down & KEY_X)
    {
      games = Dolphin3DS::GameList::Scan(Dolphin3DS::Settings::GamesDir());
      cursor = 0;
      redraw = true;
    }
    if ((down & KEY_A) && cursor < games.size())
    {
      RunGame(games[cursor], wsi);
      consoleInit(GFX_TOP, &s_top_console);
      ShowTopScreenInfo(memory);
      redraw = true;
    }
    if (redraw)
      DrawGameList(games, cursor);

    gfxFlushBuffers();
    gfxSwapBuffers();
    gspWaitForVBlank();
  }

  Dolphin3DS::Present::Shutdown();
  UICommon::ShutdownControllers();
  UICommon::Shutdown();
  Dolphin3DS::Storage::UnmountBundledFiles();
  gfxExit();
  Dolphin3DS::Fatal::MarkCleanExit();
  return 0;
}
