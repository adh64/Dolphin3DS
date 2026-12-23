// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Dolphin3DS/TraceReport.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <iterator>
#include <string>
#include <string_view>

#include <fmt/format.h>

#include "Common/CommonTypes.h"
#include "Common/Logging/Log.h"
#include "VideoCommon/FrameSkip.h"

namespace Dolphin3DS::TraceReport
{
namespace
{
using FrameTrace::Entry;
using FrameTrace::Event;

std::string Describe(const Entry& entry)
{
  const u32 value = entry.value;
  const u32 detail = entry.detail;
  switch (entry.event)
  {
  case Event::Idle:
    return fmt::format("idle at {:08x} after {:.1f} ms", value, detail / 1000.0);
  case Event::WaitForGpu:
    return fmt::format("waits: {}", GetName(static_cast<FrameSkip::CpuWait>(value)));
  case Event::WaitForDisc:
    return "waits: disc";
  case Event::GoOn:
    return value ? "goes on for an interrupt" : "goes on";
  case Event::NoWait:
    return "doesn't wait";
  case Event::FinishEarly:
    return fmt::format("finish {:x} early", value);
  case Event::Finish:
    return "finish interrupt";
  case Event::Token:
    return fmt::format("token {:x}{}", value, detail ? " interrupt" : "");
  case Event::FifoControl:
    return fmt::format("FIFO control {:x}, breakpoint {:x}", value, detail);
  case Event::FifoInterrupt:
    return fmt::format("FIFO interrupt {}", value ? "on" : "off");
  case Event::Field:
    return fmt::format("TV {:x}", value);
  case Event::DiscRead:
    return fmt::format("disc read {}", value);
  case Event::DiscReadDone:
    return fmt::format("disc data {}", value);
  case Event::GpuBusy:
    return fmt::format("[video busy after {:.1f} ms]", value / 1000.0);
  case Event::GpuFinish:
    return fmt::format("[finish {:x}]", value);
  case Event::GpuToken:
    return fmt::format("[token {:x}{}]", value, detail ? " interrupt" : "");
  case Event::EfbCopy:
    return fmt::format("[copy {:x}{}]", value, detail ? " to RAM" : "");
  case Event::XfbCopy:
    return fmt::format("[frame {:x} {}]", value, detail ? "drawn" : "skipped");
  }
  return "?";
}
}  // namespace

std::string_view GetName(FrameSkip::CpuWait reason)
{
  // In the order of FrameSkip::CpuWait.
  static constexpr std::array<std::string_view, FrameSkip::NUM_CPU_WAITS> NAMES{
      "last frame", "full FIFO", "in step",   "register",     "reads off",   "breakpoint",
      "mid-frame",  "long wait", "RAM write", "changed data", "just passed",
  };
  const auto index = static_cast<size_t>(reason);
  return index < NAMES.size() ? NAMES[index] : "?";
}

std::vector<Entry> Take(size_t max_entries)
{
  // The newest one may still be incomplete.
  const u32 end = FrameTrace::s_count.load(std::memory_order_acquire) - 1;
  const auto& entries = FrameTrace::s_entries;
  const u32 count = std::min({end, u32(max_entries), u32(entries.size() * 3 / 4)});
  std::vector<Entry> trace(static_cast<s32>(end) < 0 ? 0 : count);
  for (u32 i = 0; i < trace.size(); ++i)
    trace[i] = entries[(end - count + i) % entries.size()];
  return trace;
}

// Times are in milliseconds. What the video thread did is in brackets.
void Log(const std::vector<Entry>& trace)
{
  if (trace.empty())
    return;
  constexpr size_t PER_LINE = 8;
  std::string text;
  for (size_t i = 0; i < trace.size(); ++i)
  {
    // Two threads may have got their times in another order than their places.
    const s32 time = static_cast<s32>(trace[i].time - trace[0].time);
    fmt::format_to(std::back_inserter(text), "{}{:.2f} {}", i % PER_LINE == 0 ? "\n  " : " | ",
                   time / 1000.0, Describe(trace[i]));
  }
  NOTICE_LOG_FMT(VIDEO, "Trace: the last {:.0f} ms{}",
                 static_cast<s32>(trace.back().time - trace[0].time) / 1000.0, text);
}
}  // namespace Dolphin3DS::TraceReport
