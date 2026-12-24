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
  u8 is_on;
  u8 is_careful;   // 0 in older files
  u16 distance_s;  // the same
  float ratio;
};

constexpr u32 MAX_LOGGED_DOUBTS = 50;
// If a frame takes longer than a second divided by this, in emulated time, the game does something
// else, such as loading.
constexpr u64 LONG_FRAME = 8;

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
std::atomic<bool> Skipper::s_is_frozen{false};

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
  s_is_frozen = false;
}

Skipper::~Skipper()
{
  if (!s_is_frozen.load(std::memory_order_relaxed) || !m_is_on || m_knowledge.IsEmpty())
    return;
  // It may be because of something that this has got wrong. Then the game would never get any
  // further.
  m_is_on = StopSkippingPreparations();
  WriteLog(fmt::format("Boost: {} the next time, because the game was frozen",
                       m_is_on ? "only for drawing code" : "off"));
  Save();
}

// --- Updates ---

bool Skipper::WantsToChange() const
{
  return m_has_failed || m_has_unknown_calls || !m_doubted_functions.empty() ||
         !m_reason_to_learn.empty() || s_is_toggled.load(std::memory_order_relaxed);
}

bool Skipper::NeedsUpdate() const
{
  return (WantsToChange() && IsQuiet()) || m_system.GetCoreTiming().GetTicks() >= m_next_check;
}

bool Skipper::Update()
{
  bool has_changed = m_next_check == 0 && Load();
  m_next_check =
      m_system.GetCoreTiming().GetTicks() + m_system.GetSystemTimers().GetTicksPerSecond() / 4;
  if (m_is_on && m_reason_to_learn.empty())
  {
    MeasureFrames();
    m_reason_to_learn = FindReasonToLearn();
  }
  if (!IsQuiet())
    return false;

  if (std::exchange(m_has_failed, false))
  {
    Fail();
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
      m_is_careful = false;
      m_distance_ms = MIN_DISTANCE_MS;
      Learn("it was switched on");
    }
    return true;
  }
  if (!m_is_on)
    return false;

  has_changed |= ApplyDoubts();
  if (!m_reason_to_learn.empty())
  {
    Learn(std::exchange(m_reason_to_learn, {}));
    return true;
  }
  UpdateHook();
  if (has_changed)
    InvalidateChecks();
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
}

void Skipper::InvalidateChecks()
{
  const auto update = [this](std::vector<Check>* checks, std::vector<Check> new_checks,
                             u32 offset) {
    std::ranges::sort(new_checks);
    std::vector<Check> changed;
    std::ranges::set_symmetric_difference(new_checks, *checks, std::back_inserter(changed));
    for (const Check& check : changed)
      m_system.GetJitInterface().InvalidateICacheLine(check.address - offset);
    *checks = std::move(new_checks);
  };
  // (The call is the instruction before its return address.)
  update(&m_call_checks, m_is_on ? m_knowledge.GetCallChecks() : std::vector<Check>(), sizeof(u32));
  update(&m_function_checks, m_is_on ? m_knowledge.GetFunctionChecks() : std::vector<Check>(), 0);
  m_plans_ahead = m_is_on && m_knowledge.HasCallsForNextPicture();
}

void Skipper::TurnOff(State state)
{
  m_is_on = false;
  m_doubted_functions.clear();
  m_has_unknown_calls = false;
  m_reason_to_learn.clear();
  s_state = state;
  UpdateHook();
  InvalidateChecks();
  Save();
}

// --- Doubts ---

// The game uses addresses that don't exist. It may be because of something that this has got wrong.
void Skipper::Fail()
{
  const bool goes_on = StopSkippingPreparations();
  m_knowledge.Clear();
  if (!goes_on)
  {
    WriteLog("Boost: off, because the game uses addresses that don't exist");
    TurnOff(State::Failed);
    return;
  }
  WriteLog("Boost: only for drawing code from now on, because the game uses addresses that don't "
           "exist");
  Learn("what it knew was wrong");
}

// These are the more likely cause when something goes wrong.
bool Skipper::StopSkippingPreparations()
{
  if (m_is_careful || !m_knowledge.HasPreparations())
    return false;
  m_is_careful = true;
  m_knowledge.DoubtPreparations();
  return true;
}

bool Skipper::DoubtFunction(u32 return_address, u32 address, u32 called_function)
{
  const std::optional<u32> function = m_knowledge.FindSkippableFunction(return_address, address);
  if (!function)
    return false;
  if (std::ranges::contains(m_doubted_functions, *function))
    return true;
  m_doubted_functions.push_back(*function);
  if (m_num_doubts++ < MAX_LOGGED_DOUBTS)
  {
    WriteLog(fmt::format("Boost: {:08x} has to run again, because it has called {:08x}", *function,
                         called_function));
  }
  return true;
}

void Skipper::OnUnknownCall(u32 function)
{
  if (std::exchange(m_has_unknown_calls, true) || m_num_doubts++ >= MAX_LOGGED_DOUBTS)
    return;
  WriteLog(fmt::format("Boost: only for drawing code now, because {:08x} was called from somewhere "
                       "else",
                       function));
}

bool Skipper::ApplyDoubts()
{
  const bool has_unknown_calls = std::exchange(m_has_unknown_calls, false);
  if (has_unknown_calls)
    m_knowledge.DoubtPreparations();
  const std::vector<u32> functions = std::exchange(m_doubted_functions, {});
  for (const u32 function : functions)
    m_knowledge.DoubtFunction(function);
  return has_unknown_calls || !functions.empty();
}

std::optional<CallKind> Skipper::GetFunctionCheck(u32 function) const
{
  if (!HasFunctionCheck(function, sizeof(u32)))
    return {};
  return m_knowledge.GetFunctionCheck(function);
}

bool Skipper::HasFunctionCheck(u32 address, u32 size) const
{
  const auto check = std::ranges::lower_bound(m_function_checks, address, {}, &Check::address);
  return check != m_function_checks.end() && check->address - address < size;
}

// --- Learning ---

void Skipper::MeasureFrames()
{
  constexpr u32 MIN_FULL_FRAMES = 4;
  constexpr u32 MIN_REDUCED_FRAMES = 16;
  if (m_full_frames.frames < MIN_FULL_FRAMES || m_reduced_frames.frames < MIN_REDUCED_FRAMES)
    return;
  m_ratio = m_reduced_frames.GetAverage() / std::max(m_full_frames.GetAverage(), 1.0f);
  m_full_frames = m_reduced_frames = {};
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
      fmt::format("Boost: frames with less to do take {:.0f}% of the time of others now, {:.0f}% "
                  "before{}",
                  m_ratio * 100, m_ratio_before * 100, m_plans_ahead ? "; planned ahead" : ""));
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
    return fmt::format("frames with less to do take {:.0f}% of the time of others, and there are "
                       "{} new blocks",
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
    const std::string details = recorder ?
                                    fmt::format(", at {:08x}, {}", recorder->GetRecord().GetPC(),
                                                recorder->GetRecord().DescribeSize()) :
                                    "";
    WriteLog(fmt::format("Boost: {} ({} ms{})", error, recorded - start, details));
  }
  else
  {
    const CallRecord& record = recorder->GetRecord();
    const CallRecord::Recording recording = recorder->GetRecording();
    const auto has_drawn = [this](u32 return_address, u32 function) {
      return m_knowledge.HasDrawn(return_address, function);
    };
    // Preparations are only worth the risk if there's enough of them, and if everything is known.
    constexpr float MIN_PREPARING = 1;
    const bool may_skip_preparations =
        !m_is_careful && !recording.is_incomplete && recording.num_frames == CallRecord::MAX_FRAMES;
    std::optional<DrawFunctions> functions(std::in_place, recording, may_skip_preparations,
                                           has_drawn);
    if (may_skip_preparations && functions->GetPercentages().GetPreparing() < MIN_PREPARING)
      functions.emplace(recording, false, has_drawn);
    m_knowledge.Add(recording, *functions, recorder->GetFrameEndFunction());

    const DrawFunctions::Percentages percentages = functions->GetPercentages();
    s_percent = percentages.GetTotal();
    WriteLog(fmt::format("Drawing code: {:.1f}% can be skipped, and {:.1f}% that prepare something "
                         "(this picture {:.1f}%, next one {:.1f}%, both {:.1f}%). {} ms for {} "
                         "frames ({}), {} ms to find it; {} functions and {} calls are known",
                         percentages.drawing, percentages.GetPreparing(), percentages.preparing[1],
                         percentages.preparing[2], percentages.preparing[3], recorded - start,
                         recording.num_frames, record.DescribeSize(),
                         Common::Timer::NowMs() - recorded, m_knowledge.GetNumFunctions(),
                         m_knowledge.GetNumCalls()));
    LogResult(recording, *functions);
  }
  recorder.reset();

  UpdateHook();
  InvalidateChecks();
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
  m_full_frames = m_reduced_frames = {};
}

void Skipper::LogResult(const CallRecord::Recording& recording, const DrawFunctions& functions)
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
  LogRecording(recording);
}

// --- Frames ---

void Skipper::CountFrameTicks()
{
  const auto& core_timing = m_system.GetCoreTiming();
  const u64 now = core_timing.GetTicks();
  const u64 ticks = now - std::exchange(m_last_frame_end, now);
  const u64 idle_ticks = core_timing.GetIdleTicks();
  const u64 busy_ticks = ticks - idle_ticks + std::exchange(m_last_idle_ticks, idle_ticks);
  // The game may have done something else in the meantime.
  if (ticks >= m_system.GetSystemTimers().GetTicksPerSecond() / LONG_FRAME)
    return;
  FrameTimes& frames = IsQuiet() ? m_full_frames : m_reduced_frames;
  frames.ticks += busy_ticks;
  ++frames.frames;
}

bool Skipper::ShouldHide(const FrameTime& time, u32 num_hidden, u32 distance) const
{
  if (WantsToChange() || HasTimeToSpare(time.frame_us, time.spare_us) ||
      num_hidden >= static_cast<u32>(FrameSkip::s_max_skip.load(std::memory_order_relaxed)))
  {
    return false;
  }
  if (num_hidden == 0)
  {
    // If this comes one frame earlier, there's always something that the game can skip. So there
    // has to be a frame without that every now and then, to know what it takes.
    constexpr u32 FULL_FRAME_DISTANCE = 16;
    return distance == 0 || m_num_shown % FULL_FRAME_DISTANCE != 0;
  }
  // There won't be another picture before the end of the frame after this one.
  return time.now_us - m_last_drawn_us + (distance + 2) * time.frame_us <=
         FrameSkip::s_max_picture_time_us.load(std::memory_order_relaxed);
}

void Skipper::OnFrameEnd()
{
  // While the game fills a display list, the end of the frame isn't what it looks like. And if the
  // game has loaded something else, this isn't one.
  if (!m_system.GetCommandProcessor().IsLinkedToGatherPipe() ||
      m_knowledge.GetFrameEndFunction() != m_frame_end_function)
  {
    return;
  }
  // Something may be missing. A game that has worked before doesn't do this.
  if (m_system.GetMMU().GetNumBadAccesses() != m_num_bad_accesses)
    m_has_failed = true;

  CountFrameTicks();
  m_last_frame_count = CountFrames();
  const u64 now = Common::Timer::NowUs();
  const u64 spare = FrameSkip::s_cpu_spare_us.load(std::memory_order_relaxed);
  const FrameTime time{.now_us = now,
                       .frame_us = now - std::exchange(m_last_time_us, now),
                       .spare_us = spare - std::exchange(m_last_spare_us, spare)};
  if (m_is_hidden)
  {
    ++m_num_hidden;
  }
  else
  {
    m_num_hidden = 0;
    ++m_num_shown;
    m_last_drawn_us = now;
  }

  if (m_plans_ahead)
  {
    m_is_hidden = m_is_next_hidden;
    m_is_next_hidden = ShouldHide(time, m_is_hidden ? m_num_hidden + 1 : 0, 1);
  }
  else
  {
    m_is_hidden = ShouldHide(time, m_num_hidden, 0);
  }

  auto& gpfifo = m_system.GetGPFifo();
  const auto next_frame = m_is_hidden ? FrameSkip::NextFrame::Skip : FrameSkip::NextFrame::Draw;
  gpfifo.Write8(static_cast<u8>(OpcodeDecoder::Opcode::GX_LOAD_BP_REG));
  gpfifo.Write32(BPMEM_NEXT_FRAME << 24 | static_cast<u32>(next_frame));
}

u32 Skipper::GetSkippedKinds()
{
  // The game ends its frames somewhere else now, so it doesn't use what was prepared before. (The
  // video thread may still have been a few frames behind. And as long as there are no pictures, the
  // game may only be loading something, before it goes on with this one.)
  constexpr u32 MAX_FRAMES_BEHIND = 8;
  if (CountFrames() - m_last_frame_count > MAX_FRAMES_BEHIND)
    m_is_hidden = m_is_next_hidden = false;

  const auto get_mask = [](CallKind kind) { return 1U << static_cast<u32>(kind); };
  u32 kinds = 0;
  if (m_is_hidden)
    kinds |= get_mask(CallKind::ThisPicture);
  if (m_is_next_hidden)
    kinds |= get_mask(CallKind::NextPicture);
  if (m_is_hidden && m_is_next_hidden)
    kinds |= get_mask(CallKind::BothPictures);
  // What draws on its own can run at any time. For everything else, something would be missing.
  const u32 prepared_kinds = kinds << static_cast<u32>(CallKind::PreparedThisPicture);
  const u64 ticks = m_system.GetCoreTiming().GetTicks() - m_last_frame_end;
  const bool is_long = ticks >= m_system.GetSystemTimers().GetTicksPerSecond() / LONG_FRAME;
  return is_long ? prepared_kinds : kinds | prepared_kinds;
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
  m_is_careful = header.is_careful != 0;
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
  const FileHeader header{.is_on = m_is_on,
                          .is_careful = m_is_careful,
                          .distance_s = static_cast<u16>(distance_s),
                          .ratio = m_ratio_after};
  const std::vector<u8> data = m_knowledge.Save();
  if (!file || !file.WriteArray(&header, 1) || !file.WriteBytes(data.data(), data.size()))
    WriteLog(fmt::format("Boost: can't write {}", s_file));
}
}  // namespace DrawCode
