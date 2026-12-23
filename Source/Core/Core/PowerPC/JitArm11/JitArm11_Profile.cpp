// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// A report in dolphin.log of what the CPU thread spends its time on (see CpuProfile), and of the
// game's busiest code, so that the JIT can be made better at that.
//
// The busiest code comes for free: whenever a timing slice ends, generated code notes in which
// block that was. Slices are as long as it takes until the next timed event, whatever the game does
// meanwhile. So the blocks in which most of them end are the ones that the game spends most of its
// (emulated) time in.
//
// The JIT uses that, too: blocks that turn up often are "hot", and get compiled again with more
// effort. It looks at the block that's next when a slice ends, as that one's address is at hand.

#include "Core/PowerPC/JitArm11/JitArm11.h"

#include <algorithm>
#include <iterator>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "Common/CTR/CpuProfile.h"
#include "Common/CommonTypes.h"
#include "Common/Logging/Log.h"
#include "Core/CoreTiming.h"
#include "Core/HW/Memmap.h"
#include "Core/PowerPC/Gekko.h"
#include "Core/PowerPC/Interpreter/Interpreter.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PPCTables.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/System.h"

namespace CpuProfile = Common::CTR::CpuProfile;

namespace
{
constexpr size_t MAX_SLICE_ENDS = 8192;
constexpr size_t MAX_LOGGED_BLOCKS = 48;
constexpr size_t MAX_LOGGED_DETAILS = 16;

const char* GetActivityName(CpuProfile::Activity activity)
{
  switch (activity)
  {
  case CpuProfile::Activity::Game:
    return "game";
  case CpuProfile::Activity::Interpreter:
    return "interpreter";
  case CpuProfile::Activity::Memory:
    return "registers";
  case CpuProfile::Activity::Fifo:
    return "FIFO";
  case CpuProfile::Activity::Events:
    return "events";
  case CpuProfile::Activity::Audio:
    return "audio";
  case CpuProfile::Activity::Compile:
    return "JIT";
  case CpuProfile::Activity::Wait:
    return "waiting";
  }
  return "?";
}

std::string GetDetailName(const CpuProfile::Detail& detail)
{
  switch (detail.activity)
  {
  case CpuProfile::Activity::Interpreter:
    return PPCTables::GetInstructionName(UGeckoInstruction(detail.detail), 0);
  case CpuProfile::Activity::Events:
    if (detail.detail != 0)
      return *reinterpret_cast<const CoreTiming::EventType*>(detail.detail)->name;
    return "timing";
  default:
    if (detail.activity == CpuProfile::Activity::Compile)
    {
      return detail.detail == JitArm11::COMPILING    ? "compiling" :
             detail.detail == JitArm11::WATCHING     ? "watching the game" :
             detail.detail == JitArm11::INTERPRETING ? "first runs" :
                                                       "between blocks";
    }
    return fmt::format("{:08x}", detail.detail);
  }
}

// How the time is divided up, and the most frequent details of each part.
std::string DescribeActivities()
{
  const auto samples = CpuProfile::GetSamples();
  u32 total = 0;
  for (const u32 count : samples)
    total += count;
  if (total == 0)
    return {};
  const auto percent = [total](u32 count) { return count * 100.0f / total; };

  std::string text = fmt::format("{} samples:", total);
  for (u32 i = 0; i < samples.size(); ++i)
  {
    fmt::format_to(std::back_inserter(text), " {} {:.1f}%",
                   GetActivityName(static_cast<CpuProfile::Activity>(i)), percent(samples[i]));
  }

  // The same instruction comes with many different registers.
  std::map<std::pair<CpuProfile::Activity, std::string>, u32> named;
  for (const CpuProfile::Detail& detail : CpuProfile::GetDetails())
    named[{detail.activity, GetDetailName(detail)}] += detail.samples;
  for (const auto activity : {CpuProfile::Activity::Interpreter, CpuProfile::Activity::Memory,
                              CpuProfile::Activity::Events, CpuProfile::Activity::Compile})
  {
    std::vector<std::pair<u32, std::string>> sorted;
    for (const auto& [key, count] : named)
    {
      if (key.first == activity)
        sorted.emplace_back(count, key.second);
    }
    std::ranges::sort(sorted, std::ranges::greater{});
    sorted.resize(std::min(sorted.size(), MAX_LOGGED_DETAILS));
    fmt::format_to(std::back_inserter(text), "\n  {}:", GetActivityName(activity));
    for (const auto& [count, name] : sorted)
      fmt::format_to(std::back_inserter(text), " {} {:.2f}%", name, percent(count));
  }
  return text;
}

}  // namespace

void JitArm11::CountSliceEnd()
{
  // It isn't set if something else ended the slice: skipping an idle loop, for example.
  const u8* const slice_end = std::exchange(m_context.slice_end, nullptr);
  if (!slice_end)
    return;
  m_slice_ends.push_back(slice_end);
  if (m_slice_ends.size() >= MAX_SLICE_ENDS)
    AssignSliceEnds();
  CountHotCandidate(m_ppc_state.pc);
}

void JitArm11::CountHotCandidate(u32 address)
{
  if (m_is_compatible || IsHot(address))
    return;
  HotCandidate& candidate =
      m_hot_candidates[((address >> 2) ^ (address >> 14)) % m_hot_candidates.size()];
  if (candidate.address != address)
  {
    if (candidate.slices != 0)
    {
      --candidate.slices;
      return;
    }
    candidate.address = address;
  }
  if (++candidate.slices < HOT_SLICES)
    return;

  candidate = {};
  m_hot_blocks.insert(address);
  m_watches_left[address] = WATCHES;
  // What was found out about the FPRs' formats may only be true for the start of the program.
  m_format_notes.erase(address);
  // It's compiled again when it runs next, or rather after the program was watched there.
  if (const JitBlock* const block =
          m_block_cache.GetBlockFromStartAddress(address, m_ppc_state.feature_flags))
  {
    m_block_cache.EraseSingleBlock(*block);
  }
}

// Whether the program is to be watched from here, before the block is compiled.
bool JitArm11::HasToWatch(u32 address)
{
  const auto it = m_watches_left.find(address);
  if (it == m_watches_left.end())
    return false;
  if (it->second == 0 || !IsHot(address))
  {
    m_watches_left.erase(it);
    return false;
  }
  --it->second;
  return true;
}

// Runs the next instructions in the interpreter, and remembers where the branches lead.
void JitArm11::WatchPath()
{
  const CpuProfile::Scope watching(CpuProfile::Activity::Compile, WATCHING);
  auto& interpreter = m_system.GetInterpreter();
  for (u32 i = 0; i < WATCHED_INSTRUCTIONS; ++i)
  {
    const u32 address = m_ppc_state.pc;
    const auto instruction = m_mmu.TryReadInstruction(address);
    m_ppc_state.downcount -= interpreter.SingleStepInner();
    if (!instruction.valid)
      continue;
    const UGeckoInstruction inst = instruction.hex;
    if (inst.OPCD == 18 && inst.LK)
      m_branch_history.AddCall(m_ppc_state.pc, address);
    // bc, bclr and bcctr, unless they're always taken.
    const bool is_branch =
        inst.OPCD == 16 || (inst.OPCD == 19 && (inst.SUBOP10 == 16 || inst.SUBOP10 == 528));
    if (is_branch && (inst.BO & (BO_DONT_CHECK_CONDITION | BO_DONT_DECREMENT_FLAG)) !=
                         (BO_DONT_CHECK_CONDITION | BO_DONT_DECREMENT_FLAG))
    {
      m_branch_history.Add(address, m_ppc_state.pc);
    }
  }
}

// Counts it, too.
bool JitArm11::IsFirstRun(u32 address)
{
  if (!m_interprets_first_runs)
    return false;
  const u32 index = ((address >> 2) ^ (address >> 18)) % m_runs.size();
  if (m_runs[index] >= MIN_FIRST_RUNS + index % MIN_FIRST_RUNS)
    return false;
  ++m_runs[index];
  ++m_first_runs;
  return true;
}

// Runs the program in the interpreter until it branches.
void JitArm11::InterpretBlock()
{
  const CpuProfile::Scope interpreting(CpuProfile::Activity::Compile, INTERPRETING);
  m_system.GetInterpreter().RunUntilJump(MAX_INTERPRETED_INSTRUCTIONS);
}

// Finds the blocks that the slices ended in.
void JitArm11::AssignSliceEnds()
{
  if (m_slice_ends.empty())
    return;
  std::ranges::sort(m_slice_ends);
  auto slice_end = m_slice_ends.cbegin();
  // The blocks from `begin` to `end` follow each other in memory.
  const auto assign = [&](const u8* begin, const u8* end) {
    while (begin != end)
    {
      const BlockHeader& header = *reinterpret_cast<const BlockHeader*>(begin);
      while (slice_end != m_slice_ends.cend() && *slice_end < begin)
        ++slice_end;
      const auto first = slice_end;
      while (slice_end != m_slice_ends.cend() && *slice_end <= header.next)
        ++slice_end;
      if (header.block && slice_end != first)
      {
        m_block_samples[header.block->effectiveAddress] +=
            static_cast<u32>(std::distance(first, slice_end));
      }
      begin = header.next;
    }
  };
  for (const CodeRing& ring : {m_usual_code, m_hot_code})
  {
    assign(ring.begin, ring.next_block);
    if (ring.oldest_block != ring.end)
      assign(ring.oldest_block, ring.last_block_end);
  }
  m_slice_ends.clear();
}

void JitArm11::LogProfile()
{
  s_profile_requested.store(false, std::memory_order_relaxed);
  AssignSliceEnds();
  if (const std::string activities = DescribeActivities(); !activities.empty())
  {
    NOTICE_LOG_FMT(DYNA_REC, "Profile: {}\n  CPU events {}", activities,
                   CpuProfile::DescribeEvents(CpuProfile::Core::EmulatedCpu));
  }

  NOTICE_LOG_FMT(DYNA_REC,
                 "Profile: since the last report, compiled {} blocks, ran {} in the interpreter "
                 "and looked up {}; compiled {} hot ones, now {} in {} KiB; changed the format of "
                 "FPRs {} times",
                 std::exchange(m_compiled_blocks, 0), std::exchange(m_first_runs, 0),
                 std::exchange(m_slow_dispatches, 0), std::exchange(m_compiled_hot_blocks, 0),
                 m_hot_blocks.size(), (m_hot_code.GetSize() - m_hot_code.GetFreeSpace()) / 1024,
                 std::exchange(m_format_repairs, 0));

  std::vector<std::pair<u32, u32>> blocks;  // samples, address
  u32 total = 0;
  for (const auto& [address, count] : m_block_samples)
  {
    blocks.emplace_back(count, address);
    total += count;
  }
  if (total == 0)
    return;
  std::ranges::sort(blocks, std::ranges::greater{});

  std::string text = fmt::format("{} slices in {} blocks", total, blocks.size());
  blocks.resize(std::min(blocks.size(), MAX_LOGGED_BLOCKS));
  const auto& memory = m_system.GetMemory();
  for (const auto& [count, address] : blocks)
  {
    fmt::format_to(std::back_inserter(text), "\n{:08x} {:.2f}%", address, count * 100.0f / total);
    const JitBlock* const block =
        m_block_cache.GetBlockFromStartAddress(address, m_ppc_state.feature_flags);
    if (!block)
      continue;
    fmt::format_to(std::back_inserter(text), " {} instructions, {} bytes", block->originalSize,
                   block->near_end - block->near_begin);
    if (!m_logged_blocks.insert(address).second)
      continue;
    for (const auto& [begin, end] : block->physical_addresses)
    {
      fmt::format_to(std::back_inserter(text), "\n {:08x}:", begin);
      for (u32 i = begin; i < end; i += 4)
        fmt::format_to(std::back_inserter(text), " {:08x}", memory.Read_U32(i));
    }
  }
  NOTICE_LOG_FMT(DYNA_REC, "Profile: {}", text);
}
