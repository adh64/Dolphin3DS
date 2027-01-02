// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// A report in dolphin.log of what the CPU thread spends its time on (see CpuProfile), and of the
// game's busiest code, so that the JIT can be made better at that.
//
// Whenever a timing slice ends, generated code notes in which block that was. The SampleClock makes
// some slices end at random times. The blocks in which that happens most often are the ones that
// the game spends most of its (emulated) time in. The code in front of each sample is timed, too:
// that shows where the emulated time takes longer to pass than elsewhere.
//
// The JIT uses the ends of all slices: blocks that turn up often are "hot", and get compiled again
// with more effort. It looks at the block that's next when a slice ends, as that one's address is
// at hand.

#include "Core/PowerPC/JitArm11/JitArm11.h"

#include <algorithm>
#include <iterator>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "Common/CTR/BackgroundLog.h"
#include "Common/CTR/CpuProfile.h"
#include "Common/CommonTypes.h"
#include "Common/Logging/Log.h"
#include "Common/Swap.h"
#include "Core/CoreTiming.h"
#include "Core/HW/Memmap.h"
#include "Core/PowerPC/Gekko.h"
#include "Core/PowerPC/Interpreter/Interpreter.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PPCTables.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/System.h"
#include "VideoCommon/FrameSkip.h"

namespace CpuProfile = Common::CTR::CpuProfile;

namespace
{
constexpr size_t MAX_SAMPLES = 512;
constexpr size_t SAMPLES_PER_STACK = 4;  // for the call tree
// Something else ran on this core meanwhile if the code in front of a sample took longer.
constexpr u32 MAX_SAMPLE_TICKS = 26800;  // 100 us
constexpr size_t MAX_LOGGED_BLOCKS = 256;
constexpr size_t MAX_LOGGED_CODE = 160;  // blocks whose code is logged, too
constexpr size_t BLOCKS_PER_MESSAGE = 32;
constexpr size_t FUNCTIONS_PER_MESSAGE = 16;
constexpr size_t BRANCHES_PER_LINE = 12;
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

void LogReport(std::string text)
{
  Common::CTR::BackgroundLog::Write(Common::Log::LogType::DYNA_REC, "Profile: " + std::move(text));
}

// As fmt::format(" {:08x}", word) would do it, but there are many thousands of them.
void AppendWord(std::string* text, u32 word)
{
  *text += ' ';
  for (int shift = 28; shift >= 0; shift -= 4)
    *text += "0123456789abcdef"[(word >> shift) & 0xF];
}

// The samples are taken on another core while this one goes from one activity to the next. So a
// detail can belong to the activity before or after, and mustn't be trusted to be a pointer.
std::string GetDetailName(const CoreTiming::CoreTimingManager& core_timing,
                          CpuProfile::Activity activity, u32 detail)
{
  switch (activity)
  {
  case CpuProfile::Activity::Interpreter:
    return PPCTables::GetInstructionName(UGeckoInstruction(detail), 0);
  case CpuProfile::Activity::Events:
    return std::string(core_timing.GetEventName(detail));
  case CpuProfile::Activity::Fifo:
    return detail == CpuProfile::COPYING ? "copying" : "the rest";
  case CpuProfile::Activity::Audio:
    return detail == CpuProfile::ON_OTHER_CORE ? "waiting for the other core" : "the rest";
  case CpuProfile::Activity::Compile:
    return detail == JitArm11::COMPILING    ? "compiling" :
           detail == JitArm11::WATCHING     ? "watching the game" :
           detail == JitArm11::INTERPRETING ? "first runs" :
           detail == JitArm11::REPORTING    ? "this report" :
           detail == JitArm11::REVIVING     ? "using blocks again" :
           detail == JitArm11::LEARNING     ? "Boost" :
           detail == JitArm11::WAITING      ? "waiting for the other core" :
                                              "between blocks";
  case CpuProfile::Activity::Wait:
    if (detail == CpuProfile::FOR_DISC)
      return "disc";
    if (detail < CpuProfile::FOR_VIDEO)
      return "speed limit";
    return std::string(
        FrameSkip::GetName(static_cast<FrameSkip::CpuWait>(detail - CpuProfile::FOR_VIDEO)));
  default:
    return fmt::format("{:08x}", detail);
  }
}
}  // namespace

// How the time since the last report is divided up, and the most frequent details of each part.
std::string JitArm11::DescribeActivities()
{
  auto samples = CpuProfile::GetSamples();
  u32 total = 0;
  for (size_t i = 0; i < samples.size(); ++i)
  {
    samples[i] -= std::exchange(m_reported_activities[i], samples[i]);
    total += samples[i];
  }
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
  {
    u32& reported = m_reported_details[{static_cast<u32>(detail.activity), detail.detail}];
    const u32 count = detail.samples - std::exchange(reported, detail.samples);
    if (count != 0)
    {
      named[{detail.activity,
             GetDetailName(m_system.GetCoreTiming(), detail.activity, detail.detail)}] += count;
    }
  }
  for (const auto activity :
       {CpuProfile::Activity::Interpreter, CpuProfile::Activity::Memory, CpuProfile::Activity::Fifo,
        CpuProfile::Activity::Events, CpuProfile::Activity::Audio, CpuProfile::Activity::Compile,
        CpuProfile::Activity::Wait})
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

void JitArm11::CountSlice()
{
  ++m_slices;
  if (++m_slices_since_halved == SLICES_UNTIL_HALVED)
  {
    m_slices_since_halved = 0;
    for (HotCandidate& candidate : m_hot_candidates)
      candidate.slices /= 2;
  }
}

void JitArm11::CountSliceEnd()
{
  CountSlice();
  // It isn't set if something else ended the slice: skipping an idle loop, for example.
  const u8* const slice_end = std::exchange(m_context.slice_end, nullptr);
  const bool is_sample = m_system.GetCoreTiming().GetSampleClock().EndsAtSample();
  const u32 ticks = is_sample ? std::exchange(m_sample_ticks, 0) : 0;
  if (!slice_end)
    return;
  if (is_sample)
  {
    m_samples.push_back({slice_end, std::min(ticks, MAX_SAMPLE_TICKS)});
    if (m_samples.size() % SAMPLES_PER_STACK == 0)
      m_call_tree.AddSample(m_ppc_state.pc, LR(m_ppc_state), m_ppc_state.gpr[1],
                            m_samples.back().ticks);
    if (m_samples.size() >= MAX_SAMPLES)
      AssignSamples();
  }
  CountHotCandidate(m_ppc_state.pc);
  if (RetryFormats(m_ppc_state.pc))
    RetryFormatsBefore(m_ppc_state.pc);
  if (m_often_repaired != 0)
    RetryFormatsBefore(std::exchange(m_often_repaired, 0));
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
  m_watches_left[address] = WATCHES;
  MakeHot(address);
}

void JitArm11::MakeHot(u32 address)
{
  m_hot_blocks.insert(address);
  // What was found out about the FPRs' formats may only be true for the start of the program.
  m_format_notes.erase(address);
  // It's compiled again when it runs next, or rather after the program was watched there. So is the
  // block for the other state of the FPU: games turn it off when they switch between threads.
  for (const u32 change : {0u, static_cast<u32>(FEATURE_FLAG_MSR_FP)})
  {
    const auto flags = static_cast<CPUEmuFeatureFlags>(m_ppc_state.feature_flags ^ change);
    if (const JitBlock* const block = m_block_cache.GetBlockFromStartAddress(address, flags))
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
  const u32 start = m_ppc_state.pc;
  for (u32 i = 0; i < WATCHED_INSTRUCTIONS; ++i)
  {
    const u32 address = m_ppc_state.pc;
    const auto instruction = m_mmu.TryReadInstruction(address);
    m_ppc_state.downcount -= interpreter.SingleStepInner();
    if (!instruction.valid)
      continue;
    m_branch_history.AddStep(instruction.hex, address, m_ppc_state.pc);
    if (m_ppc_state.pc != address + 4)
    {
      CheckInterpretedCall(address);
      CheckInterpretedDrawCall(address);
    }
  }
  AddStep(Step::Watch, start);
}

// Counts it, too.
bool JitArm11::IsFirstRun(u32 address)
{
  if (!m_interprets_first_runs)
    return false;
  const u32 index = GetRunsIndex(address);
  if (m_runs[index].count >= GetMaxFirstRuns(index))
    return false;
  ++m_runs[index].count;
  return true;
}

// For a block that has made room for others. If the program still needs it, that's soon known, and
// otherwise it would only take the place of one that's used more.
void JitArm11::CountRunsAgain(u32 address)
{
  const u32 index = GetRunsIndex(address);
  m_runs[index].count = static_cast<u8>(GetMaxFirstRuns(index) - RUNS_TO_RETURN);
}

// There's other code at these addresses now. It gets first runs of its own.
void JitArm11::ForgetRuns(u32 address, u32 length)
{
  m_branch_history.Forget(address, length);
  if (length / sizeof(u32) >= m_runs.size())
  {
    for (FirstRuns& runs : m_runs)
      runs.count = 0;
    return;
  }
  for (u32 offset = 0; offset < length; offset += sizeof(u32))
    m_runs[GetRunsIndex(address + offset)].count = 0;
}

// Runs the program in the interpreter until it branches, and remembers where the branches lead.
void JitArm11::InterpretBlock()
{
  const CpuProfile::Scope interpreting(CpuProfile::Activity::Compile, INTERPRETING);
  ++m_first_runs;
  const u32 start = m_ppc_state.pc;
  m_interpreted_blocks[m_num_interpreted++ % m_interpreted_blocks.size()] = start;
  const u32 address =
      m_system.GetInterpreter().RunUntilJump(MAX_INTERPRETED_INSTRUCTIONS, &m_branch_history);
  if (m_ppc_state.pc != address + 4)
  {
    CheckInterpretedCall(address);
    CheckInterpretedDrawCall(address);
  }
  AddStep(Step::Interpret, start);
}

// Finds the blocks that the samples are in.
void JitArm11::AssignSamples()
{
  if (m_samples.empty())
    return;
  std::ranges::sort(m_samples, {}, &Sample::address);
  auto sample = m_samples.cbegin();
  // The blocks from `begin` to `end` follow each other in memory.
  const auto assign = [&](const u8* begin, const u8* end, bool is_hot) {
    while (begin != end)
    {
      const BlockHeader& header = *reinterpret_cast<const BlockHeader*>(begin);
      while (sample != m_samples.cend() && sample->address < begin)
        ++sample;
      for (; sample != m_samples.cend() && sample->address <= header.next; ++sample)
      {
        if (header.block)
        {
          BlockSamples& block_samples =
              m_block_samples[{header.block->effectiveAddress, header.block->feature_flags}];
          ++block_samples.samples;
          block_samples.ticks += sample->ticks;
          if (is_hot)
            block_samples.hot_ticks += sample->ticks;
        }
      }
      begin = header.next;
    }
  };
  for (const CodeRing* const ring : {&m_usual_code, &m_hot_code})
  {
    const bool is_hot = ring == &m_hot_code;
    assign(ring->begin, ring->next_block, is_hot);
    if (ring->oldest_block != ring->end)
      assign(ring->oldest_block, ring->last_block_end, is_hot);
  }
  m_samples.clear();
}

void JitArm11::LogProfile()
{
  const CpuProfile::Scope reporting(CpuProfile::Activity::Compile, REPORTING);
  s_profile_requested.store(false, std::memory_order_relaxed);
  if (const GameState wanted =
          s_requested_state.exchange(GameState::Unwanted, std::memory_order_relaxed);
      wanted != GameState::Unwanted)
  {
    LogGameState(wanted == GameState::InDetail);
  }
  if (const std::string activities = DescribeActivities(); !activities.empty())
  {
    LogReport(fmt::format("{}\n  CPU events {}", activities,
                          CpuProfile::DescribeEvents(CpuProfile::Core::EmulatedCpu)));
  }

  LogReport(fmt::format(
      "since the last report, ran {} time slices, {} of them after a short break, compiled {} "
      "blocks, ran {} in the interpreter and looked up {}; compiled {} hot ones, now {} "
      "in {} KiB; changed the format of FPRs {} times, and compiled {} blocks again for "
      "that; used {} blocks again, now {} are in use and {} aren't, with {} KiB of code",
      std::exchange(m_slices, 0), std::exchange(m_short_breaks, 0),
      std::exchange(m_compiled_blocks, 0), std::exchange(m_first_runs, 0),
      std::exchange(m_slow_dispatches, 0), std::exchange(m_compiled_hot_blocks, 0),
      m_hot_blocks.size(), (m_hot_code.GetSize() - m_hot_code.GetFreeSpace()) / 1024,
      std::exchange(m_num_format_repairs, 0), std::exchange(m_num_format_changes, 0),
      std::exchange(m_revived_blocks, 0), m_block_cache.GetBlockCount(),
      m_block_cache.GetKeptBlockCount(),
      (m_usual_code.GetSize() - m_usual_code.GetFreeSpace()) / 1024));
  if (m_worker.IsStarted())
  {
    LogReport(fmt::format("{} of those blocks came from the other core, which took {} ms",
                          std::exchange(m_background_blocks, 0),
                          std::exchange(m_background_time, 0) / 1000));
  }
  if (m_num_known_loops != 0)
  {
    LogReport(fmt::format("came to known loops {} times, and its own code did {} of their rounds",
                          std::exchange(m_num_known_loops, 0), std::exchange(m_num_own_rounds, 0)));
  }
  LogSystemCallHandler();
  LogReport(m_system.GetCoreTiming().DescribeEventCounts());
  LogFormatRepairs();
  LogPaths(LogBusyBlocks());
  LogCalls();
}

// The blocks that found FPRs in the wrong format most often.
void JitArm11::LogFormatRepairs()
{
  std::vector<std::pair<u32, u32>> blocks;
  for (FormatRepairs& repairs : m_format_repairs)
  {
    if (repairs.total != 0)
      blocks.emplace_back(std::exchange(repairs.total, 0), repairs.address);
  }
  if (blocks.empty())
    return;
  std::ranges::sort(blocks, std::ranges::greater{});
  blocks.resize(std::min(blocks.size(), MAX_LOGGED_DETAILS));
  std::string text = "changed the format of FPRs most often for";
  for (const auto& [count, address] : blocks)
    fmt::format_to(std::back_inserter(text), " {:08x} ({})", address, count);
  LogReport(std::move(text));
}

// The blocks that took the most time since the last report. Their shares of the emulated time come
// last: a block whose share of the time is larger than that is slower than others. Returns where
// their code is.
std::vector<JitArm11::PhysicalRange> JitArm11::LogBusyBlocks()
{
  std::vector<PhysicalRange> code;
  AssignSamples();
  struct BusyBlock
  {
    u32 address;
    CPUEmuFeatureFlags flags;
    float time;
    float cycles;
  };
  std::vector<BusyBlock> blocks;
  float samples = 0;
  float ticks = 0;
  float hot_ticks = 0;
  float ticks_without_fpu = 0;
  const auto has_fpu = [](CPUEmuFeatureFlags flags) { return (flags & FEATURE_FLAG_MSR_FP) != 0; };
  for (const auto& [key, block] : m_block_samples)
  {
    const auto& [address, flags] = key;
    blocks.push_back(
        {address, flags, static_cast<float>(block.ticks), static_cast<float>(block.samples)});
    samples += block.samples;
    ticks += block.ticks;
    hot_ticks += block.hot_ticks;
    if (!has_fpu(flags))
      ticks_without_fpu += block.ticks;
  }
  if (ticks == 0)
    return code;
  std::ranges::sort(blocks, std::ranges::greater{}, &BusyBlock::time);
  std::string text =
      fmt::format("{} samples in {} blocks, {:.1f}% in hot ones, {:.1f}% while the FPU is off",
                  samples, blocks.size(), hot_ticks * 100 / ticks, ticks_without_fpu * 100 / ticks);
  blocks.resize(std::min(blocks.size(), MAX_LOGGED_BLOCKS));

  const auto& memory = m_system.GetMemory();
  for (size_t i = 0; i < blocks.size(); ++i)
  {
    if (i != 0 && i % BLOCKS_PER_MESSAGE == 0)
    {
      LogReport(std::exchange(text, "more blocks"));
    }
    const u32 address = blocks[i].address;
    fmt::format_to(std::back_inserter(text), "\n{:08x} {:.2f}%", address,
                   blocks[i].time * 100 / ticks);
    const JitBlock* const block = m_block_cache.GetBlockFromStartAddress(address, blocks[i].flags);
    if (!block)
      continue;
    const bool is_hot = m_hot_code.Contains(block->near_begin);
    fmt::format_to(std::back_inserter(text),
                   " {} instructions, {} bytes, {:.2f}% of the cycles{}{}", block->originalSize,
                   block->near_end - block->near_begin, blocks[i].cycles * 100 / samples,
                   is_hot ? ", hot" : "", has_fpu(blocks[i].flags) ? "" : ", FPU off");
    if (block->double_operands != 0)
      fmt::format_to(std::back_inserter(text), ", doubles in {:x}", block->double_operands);
    std::ranges::copy(block->physical_addresses, std::back_inserter(code));
    if (i >= MAX_LOGGED_CODE || !m_logged_blocks.insert(address).second)
      continue;
    for (const auto& [begin, end] : block->physical_addresses)
    {
      fmt::format_to(std::back_inserter(text), "\n {:08x}:", begin);
      for (u32 word = begin; word < end; word += 4)
        AppendWord(&text, memory.Read_U32(word));
    }
  }
  LogReport(std::move(text));
  m_block_samples.clear();
  return code;
}

// With these, the same blocks can be compiled on a PC (Tools/Dolphin3DS). For each branch of the
// code, and of the hot blocks: how far it is from the one before, where it usually leads from
// there, and how often it went there and elsewhere.
void JitArm11::LogPaths(std::vector<PhysicalRange> code)
{
  ForEachHeader([&code](const BlockHeader* header) {
    if (header->block && header->block->is_hot)
      std::ranges::copy(header->block->physical_addresses, std::back_inserter(code));
  });
  std::ranges::sort(code);
  Common::FlatRangeSet<u32> ranges;
  for (const auto& [begin, end] : code)
    ranges.insert(begin, end);
  const auto is_wanted = [&ranges](u32 address) {
    const u32 physical_address = address & 0x3FFFFFFF;
    const auto next = std::ranges::upper_bound(ranges, physical_address, {}, &PhysicalRange::first);
    return next != ranges.begin() && physical_address < std::prev(next)->second;
  };

  std::string text = "branches";
  u32 last_address = 0;
  size_t count = 0;
  for (const auto& entry : m_branch_history.GetEntries(is_wanted))
  {
    fmt::format_to(std::back_inserter(text), "{}{:x},{:x},{},{}",
                   count++ % BRANCHES_PER_LINE == 0 ? "\n " : " ", entry.address - last_address,
                   static_cast<s32>(entry.next - entry.address), entry.count,
                   entry.count_elsewhere);
    last_address = entry.address;
  }
  LogReport(std::exchange(text, "hot blocks"));

  std::vector<u32> hot_blocks(m_hot_blocks.begin(), m_hot_blocks.end());
  std::ranges::sort(hot_blocks);
  count = 0;
  for (const u32 address : hot_blocks)
  {
    fmt::format_to(std::back_inserter(text), "{}{:08x}",
                   count++ % BRANCHES_PER_LINE == 0 ? "\n " : " ", address);
  }
  LogReport(std::move(text));
}

void JitArm11::LogCalls()
{
  LogReport("calls" + m_call_tree.Describe());
  const auto functions = m_call_tree.TakeBusyFunctions();
  m_call_tree.Clear();

  std::string text;
  for (size_t i = 0; i < functions.size(); ++i)
  {
    const auto& [address, instructions, percent] = functions[i];
    const u32 host_address = HostAddress(address);
    if (host_address != 0)
    {
      fmt::format_to(std::back_inserter(text),
                     "\nfunction {:08x} {:.2f}% {} instructions\n {:08x}:", address, percent,
                     instructions, address & 0x3FFFFFFF);
      for (u32 k = 0; k < instructions; ++k)
      {
        AppendWord(&text,
                   Common::swap32(reinterpret_cast<const u8*>(host_address) + k * sizeof(u32)));
      }
    }
    if ((i + 1) % FUNCTIONS_PER_MESSAGE == 0 || i + 1 == functions.size())
      LogReport("functions" + std::exchange(text, {}));
  }
}
