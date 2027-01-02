// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Dolphin3DS: Dolphin for the New Nintendo 3DS (homebrew, devkitARM/libctru).
//
// This has the way from the start to the game list, and what happens while a game runs. The screens
// are in Menu.h, GameScreen.h, and UI/.

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>
#include <malloc.h>

#include "Common/CTR/BackgroundLog.h"
#include "Common/CTR/CTRInclude.h"
#include "Common/CTR/CTRMemory.h"
#include "Common/CTR/Cores.h"
#include "Common/CTR/CpuProfile.h"
#include "Common/CTR/Firm.h"
#include "Common/CTR/InputDebug.h"
#include "Common/CTR/ProductTest.h"
#include "Common/CommonPaths.h"
#include "Common/CommonTypes.h"
#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Common/Logging/Log.h"
#include "Common/WindowSystemInfo.h"
#include "Core/Boot/Boot.h"
#include "Core/BootManager.h"
#include "Core/Config/MainSettings.h"
#include "Core/ConfigLoaders/BaseConfigLoader.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HW/DVD/ReadAhead.h"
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

#include "Dolphin3DS/BusyScreen.h"
#include "Dolphin3DS/CodeInfo.h"
#include "Dolphin3DS/Display.h"
#include "Dolphin3DS/Fatal.h"
#include "Dolphin3DS/Frontend.h"
#include "Dolphin3DS/GameList.h"
#include "Dolphin3DS/GameMenu.h"
#include "Dolphin3DS/GameScreen.h"
#include "Dolphin3DS/LogFile.h"
#include "Dolphin3DS/MemoryMode.h"
#include "Dolphin3DS/Menu.h"
#include "Dolphin3DS/Messages.h"
#include "Dolphin3DS/Present.h"
#include "Dolphin3DS/Settings.h"
#include "Dolphin3DS/Storage.h"
#include "Dolphin3DS/ThreadHooks.h"
#include "Dolphin3DS/TraceReport.h"
#include "Dolphin3DS/UI/Screens.h"

// The heap and linear heap sizes are managed by HeapCTR.cpp.

// libctru carves the main thread's stack out of the heap; its 32 KiB default is far too small for
// Dolphin's config loading and boot path, which run on this thread.
extern "C" ctru_u32 __stacksize__;
extern "C" ctru_u32 __ctru_heap_size;  // libctru; HeapCTR.cpp keeps it up to date.
// HeapCensus.cpp
extern "C" size_t Dolphin3DS_HeapCensus(char* out, size_t out_size, int max_entries,
                                        int max_callers);
ctru_u32 __stacksize__ = 1024 * 1024;

namespace CpuProfile = Common::CTR::CpuProfile;

namespace
{
std::atomic<bool> s_stop_requested{false};

// Returns false if the user wants to leave because there isn't enough memory.
bool CheckMemoryMode(const Dolphin3DS::MemoryMode::MemoryInfo& memory)
{
  using Dolphin3DS::UI::Button;
  if (Dolphin3DS::MemoryMode::HasExtendedMemory(memory))
    return true;

  const std::string text =
      fmt::format("Games need far more memory than the {} MB that this console has for them. "
                  "Dolphin3DS will not get far.",
                  memory.app_region_size >> 20);
  constexpr std::array BUTTONS{Button{6, 100, "B Try anyway"}, Button{214, 100, "START Exit"}};
  constexpr std::array<u32, 2> KEYS{KEY_B, KEY_START};
  return Dolphin3DS::Menu::Ask({.title = "This needs a New 3DS", .text = text, .details = {}},
                               BUTTONS, KEYS) == size_t{0};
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

// Where the time goes, and how much there is to do: for the bottom screen, and from time to time
// for dolphin.log.
class LoadReport
{
public:
  // How far the game has got, by this console's clock.
  struct Progress
  {
    double seconds;       // by the clock
    double game_seconds;  // by the game's own clock
    u32 frames;           // drawn
  };

  explicit LoadReport(const Progress& progress)
      : m_last(Read(progress)), m_last_logged(m_last), m_last_speed(progress)
  {
  }

  // About the time since the last call, for UI::DrawGameDetails(). Has to be called every second,
  // or so.
  std::vector<std::string> Update(const Progress& progress)
  {
    using CpuProfile::Activity;
    using CpuProfile::Event;
    using FrameSkip::Phase;
    const Interval interval{m_last, Read(progress)};
    const auto video = [&](Phase phase) { return interval.VideoShare(phase); };
    const auto cpu = [&](Activity activity) { return interval.CpuShare(activity); };

    std::vector<std::string> lines{
        fmt::format("Video {:.0f}%, drawn {:.0f}%, waits {:.0f}%, JIT {:.0f}%",
                    interval.Share(&Counters::video_us), interval.DrawnShare(),
                    interval.Share(&Counters::cpu_wait_us), interval.Share(&Counters::jit_us)),
        fmt::format("Game {:.0f}%, events {:.0f}%, sound {:.0f}%, interpreter {:.0f}%",
                    cpu(Activity::Game),
                    cpu(Activity::Events) + cpu(Activity::Memory) + cpu(Activity::Fifo),
                    cpu(Activity::Audio), cpu(Activity::Interpreter)),
        fmt::format("Commands {:.0f}%, state {:.0f}%, vertices {:.0f}%", video(Phase::Commands),
                    video(Phase::State), video(Phase::Vertices)),
        fmt::format("Textures {:.0f}%, copies {:.0f}%, 3DS GPU {:.0f}%", video(Phase::Textures),
                    video(Phase::Copies), video(Phase::GpuWait)),
        fmt::format("{:.0f} draws in {:.0f}, {:.1f}k triangles, {:.0f} textures",
                    interval.PerFrame(&Counters::draws), interval.PerFrame(&Counters::batches),
                    interval.PerFrame(&Counters::vertices) / 3000.0,
                    interval.PerFrame(&Counters::textures)),
        fmt::format("{:.0f}k commands/s, {:.0f} waits/s",
                    interval.PerSecond(&Counters::commands) / 1000.0, interval.WaitsPerSecond()),
    };
    // What slows the emulated CPU's core down: how many instructions it gets done in 1000 cycles,
    // and how many of these it waits for instructions and for data.
    const auto rates = CpuProfile::GetEventRates(CpuProfile::Core::EmulatedCpu);
    if (rates[size_t(Event::Instructions)] >= 0)
    {
      const auto rate = [&rates](Event event) { return double(rates[size_t(event)]) * 1000.0; };
      lines.push_back(fmt::format("Of 1000 cycles: {:.0f} done, {:.0f} code, {:.0f} data",
                                  rate(Event::Instructions), rate(Event::WaitingForInstructions),
                                  rate(Event::WaitingForData)));
    }
    m_last = interval.now;
    AddSpeed(progress);
    return lines;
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
        "{:.1f}%\n  Each frame: {:.0f} draws ({:.0f} kept) in {:.0f} batches and {:.1f} parts, "
        "{:.1f}k triangles, {:.1f} textures ({:.0f} tiles, {:.0f} by the other core)\n"
        "  {:.0f}k commands/s, FIFO {} KiB, {:.0f} KiB/s in {:.0f} pieces/s\n"
        "  The CPU waited {:.1f}% of the time:{}\n  Sound:{}\n  Disc:{}\n  Video core events {}",
        interval.Speed(), interval.Seconds(), interval.PerSecond(&Counters::frames_drawn),
        interval.PerSecond(&Counters::frames_drawn) + interval.PerSecond(&Counters::frames_skipped),
        SPEED_INTERVAL, m_speeds, interval.Share(&Counters::video_us),
        interval.VideoShare(Phase::Commands), interval.VideoShare(Phase::State),
        interval.VideoShare(Phase::Vertices), interval.VideoShare(Phase::Textures),
        interval.VideoShare(Phase::Copies), interval.VideoShare(Phase::GpuWait),
        interval.PerFrame(&Counters::draws), interval.PerFrame(&Counters::kept_draws),
        interval.PerFrame(&Counters::batches), interval.PerFrame(&Counters::gpu_parts),
        interval.PerFrame(&Counters::vertices) / 3000.0, interval.PerFrame(&Counters::textures),
        interval.PerFrame(&Counters::tiles), interval.PerFrame(&Counters::assistant_tiles),
        interval.PerSecond(&Counters::commands) / 1000.0,
        (fifo.CPEnd.load(std::memory_order_relaxed) -
         fifo.CPBase.load(std::memory_order_relaxed)) >>
            10,
        interval.PerSecond(&Counters::fifo_bytes) / 1024.0,
        interval.PerSecond(&Counters::fifo_pieces), interval.Share(&Counters::cpu_wait_us),
        interval.DescribeWaits(), interval.DescribeSound(), interval.DescribeDisc(),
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
    u32 kept_draws;
    u32 batches;
    u32 gpu_parts;
    u32 vertices;
    u32 textures;
    u32 tiles;
    u32 assistant_tiles;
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

    u32 disc_reads;
    u32 disc_missing_reads;
    u32 disc_kib_ahead;
    u32 disc_unused_kib;
    u32 disc_source_reads;
    u32 disc_source_us;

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
            .kept_draws = get(FrameSkip::s_kept_draws),
            .batches = get(FrameSkip::s_batches),
            .gpu_parts = get(FrameSkip::s_gpu_parts),
            .vertices = get(FrameSkip::s_vertices),
            .textures = get(FrameSkip::s_textures_converted),
            .tiles = get(FrameSkip::s_tiles_converted),
            .assistant_tiles = get(FrameSkip::s_assistant_tiles),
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
            .disc_reads = get(DVD::ReadAhead::s_reads),
            .disc_missing_reads = get(DVD::ReadAhead::s_missing_reads),
            .disc_kib_ahead = get(DVD::ReadAhead::s_kib_ahead),
            .disc_unused_kib = get(DVD::ReadAhead::s_unused_kib),
            .disc_source_reads = get(DVD::ReadAhead::s_source_reads),
            .disc_source_us = get(DVD::ReadAhead::s_source_us),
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
    std::string DescribeDisc() const
    {
      const u32 reads = now.disc_reads - before.disc_reads;
      const u32 missing = now.disc_missing_reads - before.disc_missing_reads;
      const u32 source_reads = now.disc_source_reads - before.disc_source_reads;
      return fmt::format(
          " {} reads, {:.1f}% of them ready, {} KiB read ahead, {} of them for "
          "nothing, {:.2f} ms for each of {} reads from the image",
          reads, (reads - missing) * 100.0 / std::max(reads, 1u),
          now.disc_kib_ahead - before.disc_kib_ahead, now.disc_unused_kib - before.disc_unused_kib,
          (now.disc_source_us - before.disc_source_us) / 1000.0 / std::max(source_reads, 1u),
          source_reads);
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

  Counters m_last;
  Counters m_last_logged;
  Progress m_last_speed;
  std::string m_speeds;  // since the last report
};

// Keeps the HOME button for Dolphin3DS as long as it exists. (Without the 3DS's own system there's
// nothing to keep it from.)
class HomeButton
{
public:
  HomeButton()
  {
    aptSetHomeAllowed(false);
    aptCheckHomePressRejected();  // forgets older ones
  }
  ~HomeButton() { aptSetHomeAllowed(true); }
  HomeButton(const HomeButton&) = delete;
  HomeButton& operator=(const HomeButton&) = delete;

  // After hidScanInput().
  static bool WasPressed()
  {
    if (Common::CTR::Firm::IsBareMetal())
      return (hidKeysDown() & Common::CTR::Firm::KEY_HOME) != 0;
    return aptCheckHomePressRejected();
  }
};

bool IsJitRunning(Core::System& system)
{
  if (system.GetPowerPC().GetMode() != PowerPC::CoreMode::JIT)
    return false;
  const CPUCoreBase* const core = system.GetJitInterface().GetCore();
  return core && std::string_view(core->GetName()) == "JitArm11";
}

// On the screen, Core/PowerPC/DrawCode is called "Boost".
Dolphin3DS::UI::Boost GetBoost(Core::System& system)
{
  using Dolphin3DS::UI::Boost;
  using DrawCode::State;
  if (!IsJitRunning(system))
    return Boost::NeedsJit;
  switch (DrawCode::Skipper::GetState())
  {
  case State::Off:
    return Boost::Off;
  case State::Recording:
    return Boost::Watching;
  case State::On:
    return Boost::On;
  case State::NothingFound:
    return Boost::NothingFound;
  case State::Failed:
    return Boost::Failed;
  }
  return Boost::Off;
}

// What the bottom screen shows while a game runs.
class GameMonitor
{
public:
  GameMonitor(Core::System& system, const Dolphin3DS::GameList::Entry& game)
      : m_system(system), m_shows_details(Dolphin3DS::Settings::ShowsDetails())
  {
    m_status.title = game.title;
    m_status.platform = game.platform;
    ShowActivity("Loading ...",
                 "A big game takes a moment to start.\n\nHOME opens the menu while it runs.");
  }

  // What Dolphin does instead of running the game.
  void ShowActivity(std::string activity, std::string text)
  {
    m_status.activity = std::move(activity);
    m_status.activity_text = std::move(text);
    m_screen.Show({.status = m_status, .numbers = {}, .menu = {}});
  }

  bool ShowsDetails() const { return m_shows_details; }
  void SetShowsDetails(bool shows_details) { m_shows_details = shows_details; }

  void ShowMenu(const Dolphin3DS::GameMenu& menu)
  {
    m_screen.Show({.status = m_status, .numbers = {}, .menu = menu});
  }
  // The time in the menu doesn't count, and what was on the screen before comes back at once.
  void LeaveMenu()
  {
    m_last_frame_time = osGetTime();
    m_last_progress.reset();
    m_screen.Show(m_contents);
  }

  // Every second, or so.
  void Update(const LoadReport::Progress& progress, std::vector<std::string> numbers)
  {
    WatchFrames();
    m_status.activity.clear();
    if (m_last_progress)
      SetSpeed(progress);
    m_last_progress = progress;
    m_status.boost = GetBoost(m_system);
    m_status.boost_percent = static_cast<int>(std::lround(DrawCode::Skipper::GetPercent()));
    m_status.warning = FindProblem();

    if (m_shows_details)
    {
      numbers.push_back(fmt::format("{} frames, {} MB free, heap {} MB", progress.frames,
                                    osGetMemRegionFree(MEMREGION_APPLICATION) >> 20,
                                    __ctru_heap_size >> 20));
    }
    else
    {
      numbers.clear();
    }
    m_contents = {.status = m_status, .numbers = std::move(numbers), .menu = {}};
    m_screen.Show(m_contents);
  }

  // For how long the game hasn't shown a new picture.
  u64 GetTimeWithoutFrame() const { return osGetTime() - m_last_frame_time; }

private:
  void WatchFrames()
  {
    const u32 frames = FrameSkip::s_frames_drawn.load(std::memory_order_relaxed) +
                       FrameSkip::s_frames_skipped.load(std::memory_order_relaxed);
    const bool is_recording = GetBoost(m_system) == Dolphin3DS::UI::Boost::Watching;
    if (frames != m_frames || frames == 0 || is_recording)
    {
      m_frames = frames;
      m_last_frame_time = osGetTime();
    }
  }

  void SetSpeed(const LoadReport::Progress& progress)
  {
    const double seconds = std::max(progress.seconds - m_last_progress->seconds, 0.001);
    const double speed = (progress.game_seconds - m_last_progress->game_seconds) / seconds * 100.0;
    m_status.speed = static_cast<int>(std::lround(speed));
    m_status.frames_per_second =
        static_cast<int>(std::lround((progress.frames - m_last_progress->frames) / seconds));

    std::vector<u8>& history = m_status.speed_history;
    if (history.size() == Dolphin3DS::UI::SPEED_HISTORY_SIZE)
      history.erase(history.begin());
    history.push_back(static_cast<u8>(std::clamp(*m_status.speed, 0, 255)));
  }

  std::string FindProblem()
  {
    if (std::string problem = Dolphin3DS::Messages::GetNewestProblem(); !problem.empty())
      return problem;

    // Games show new pictures all the time, also while they load something.
    constexpr u64 MAX_TIME_WITHOUT_FRAME_MS = 15'000;
    const u64 time = GetTimeWithoutFrame();
    if (time < MAX_TIME_WITHOUT_FRAME_MS)
      return {};
    return fmt::format("The game has not shown a new picture for {} seconds. If it is "
                       "frozen, press HOME and close it. The file dolphin.log then says where it "
                       "got stuck.",
                       time / 1000);
  }

  Core::System& m_system;
  bool m_shows_details;
  Dolphin3DS::UI::GameStatus m_status;
  std::optional<LoadReport::Progress> m_last_progress;
  u32 m_frames = 0;
  u64 m_last_frame_time = osGetTime();
  Dolphin3DS::GameScreen::Contents m_contents;
  Dolphin3DS::GameScreen m_screen;
};

// For things that Dolphin finds out about a game, and would have to find out again without them.
std::string GetCacheFile(const Dolphin3DS::GameList::Entry& entry, std::string_view folder)
{
  if (entry.game_id.empty())
    return {};
  return fmt::format("{}{}/{}.bin", File::GetUserPath(D_CACHE_IDX), folder, entry.game_id);
}

// Where the memory went: the heap, and the big blocks (emulated RAM, ARAM, FIFO). (This can take
// some milliseconds, as mallinfo() looks at each free piece of the heap.)
void LogMemoryUse()
{
  const struct mallinfo heap = mallinfo();
  NOTICE_LOG_FMT(COMMON,
                 "Memory: {} KiB free, heap {} KiB with {} KiB in use and {} free pieces, of them "
                 "{} KiB at its end, big blocks {} KiB, linear {} KiB free",
                 osGetMemRegionFree(MEMREGION_APPLICATION) >> 10, __ctru_heap_size >> 10,
                 heap.uordblks >> 10, heap.ordblks, heap.keepcost >> 10,
                 Common::CTR::GetLargeBlockTotal() >> 10, linearSpaceFree() >> 10);
  if (Common::CTR::Firm::IsBareMetal())
  {
    NOTICE_LOG_FMT(COMMON, "Screens: {}", Common::CTR::Firm::DescribeDisplays());
    NOTICE_LOG_FMT(COMMON, "Time to read from memory: {}", Common::CTR::Firm::DescribeMemory());
  }
}

// The same, and which allocations fill the heap, each time that has grown by a good bit.
void LogHeapGrowth(size_t* logged_heap_size)
{
  constexpr size_t STEP = 4 * 1024 * 1024;
  if (__ctru_heap_size < *logged_heap_size + STEP)
    return;
  *logged_heap_size = __ctru_heap_size;
  LogMemoryUse();
  static char census[4096];
  Dolphin3DS_HeapCensus(census, sizeof(census), 24, 6);
  NOTICE_LOG_FMT(COMMON, "Memory: {}", census);
}

void LogCardUse(std::string_view what, u64 start)
{
  const Dolphin3DS::Storage::CardUse use = Dolphin3DS::Storage::TakeCardUse();
  NOTICE_LOG_FMT(
      COMMON, "{} took {} ms, of it the SD card {} ms for {} requests, up to {} ms for one: {}",
      what, osGetTime() - start, use.time_ms, use.num_answers, use.longest_ms, use.longest);
}

bool s_is_ready_for_games = false;

// Does what the first game needs, but not the list of games. Returns false if something is missing.
// (Tools/Dolphin3DS/elf/start.cpp looks for this function in the finished app.)
[[gnu::noinline]] bool PrepareForGames(const WindowSystemInfo& wsi)
{
  if (s_is_ready_for_games)
    return true;
  const u64 start = osGetTime();
  // (What the list of games has asked for isn't a part of this.)
  Dolphin3DS::Storage::TakeCardUse();
  if (!Dolphin3DS::Storage::MountBundledFiles())
  {
    ERROR_LOG_FMT(COMMON, "Dolphin's own files are missing. Install the CIA of Dolphin3DS again, "
                          "which has them inside.");
    return false;
  }
  ConfigLoaders::LoadSYSCONF();
  UICommon::InitControllers(wsi);
  LogCardUse("Getting ready for games", start);
  NOTICE_LOG_FMT(COMMON, "Multiplications right behind reads from memory: {}",
                 Common::CTR::DescribeLostProducts());
  s_is_ready_for_games = true;
  return true;
}

void RunGame(const Dolphin3DS::GameList::Entry& entry, const WindowSystemInfo& wsi)
{
  namespace Menu = Dolphin3DS::Menu;
  auto& system = Core::System::GetInstance();

  std::unique_ptr<BootParameters> boot = BootParameters::GenerateFromFile(entry.path);
  if (!boot)
  {
    Menu::ShowMessage("File not found", Dolphin3DS::Storage::GetVisiblePath(entry.path));
    return;
  }

  // If something hangs while the game starts, the .firm shows what.
  constexpr u32 MAX_SILENCE = 20;
  Common::CTR::Firm::SetStillRuns(MAX_SILENCE);
  Dolphin3DS::Messages::Clear();
  const bool is_wide =
      Dolphin3DS::Settings::GetResolution() == Dolphin3DS::Settings::Resolution::Wide &&
      Dolphin3DS::Settings::GetGraphics() != Dolphin3DS::Settings::Graphics::Software;
  Dolphin3DS::Present::EnterEmulationMode(is_wide, [&entry](Dolphin3DS::UI::Canvas& canvas) {
    Dolphin3DS::UI::DrawLoading(canvas, entry.title);
  });
  std::optional<GameMonitor> monitor(std::in_place, system, entry);
  const u32 first_frame = Dolphin3DS::Present::GetFrameCount();

  Dolphin3DS::LogFile::Open();
  const u32 code_checksum = Dolphin3DS::CodeInfo::GetChecksum();
  NOTICE_LOG_FMT(
      COMMON,
      "Dolphin3DS{}, code {:08x}: video on core {}, sound on core {}, disc reads and the like on "
      "core {}",
      Common::CTR::Firm::IsBareMetal() ? " bare metal" : "", code_checksum,
      std::max(Common::CTR::GetVideoCore(), 0), std::max(Common::CTR::GetSoundCore(), 0),
      std::max(Common::CTR::GetHelperCore(), 0));

  s_stop_requested = false;
  // Draw at least every fourth frame.
  FrameSkip::s_max_skip = 3;
  DVD::ReadAhead::SetFile(GetCacheFile(entry, "Disc"));
  DrawCode::Skipper::SetFile(GetCacheFile(entry, "Boost"));
  // (The code from one of the two versions doesn't fit the memory of the other.)
  JitArm11::SetCodeFile(GetCacheFile(entry, Common::CTR::Firm::IsBareMetal() ? "JIT-firm" : "JIT"),
                        code_checksum);

  Common::CTR::BackgroundLog::Start();
  if (!PrepareForGames(wsi) || !BootManager::BootCore(system, std::move(boot), wsi))
  {
    Common::CTR::Firm::SetStillRuns(0);
    Common::CTR::BackgroundLog::Stop();
    monitor.reset();
    Dolphin3DS::Present::LeaveEmulationMode();
    Menu::ShowGame(entry);
    Menu::ShowMessage("The game did not start", Dolphin3DS::Messages::GetNewestProblem());
    return;
  }

  // Speed is measured from emulated CPU time here rather than from Dolphin's own speed meter,
  // which needs two samples within one second and so goes blank below ~0.1% speed.
  constexpr u64 STATUS_INTERVAL_MS = 1000;
  // Reports of the speed and of what takes the time, in dolphin.log: the first after a minute, in
  // case the game doesn't get much further.
  constexpr u64 FIRST_PROFILE_MS = 60'000;
  constexpr u64 PROFILE_INTERVAL_MS = 300'000;
  constexpr size_t NUM_TRACE_ENTRIES = 200;
  // After this time without a new picture, it says what the game is doing.
  constexpr u64 FROZEN_MS = 10'000;
  static_assert(FrameSkip::NUM_PHASES <= CpuProfile::MAX_VIDEO_PHASES);
  CpuProfile::Start(&FrameSkip::s_phase);
  // How long the game has been paused.
  u64 paused_ms = 0;
  const auto get_progress = [&system, &paused_ms]() -> LoadReport::Progress {
    // Until the game starts, its clock still has the time of the last one.
    const u64 ticks =
        Core::GetState(system) == Core::State::Starting ? 0 : system.GetCoreTiming().GetTicks();
    return {.seconds = double(osGetTime() - paused_ms) / 1000.0,
            .game_seconds = double(ticks) / double(system.GetSystemTimers().GetTicksPerSecond()),
            .frames = Dolphin3DS::Present::GetFrameCount()};
  };
  u64 next_profile = osGetTime() + FIRST_PROFILE_MS;
  u64 last_tick = osGetTime();
  LoadReport load_report(get_progress());
  auto home_button = std::make_optional<HomeButton>();
  const auto log_state = [&](size_t num_trace_entries) {
    const auto trace = Dolphin3DS::TraceReport::Take(num_trace_entries);
    load_report.Log(get_progress());
    LogMemoryUse();
    Dolphin3DS::TraceReport::Log(trace);
  };
  const auto log_profile = [&] {
    JitArm11::RequestProfile();
    log_state(NUM_TRACE_ENTRIES);
    next_profile = osGetTime() + PROFILE_INTERVAL_MS;
  };
  bool is_frozen = false;
  // Someone who stops a frozen game doesn't always wait until it's in the log.
  constexpr u64 MAYBE_FROZEN_MS = 2000;
  std::optional<Dolphin3DS::GameMenu> menu;
  u64 menu_start = 0;
  bool has_changed_settings = false;
  const auto has_boost = [&system] {
    using Dolphin3DS::UI::Boost;
    const Boost boost = GetBoost(system);
    return boost == Boost::Watching || boost == Boost::On || boost == Boost::NothingFound;
  };
  const auto open_menu = [&] {
    menu_start = osGetTime();
    Dolphin3DS::Display::SetGameIsRunning(false);
    // (A game that's stuck may not be able to stop for the menu either.)
    if (monitor->GetTimeWithoutFrame() < MAYBE_FROZEN_MS)
      Core::SetState(system, Core::State::Paused);
    menu.emplace(
        Dolphin3DS::GameMenu::Options{.boost = has_boost(), .details = monitor->ShowsDetails()},
        IsJitRunning(system));
  };
  const auto leave_menu = [&] {
    const Dolphin3DS::GameMenu::Options options = menu->GetOptions();
    has_changed_settings |= menu->HasChangedSettings();
    menu.reset();
    Dolphin3DS::Display::SetGameIsRunning(true);
    const u64 now = osGetTime();
    paused_ms += now - menu_start;
    next_profile += now - menu_start;
    last_tick += now - menu_start;
    monitor->SetShowsDetails(options.details);
    monitor->LeaveMenu();
    if (options.boost != has_boost() && GetBoost(system) != Dolphin3DS::UI::Boost::Watching)
    {
      // First, a report about the time before that, to compare it with the next one.
      log_profile();
      DrawCode::Skipper::Toggle();
    }
    if (Core::GetState(system) == Core::State::Paused)
      Core::SetState(system, Core::State::Running);
  };
  Dolphin3DS::Display::SetGameIsRunning(true);
  size_t logged_heap_size = 0;
  std::array<u32, 3> last_input_counts{
      Common::CTR::InputDebug::s_device_reads.load(std::memory_order_relaxed),
      Common::CTR::InputDebug::s_gc_polls.load(std::memory_order_relaxed),
      Common::CTR::InputDebug::s_wii_updates.load(std::memory_order_relaxed)};
  bool is_starting = true;
  while (aptMainLoop())
  {
    if (is_starting)
    {
      is_starting = Dolphin3DS::Present::GetFrameCount() == first_frame;
      Common::CTR::Firm::SetStillRuns(is_starting ? MAX_SILENCE : 0);
    }
    if (Dolphin3DS::Fatal::InProgress())
    {
      svcSleepThread(50'000'000LL);
      continue;
    }
    hidScanInput();
    if (home_button->WasPressed())
    {
      if (menu)
        leave_menu();
      else
        open_menu();
    }
    else if (menu)
    {
      const Dolphin3DS::GameMenu::Action action = menu->Update();
      if (action != Dolphin3DS::GameMenu::Action::None)
        leave_menu();
      if (action == Dolphin3DS::GameMenu::Action::Close)
        s_stop_requested = true;
    }
    if (menu && menu->TakeChange())
      monitor->ShowMenu(*menu);
    if (s_stop_requested)
      break;

    Core::HostDispatchJobs(system);
    if (Core::IsUninitialized(system))
      break;

    Dolphin3DS::Present::PresentPendingFrame();
    SW::CTRGPU::ShowFinishedPicture();

    if (menu)
    {
      gspWaitForVBlank();
      continue;
    }

    const u64 now = osGetTime();
    if (now - last_tick >= STATUS_INTERVAL_MS)
    {
      const LoadReport::Progress progress = get_progress();
      monitor->Update(progress, load_report.Update(progress));
      const bool was_frozen = std::exchange(is_frozen, monitor->GetTimeWithoutFrame() >= FROZEN_MS);
      if (is_frozen && !was_frozen)
      {
        JitArm11::RequestGameState(true);
        log_profile();
      }
      LogHeapGrowth(&logged_heap_size);
      LogInput(entry.platform == "Wii", double(now - last_tick) / 1000.0, &last_input_counts);
      last_tick = now;
    }
    if (now >= next_profile)
      log_profile();
    gspWaitForVBlank();
  }

  Common::CTR::Firm::SetStillRuns(0);
  const bool has_stopped_by_itself = !s_stop_requested && !aptShouldClose();
  DrawCode::Skipper::SetFrozen(is_frozen);
  Dolphin3DS::Display::SetGameIsRunning(false);
  monitor->ShowActivity("Closing ...", "The list of games comes back in a moment.");
  if (s_stop_requested && !Core::IsUninitialized(system))
  {
    // For the log: what happened in the last frames, and what the picture on the screen is made of.
    // The game has to draw one more for that, if it can do so quickly. (The JIT reports what has
    // taken the time when it shuts down.)
    constexpr u64 MAX_REPORT_TIME_MS = 300;
    constexpr size_t MANY_TRACE_ENTRIES = 700;
    JitArm11::RequestGameState(!is_frozen && monitor->GetTimeWithoutFrame() >= MAYBE_FROZEN_MS);
    log_state(MANY_TRACE_ENTRIES);
    SW::CTRGPU::RequestReport();
    const u64 start = osGetTime();
    while (SW::CTRGPU::IsReportPending() && osGetTime() - start < MAX_REPORT_TIME_MS)
    {
      Core::HostDispatchJobs(system);
      gspWaitForVBlank();
    }
  }
  Core::Stop(system);
  Core::Shutdown(system);
  CpuProfile::Stop();
  Common::CTR::BackgroundLog::Stop();
  FrameSkip::s_max_skip = 0;
  monitor.reset();
  home_button.reset();
  if (has_changed_settings)
    Dolphin3DS::Settings::Save();
  Dolphin3DS::Present::LeaveEmulationMode();

  if (const std::string problem = Dolphin3DS::Messages::GetNewestProblem();
      has_stopped_by_itself && !problem.empty())
  {
    Menu::ShowGame(entry);
    Menu::ShowMessage("The game has stopped", problem);
  }
}

// Does only what the list of games needs: the SD card takes several milliseconds for each request.
// Returns false (with an error message on the screen) if Dolphin can't run.
bool StartDolphin(u64 start)
{
  namespace Settings = Dolphin3DS::Settings;
  namespace Storage = Dolphin3DS::Storage;
  std::string error;
  {
    Dolphin3DS::BusyScreen screen("Starting ...", Dolphin3DS::BusyScreen::Appears::Later);
    screen.SetStep("Looking at the folders on the SD card");
    // An earlier build may have set them up (unpacked Sys/, data in User/).
    Storage::MigrateOldLayout([&screen](const std::string& text) { screen.SetStep(text); });
    if (Settings::EnsureDirectories(&error))
    {
      screen.SetStep("Reading the settings");
      Dolphin3DS::ThreadHooks::Initialize();
      UICommon::SetUserDirectory(Settings::UserDir());
      Settings::ApplyUserLayout();
      // Dolphin looks for more files with settings than there are.
      Storage::LookInto(Settings::ConfigDir());
      UICommon::Init();
      Dolphin3DS::LogFile::ListenToLog();
      Dolphin3DS::Messages::ListenToLog();
      Settings::ApplyDefaultsOnce();
      Settings::SetStretchesPicture(Settings::StretchesPicture());
      Dolphin3DS::Display::UpdateBrightness();
      Dolphin3DS::Present::Initialize();
      LogCardUse("The start of Dolphin3DS", start);
      return true;
    }
  }
  Dolphin3DS::Menu::ShowMessage("Dolphin3DS cannot start", error);
  return false;
}

void StopDolphin()
{
  JitArm11::WaitForCodeFile();
  Dolphin3DS::Present::Shutdown();
  if (s_is_ready_for_games)
    UICommon::ShutdownControllers();
  UICommon::Shutdown();
  // Only games make Dolphin create folders.
  if (s_is_ready_for_games)
    Dolphin3DS::Storage::RemoveUnusedFolders();
  Dolphin3DS::Storage::UnmountBundledFiles();
  s_is_ready_for_games = false;
}

// Shows the menu until the user starts a game, which is returned, or leaves Dolphin3DS.
std::optional<Dolphin3DS::GameList::Entry> ChooseGame()
{
  if (Dolphin3DS::Storage::WasCardFull())
  {
    Dolphin3DS::Menu::ShowMessage("The SD card is full",
                                  "Something could not be saved. Please make some room on the SD "
                                  "card, or you can lose your progress in games.");
  }
  return Dolphin3DS::Menu::ChooseGame();
}
}  // namespace

namespace Dolphin3DS::Frontend
{
void RequestStop()
{
  s_stop_requested = true;
}
}  // namespace Dolphin3DS::Frontend

int main()
{
  const u64 start = osGetTime();
  Dolphin3DS::Storage::WatchCard();
  Dolphin3DS::Display::Initialize();
  Dolphin3DS::Fatal::Install();
  Dolphin3DS::Menu::ShowWelcome();

  // New 3DS: 804 MHz and the L2 cache.
  osSetSpeedupEnable(true);

  if (CheckMemoryMode(Dolphin3DS::MemoryMode::Query()) && StartDolphin(start))
  {
    WindowSystemInfo wsi;
    wsi.type = WindowSystemType::Headless;
    while (const std::optional<Dolphin3DS::GameList::Entry> game = ChooseGame())
      RunGame(*game, wsi);
    StopDolphin();
  }

  Dolphin3DS::Display::Shutdown();
  Dolphin3DS::Fatal::MarkCleanExit();
  return 0;
}
