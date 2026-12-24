// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/PowerPC/DrawCode/Skipper.h"

#include <algorithm>
#include <iterator>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "Common/CTR/BackgroundLog.h"
#include "Common/CommonTypes.h"
#include "Common/FileUtil.h"
#include "Common/IOFile.h"
#include "Common/Logging/Log.h"
#include "Common/Timer.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HLE/HLE.h"
#include "Core/HW/GPFifo.h"
#include "Core/HW/SystemTimers.h"
#include "Core/PowerPC/DrawCode/CallRecord.h"
#include "Core/PowerPC/DrawCode/DrawFunctions.h"
#include "Core/PowerPC/DrawCode/FrameRecorder.h"
#include "Core/PowerPC/DrawCode/GameKnowledge.h"
#include "Core/PowerPC/JitArm11/JitArm11.h"
#include "Core/PowerPC/JitInterface.h"
#include "Core/PowerPC/MMU.h"
#include "Core/System.h"
#include "VideoCommon/BPMemory.h"
#include "VideoCommon/CommandProcessor.h"
#include "VideoCommon/FrameSkip.h"
#include "VideoCommon/OpcodeDecoding.h"

namespace DrawCode
{
namespace
{
void WriteLog(std::string text)
{
  Common::CTR::BackgroundLog::Write(Common::Log::LogType::POWERPC, std::move(text));
}

u32 CountFrames()
{
  return FrameSkip::s_frames_drawn.load(std::memory_order_relaxed) +
         FrameSkip::s_frames_skipped.load(std::memory_order_relaxed);
}

// It comes before what the knowledge saves.
struct FileHeader
{
  u16 is_on;
  u16 distance_s;  // 0 in older files
  float ratio;
};

// As long as the game has to wait for the time to pass, there's enough of it to draw.
bool HasTimeToSpare(u64 time, u64 spare_time)
{
  constexpr u64 MIN_SPARE_PART = 50;
  return spare_time >= time / MIN_SPARE_PART;
}
}  // namespace

std::string Skipper::s_file;
std::atomic<bool> Skipper::s_is_toggled{false};
std::atomic<State> Skipper::s_state{State::Off};
std::atomic<float> Skipper::s_percent{0};

void OnFrameEndHook(const Core::CPUThreadGuard& guard)
{
  // (Only this JIT has the hook.)
  static_cast<JitArm11*>(guard.GetSystem().GetJitInterface().GetCore())->OnFrameEnd();
}

Skipper::Skipper(Core::System& system) : m_system(system), m_knowledge(system.GetMMU())
{
  s_is_toggled = false;
  s_state = State::Off;
  s_percent = 0;
}

// --- Updates ---

bool Skipper::NeedsUpdate() const
{
  return m_has_doubts || m_has_failed || s_is_toggled.load(std::memory_order_relaxed) ||
         m_system.GetCoreTiming().GetTicks() >= m_next_check;
}

bool Skipper::Update()
{
  bool has_changed = m_next_check == 0 && Load();
  m_next_check =
      m_system.GetCoreTiming().GetTicks() + m_system.GetSystemTimers().GetTicksPerSecond() / 4;

  if (std::exchange(m_has_failed, false))
  {
    // It may be because of something that this has got wrong.
    WriteLog("Boost: off, because the game uses addresses that don't exist");
    m_knowledge.Clear();
    TurnOff(State::Failed);
    return true;
  }
  if (s_is_toggled.exchange(false, std::memory_order_relaxed))
  {
    if (m_is_on)
    {
      TurnOff(State::Off);
    }
    else
    {
      m_is_on = true;
      m_distance_ms = MIN_DISTANCE_MS;
      Learn("it was switched on");
    }
    return true;
  }
  if (!m_is_on)
    return false;

  has_changed |= std::exchange(m_has_doubts, false);
  MeasureFrames();
  if (const std::string reason = FindReasonToLearn(); !reason.empty())
  {
    Learn(reason);
    has_changed = true;
  }
  else
  {
    UpdateHook();
    if (has_changed)
      InvalidateCalls();
  }
  return has_changed;
}

void Skipper::UpdateHook()
{
  const u32 function = m_is_on ? m_knowledge.GetFrameEndFunction() : 0;
  // (All hooks are gone after the start of another program.)
  if (function == m_frame_end_function && (function == 0 || HLE::GetHookByAddress(function) != 0))
  {
    return;
  }
  if (m_frame_end_function != 0)
    HLE::UnPatch(m_system, FRAME_END_HOOK);
  m_frame_end_function = function;
  if (function != 0)
    HLE::Patch(m_system, function, FRAME_END_HOOK);
  m_num_bad_accesses = m_system.GetMMU().GetNumBadAccesses();
  m_num_skipped = 0;
}

void Skipper::InvalidateCalls()
{
  std::vector<u32> calls;
  if (m_is_on)
    calls = m_knowledge.GetSkippableCalls();
  std::vector<u32> changed;
  std::ranges::set_symmetric_difference(calls, m_skippable_calls, std::back_inserter(changed));
  for (const u32 return_address : changed)
    m_system.GetJitInterface().InvalidateICacheLine(return_address - 4);
  m_skippable_calls = std::move(calls);
}

void Skipper::TurnOff(State state)
{
  m_is_on = false;
  m_has_doubts = false;
  s_state = state;
  UpdateHook();
  InvalidateCalls();
  Save();
}

// --- Learning ---

void Skipper::MeasureFrames()
{
  constexpr u32 MIN_SHOWN_FRAMES = 8;
  constexpr u32 MIN_HIDDEN_FRAMES = 16;
  if (m_shown_frames.frames < MIN_SHOWN_FRAMES || m_hidden_frames.frames < MIN_HIDDEN_FRAMES)
    return;
  m_ratio = m_hidden_frames.GetAverage() / std::max(m_shown_frames.GetAverage(), 1.0f);
  m_shown_frames = m_hidden_frames = {};
  s_percent = std::max(1 - m_ratio, 0.0f) * 100;
  if (std::exchange(m_has_measured, true) || m_num_learned == 0)
    return;

  // Another look has to bring more than the seconds that it takes. In some games, there's little to
  // find.
  constexpr float MIN_IMPROVEMENT = 0.05f;
  constexpr float USELESS_RATIO = 0.85f;
  constexpr u64 USELESS_DISTANCE_MS = 240'000;
  m_ratio_after = m_ratio;
  if (m_ratio > USELESS_RATIO)
    m_distance_ms = std::max(m_distance_ms, USELESS_DISTANCE_MS);
  else if (m_ratio < m_ratio_before - MIN_IMPROVEMENT)
    m_distance_ms = MIN_DISTANCE_MS;
  Save();
  WriteLog(
      fmt::format("Boost: hidden frames take {:.0f}% of the time of others now, {:.0f}% before",
                  m_ratio * 100, m_ratio_before * 100));
}

std::string Skipper::FindReasonToLearn() const
{
  const u64 time_ms = Common::Timer::NowMs() - m_last_learned_ms;
  if (time_ms < MIN_DISTANCE_MS)
    return {};

  // The game may end its frames somewhere else now.
  constexpr u32 MAX_FRAMES_WITHOUT_END = 60;
  if (const u32 frames = CountFrames() - m_last_frame_count;
      frames > MAX_FRAMES_WITHOUT_END && time_ms >= m_distance_ms &&
      !HasTimeToSpare(Common::Timer::NowUs() - m_last_time_us,
                      FrameSkip::s_cpu_spare_us.load(std::memory_order_relaxed) - m_last_spare_us))
  {
    return fmt::format("there were {} frames without an end", frames);
  }

  // This is already good.
  constexpr float GOOD_RATIO = 0.4f;
  if (!m_has_measured || m_ratio < GOOD_RATIO)
    return {};
  // It could be another part of the game. New code alone doesn't mean much.
  constexpr float NEW_PART = 0.25f;
  constexpr float WORSE = 0.1f;
  constexpr u32 NEW_BLOCKS = 500;
  if (m_ratio > m_ratio_after + NEW_PART ||
      (time_ms >= m_distance_ms && m_ratio > m_ratio_after + WORSE) ||
      (time_ms >= 4 * m_distance_ms && m_new_blocks >= NEW_BLOCKS))
  {
    return fmt::format("hidden frames take {:.0f}% of the time of others, and there are {} new "
                       "blocks",
                       m_ratio * 100, m_new_blocks);
  }
  return {};
}

void Skipper::Learn(const std::string& reason)
{
  // The recorder doesn't know hooks.
  if (std::exchange(m_frame_end_function, 0) != 0)
    HLE::UnPatch(m_system, FRAME_END_HOOK);
  s_state = State::Recording;
  const u64 start = Common::Timer::NowMs();
  WriteLog(fmt::format("Boost: learning, because {}", reason));

  // There may be too little memory for this, which is no problem as long as it's known in advance.
  const char* error = "there isn't enough memory";
  std::unique_ptr<FrameRecorder> recorder;
  if (std::unique_ptr<u8[]>(new (std::nothrow) u8[CallRecord::MAX_MEMORY]))
  {
    recorder = std::make_unique<FrameRecorder>(m_system);
    error = recorder->Run();
  }
  const u64 recorded = Common::Timer::NowMs();
  if (error)
  {
    WriteLog(fmt::format("Boost: {} ({} ms{})", error, recorded - start,
                         recorder ? ", " + recorder->GetRecord().DescribeSize() : ""));
  }
  else
  {
    const CallRecord& record = recorder->GetRecord();
    const DrawFunctions functions(record.GetPaths(), record.GetUses(),
                                  [this](u32 address) { return m_knowledge.HasDrawn(address); });
    m_knowledge.Add(record, functions, recorder->GetFrameEndFunction());
    s_percent = functions.GetPercent();
    WriteLog(fmt::format("Drawing code: {:.1f}% can be skipped. {} ms for {} frames ({}), {} ms to "
                         "find it; {} functions and {} calls are known",
                         functions.GetPercent(), recorded - start, recorder->GetNumFrames(),
                         record.DescribeSize(), Common::Timer::NowMs() - recorded,
                         m_knowledge.GetNumFunctions(), m_knowledge.GetNumCalls()));
    LogResult(record, functions);
  }
  recorder.reset();

  UpdateHook();
  InvalidateCalls();
  // Less than this isn't worth much.
  constexpr float MIN_PERCENT = 5;
  s_state = m_knowledge.IsEmpty() || s_percent < MIN_PERCENT ? State::NothingFound : State::On;
  Save();

  ++m_num_learned;
  // Unless it turns out to have helped.
  m_distance_ms *= 2;
  m_ratio_before = m_ratio;
  StartToMeasure();
}

void Skipper::StartToMeasure()
{
  m_last_learned_ms = Common::Timer::NowMs();
  m_last_time_us = Common::Timer::NowUs();
  m_last_spare_us = FrameSkip::s_cpu_spare_us.load(std::memory_order_relaxed);
  m_last_frame_count = CountFrames();
  m_last_frame_end = 0;
  m_new_blocks = 0;
  m_has_measured = false;
  m_shown_frames = m_hidden_frames = {};
}

void Skipper::LogResult(const CallRecord& record, const DrawFunctions& functions)
{
  // They are long.
  constexpr u32 MAX_RECORDS = 4;
  if (m_num_learned >= MAX_RECORDS)
    return;
  // The log's lines have a limit.
  constexpr size_t MAX_MESSAGE = 3000;
  constexpr float MIN_PERCENT = 0.3f;
  const std::string description = functions.Describe(MIN_PERCENT);
  std::string_view rest = description;
  while (!rest.empty())
  {
    size_t size = rest.size();
    if (size > MAX_MESSAGE)
      size = rest.rfind('\n', MAX_MESSAGE);
    WriteLog(fmt::format("Drawing code, functions:{}", rest.substr(0, size)));
    rest.remove_prefix(size);
  }
  LogRecord(record);
}

bool Skipper::DoubtFunction(u32 return_address, u32 address, u32 called_function)
{
  const std::optional<u32> function = m_knowledge.DoubtFunction(return_address, address);
  if (!function)
    return false;
  m_has_doubts = true;
  constexpr u32 MAX_LOGGED = 50;
  if (m_num_doubts++ < MAX_LOGGED)
  {
    WriteLog(fmt::format("Boost: {:08x} has to run again, because it has called {:08x}", *function,
                         called_function));
  }
  return true;
}

// --- Frames ---

bool Skipper::ShouldSkip(u64 now, u64 frame_time, u64 spare_time) const
{
  if (HasTimeToSpare(frame_time, spare_time) ||
      m_num_skipped >= FrameSkip::s_max_skip.load(std::memory_order_relaxed))
  {
    return false;
  }
  // If it skips the next frame, there won't be another picture before the end of the one after
  // that.
  return m_num_skipped == 0 || now - m_last_drawn_us + 2 * frame_time <=
                                   FrameSkip::s_max_picture_time_us.load(std::memory_order_relaxed);
}

bool Skipper::OnFrameEnd()
{
  // While the game fills a display list, the end of the frame isn't what it looks like. And if the
  // game has loaded something else, this isn't one.
  if (!m_system.GetCommandProcessor().IsLinkedToGatherPipe() ||
      m_knowledge.GetFrameEndFunction() != m_frame_end_function)
  {
    return false;
  }
  if (m_system.GetMMU().GetNumBadAccesses() != m_num_bad_accesses)
  {
    // Something is missing now. A game that has worked before doesn't do this.
    m_has_failed = true;
    return false;
  }

  const auto& core_timing = m_system.GetCoreTiming();
  const u64 idle_ticks = core_timing.GetIdleTicks();
  const u64 busy_ticks = core_timing.GetTicks() - m_last_frame_end - idle_ticks + m_last_idle_ticks;
  if (IsFrameRecent())
  {
    FrameTimes& frames = m_num_skipped == 0 ? m_shown_frames : m_hidden_frames;
    frames.ticks += busy_ticks;
    ++frames.frames;
  }
  m_last_frame_end = core_timing.GetTicks();
  m_last_idle_ticks = idle_ticks;
  m_last_frame_count = CountFrames();

  const u64 now = Common::Timer::NowUs();
  const u64 spare = FrameSkip::s_cpu_spare_us.load(std::memory_order_relaxed);
  const u64 frame_time = now - std::exchange(m_last_time_us, now);
  const u64 spare_time = spare - std::exchange(m_last_spare_us, spare);
  if (m_num_skipped == 0)
    m_last_drawn_us = now;
  const bool skips = !m_has_doubts && ShouldSkip(now, frame_time, spare_time);
  m_num_skipped = skips ? m_num_skipped + 1 : 0;

  auto& gpfifo = m_system.GetGPFifo();
  const auto next_frame = skips ? FrameSkip::NextFrame::Skip : FrameSkip::NextFrame::Draw;
  gpfifo.Write8(static_cast<u8>(OpcodeDecoder::Opcode::GX_LOAD_BP_REG));
  gpfifo.Write32(BPMEM_NEXT_FRAME << 24 | static_cast<u32>(next_frame));
  return skips;
}

bool Skipper::IsFrameRecent() const
{
  const u64 max_age = m_system.GetSystemTimers().GetTicksPerSecond() / 8;
  return m_system.GetCoreTiming().GetTicks() - m_last_frame_end < max_age;
}

// --- The file ---

bool Skipper::Load()
{
  if (s_file.empty())
    return false;
  File::IOFile file(s_file, "rb");
  FileHeader header;
  if (!file || !file.ReadArray(&header, 1))
    return false;
  std::vector<u8> data(file.GetSize() - sizeof(header));
  if (!file.ReadBytes(data.data(), data.size()))
    return false;
  m_is_on = header.is_on != 0;
  // If the file comes from an older version, it learns everything again.
  if (m_knowledge.Load(data))
  {
    m_ratio_after = header.ratio;
    m_distance_ms = std::max(header.distance_s * u64(1000), MIN_DISTANCE_MS);
  }
  s_state = m_is_on ? State::On : State::Off;
  StartToMeasure();
  WriteLog(fmt::format("Boost: {}, {} functions and {} calls are known", m_is_on ? "on" : "off",
                       m_knowledge.GetNumFunctions(), m_knowledge.GetNumCalls()));
  return m_is_on;
}

void Skipper::Save() const
{
  if (s_file.empty())
    return;
  File::CreateFullPath(s_file);
  File::IOFile file(s_file, "wb");
  const u64 distance_s = std::min<u64>(m_distance_ms / 1000, std::numeric_limits<u16>::max());
  const FileHeader header{
      .is_on = m_is_on, .distance_s = static_cast<u16>(distance_s), .ratio = m_ratio_after};
  const std::vector<u8> data = m_knowledge.Save();
  if (!file || !file.WriteArray(&header, 1) || !file.WriteBytes(data.data(), data.size()))
    WriteLog(fmt::format("Boost: can't write {}", s_file));
}
}  // namespace DrawCode
