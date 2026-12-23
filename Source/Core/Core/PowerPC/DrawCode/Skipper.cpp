// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/PowerPC/DrawCode/Skipper.h"

#include <array>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <utility>

#include "Common/CommonTypes.h"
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
std::atomic<bool> Skipper::s_is_requested{false};
std::atomic<State> Skipper::s_state{State::Nothing};
std::atomic<float> Skipper::s_percent{0};

// The interpreter just runs the functions. It isn't used for much, so this doesn't matter.
void OnSkipHook(const Core::CPUThreadGuard&)
{
}

void OnFrameEndHook(const Core::CPUThreadGuard& guard)
{
  // (Only this JIT has the hooks.)
  static_cast<JitArm11*>(guard.GetSystem().GetJitInterface().GetCore())->OnFrameEnd();
}

Skipper::Skipper(Core::System& system) : m_system(system)
{
  s_is_requested = false;
  s_state = State::Nothing;
}

void Skipper::Learn()
{
  RemoveHooks();
  s_state = State::Recording;
  s_is_requested = false;
  const u64 start = Common::Timer::NowMs();

  // There may be too little memory for this, which is no problem as long as it's known in advance.
  const char* error = "there isn't enough memory";
  std::unique_ptr<FrameRecorder> recorder;
  if (std::unique_ptr<u8[]>(new (std::nothrow) u8[CallRecord::MAX_MEMORY]))
  {
    recorder = std::make_unique<FrameRecorder>(m_system);
    error = recorder->Run();
  }
  if (error)
  {
    WARN_LOG_FMT(POWERPC, "Boost: {}{}", error,
                 recorder ? " (" + recorder->GetRecord().DescribeSize() + ")" : "");
    // What was found before is still right.
    AddHooks();
    s_state = m_functions.empty() ? State::Failed : State::Skipping;
    return;
  }

  const u64 recorded = Common::Timer::NowMs();
  const CallRecord& record = recorder->GetRecord();
  const DrawFunctions functions(record.GetPaths(), record.GetUses());
  m_frame_end_function = recorder->GetFrameEndFunction();
  AddFunctions(functions);
  AddHooks();
  NOTICE_LOG_FMT(
      POWERPC,
      "Drawing code: {:.1f}% can be skipped. {} ms for {} frames ({}), {} ms to find it, "
      "{} functions in all",
      functions.GetPercent(), recorded - start, recorder->GetNumFrames(), record.DescribeSize(),
      Common::Timer::NowMs() - recorded, m_functions.size());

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
    NOTICE_LOG_FMT(POWERPC, "Drawing code, functions:{}", rest.substr(0, size));
    rest.remove_prefix(size);
  }
  LogRecord(record);
}

void Skipper::AddFunctions(const DrawFunctions& functions)
{
  // What was found in other parts of the game is still right, unless this one has shown otherwise.
  std::erase_if(m_functions, [&](const auto& known) { return functions.HasSeen(known.first); });

  // Less than this isn't worth a frame that isn't seen.
  constexpr float MIN_PERCENT = 5;
  const float percent = functions.GetPercent();
  s_percent = percent;
  s_state = percent < MIN_PERCENT ? State::NothingFound : State::Skipping;
  if (percent < MIN_PERCENT)
    return;
  for (const DrawFunctions::Function& function : functions.Get())
    m_functions.emplace(function.address, GetChecksum(function.address));
}

void Skipper::AddHooks()
{
  m_num_bad_accesses = m_system.GetMMU().GetNumBadAccesses();
  m_num_skipped = 0;
  if (m_functions.empty())
    return;
  for (const auto& [address, _] : m_functions)
    HLE::Patch(m_system, address, SKIP_HOOK);
  HLE::Patch(m_system, m_frame_end_function, FRAME_END_HOOK);
}

void Skipper::RemoveHooks()
{
  HLE::UnPatch(m_system, SKIP_HOOK);
  HLE::UnPatch(m_system, FRAME_END_HOOK);
}

u32 Skipper::GetChecksum(u32 address) const
{
  constexpr u32 NUM_LINES = 2;
  constexpr u32 LINE_SIZE = 32;
  u32 checksum = 0;
  for (u32 i = 0; i < NUM_LINES; ++i)
  {
    std::array<u32, LINE_SIZE / 4> line;
    if (!m_system.GetMMU().TryReadInstructionLine(address + i * LINE_SIZE, line).valid)
      return 0;
    for (const u32 word : line)
      checksum = (checksum ^ word) * 0x01000193;
  }
  return checksum;
}

bool Skipper::IsUnchanged(u32 address) const
{
  const auto function = m_functions.find(address);
  return function != m_functions.end() && function->second == GetChecksum(address);
}

bool Skipper::ShouldSkip(u64 now, u64 frame_time, u64 spare_time) const
{
  // As long as the game has to wait for the time to pass, there's enough of it to draw.
  constexpr u64 MIN_SPARE_PART = 50;
  if (spare_time >= frame_time / MIN_SPARE_PART ||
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
  // While the game fills a display list, the end of the frame isn't what it looks like.
  if (!m_system.GetCommandProcessor().IsLinkedToGatherPipe())
    return false;
  if (m_system.GetMMU().GetNumBadAccesses() != m_num_bad_accesses)
  {
    // Something is missing now. A game that has worked before doesn't do this.
    if (s_state.exchange(State::Failed) != State::Failed)
      WARN_LOG_FMT(POWERPC, "Boost: off, because the game uses addresses that don't exist");
    return false;
  }

  const u64 now = Common::Timer::NowUs();
  const u64 spare = FrameSkip::s_cpu_spare_us.load(std::memory_order_relaxed);
  const u64 frame_time = now - std::exchange(m_last_time_us, now);
  const u64 spare_time = spare - std::exchange(m_last_spare_us, spare);
  if (m_num_skipped == 0)
    m_last_drawn_us = now;
  const bool skips = ShouldSkip(now, frame_time, spare_time);
  m_num_skipped = skips ? m_num_skipped + 1 : 0;
  m_last_frame_end = m_system.GetCoreTiming().GetTicks();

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
}  // namespace DrawCode
