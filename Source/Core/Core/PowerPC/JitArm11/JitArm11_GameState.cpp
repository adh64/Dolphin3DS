// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// What the game is doing right now, for the log: its registers and threads, and the functions that
// they are in.
//
// When a game is frozen, that shows where. To find out why, the log also gets the lists and objects
// that the game works with there, the code around, and what the program did for the first time
// before that: a game often freezes because of something that went wrong earlier.

#include "Core/PowerPC/JitArm11/JitArm11.h"

#include <algorithm>
#include <cstddef>
#include <functional>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "Common/CTR/BackgroundLog.h"
#include "Common/CommonTypes.h"
#include "Common/Swap.h"
#include "Core/Debugger/OSThread.h"
#include "Core/PowerPC/PowerPC.h"

using Core::Debug::OSContext;
using Core::Debug::OSThread;

namespace
{
// Where the games' operating system keeps its threads.
constexpr u32 FIRST_THREAD = 0x800000DC;
constexpr u32 CURRENT_THREAD = 0x800000E4;

constexpr u32 WORDS_PER_LINE = 16;
constexpr size_t MAX_MESSAGE_SIZE = 12 * 1024;
constexpr size_t MAX_THREADS = 40;
constexpr size_t MAX_CALLS = 40;
constexpr size_t MAX_LIST_LENGTH = 4096;
// How much of it gets logged.
constexpr size_t MAX_LOGGED_OBJECTS = 64;
constexpr u32 STACK_WORDS = 256;
constexpr u32 LARGE_OBJECT_WORDS = 96;
constexpr u32 SMALL_OBJECT_WORDS = 16;
constexpr u32 BYTES_AROUND_OBJECTS = 0x4000;
constexpr u32 MAX_BYTES_AROUND_OBJECTS = 0x20000;
constexpr u32 CODE_BEFORE_PC = 0x10000;
constexpr u32 CODE_AFTER_PC = 0x18000;
constexpr u32 CODE_AROUND_CALLS = 0x400;

using ReadWord = std::function<std::optional<u32>(u32 address)>;

class Report
{
public:
  explicit Report(ReadWord read) : m_read(std::move(read)) {}
  ~Report() { Flush(); }
  Report(const Report&) = delete;
  Report& operator=(const Report&) = delete;

  void AddLine(std::string_view line)
  {
    m_text += '\n';
    m_text += line;
    if (m_text.size() >= MAX_MESSAGE_SIZE)
      Flush();
  }

  // `begin` is what each line starts with, for its first address.
  void AddWords(u32 address, u32 words, const std::function<std::string(u32)>& begin)
  {
    std::string line;
    for (u32 i = 0; i < words; ++i)
    {
      const std::optional<u32> word = m_read(address + i * sizeof(u32));
      if (!word)
        break;
      if (i % WORDS_PER_LINE == 0)
      {
        if (i != 0)
          AddLine(line);
        line = begin(address + i * sizeof(u32));
      }
      fmt::format_to(std::back_inserter(line), " {:08x}", *word);
    }
    if (!line.empty())
      AddLine(line);
  }

  void AddData(u32 address, u32 words)
  {
    AddWords(address, words, [](u32 begin) { return fmt::format("  at {:08x}", begin); });
  }

  // Like the other reports that contain code: with physical addresses.
  void AddCode(u32 address, u32 words)
  {
    AddWords(address, words, [](u32 begin) { return fmt::format(" {:08x}:", begin & 0x3FFFFFFF); });
  }

private:
  void Flush()
  {
    if (!m_text.empty())
    {
      Common::CTR::BackgroundLog::Write(Common::Log::LogType::DYNA_REC,
                                        "Game: " + std::exchange(m_text, {}));
    }
  }

  ReadWord m_read;
  std::string m_text = "the game's state";
};

// Where the functions return to, that have saved this on their stack.
std::vector<u32> GetCalls(const ReadWord& read, u32 stack)
{
  std::vector<u32> calls;
  std::optional<u32> frame = read(stack);
  while (frame && *frame != 0 && calls.size() < MAX_CALLS)
  {
    const std::optional<u32> address = read(*frame + sizeof(u32));
    if (!address)
      break;
    calls.push_back(*address);
    frame = read(*frame);
  }
  return calls;
}

std::string DescribeCalls(const std::vector<u32>& calls)
{
  std::string text = "  called from";
  for (const u32 address : calls)
    fmt::format_to(std::back_inserter(text), " {:08x}", address);
  return text;
}

// The word at the start of many objects leads to the next one in a list. Returns the objects of
// this list, and which of them follows the last one, if any.
std::pair<std::vector<u32>, std::optional<size_t>> FollowList(const ReadWord& read, u32 address)
{
  std::vector<u32> objects;
  std::unordered_map<u32, size_t> found;
  while (address % sizeof(u32) == 0 && objects.size() < MAX_LIST_LENGTH)
  {
    const std::optional<u32> next = read(address);
    if (!next)
      break;
    if (const auto [it, is_new] = found.emplace(address, objects.size()); !is_new)
      return {objects, it->second};
    objects.push_back(address);
    address = *next;
  }
  return {objects, std::nullopt};
}

void AddThread(Report* report, const ReadWord& read, u32 thread, bool is_current)
{
  const auto field = [&](size_t offset) {
    return read(thread + static_cast<u32>(offset)).value_or(0);
  };
  const u32 stack = field(offsetof(OSContext, gpr) + sizeof(u32));
  report->AddLine(fmt::format(
      "thread {:08x}{}: state {:x}, suspended {}, priority {} (usually {}), in queue {:08x}, waits "
      "for mutex {:08x}, owns {:08x}, pc {:08x} msr {:08x} lr {:08x} stack {:08x} ({:08x} to "
      "{:08x})",
      thread, is_current ? " (current)" : "", field(offsetof(OSThread, state)) >> 16,
      static_cast<s32>(field(offsetof(OSThread, suspend))),
      static_cast<s32>(field(offsetof(OSThread, effective_priority))),
      static_cast<s32>(field(offsetof(OSThread, base_priority))),
      field(offsetof(OSThread, queue_addr)), field(offsetof(OSThread, mutex_addr)),
      field(offsetof(OSThread, mutex_queue)), field(offsetof(OSContext, srr0)),
      field(offsetof(OSContext, srr1)), field(offsetof(OSContext, lr)), stack,
      field(offsetof(OSThread, stack_end)), field(offsetof(OSThread, stack_addr))));
  // The current one's context is an old one.
  if (!is_current)
    report->AddLine(DescribeCalls(GetCalls(read, stack)));
}

// The objects of a damaged list are often in an array with others, that should be in the list, too.
// So this logs all of the memory around them, and then what it points to.
void AddSurroundings(Report* report, const ReadWord& read, std::vector<u32> objects,
                     const std::function<bool(u32)>& is_new_object)
{
  std::vector<std::pair<u32, u32>> areas;
  std::ranges::sort(objects);
  u32 bytes_left = MAX_BYTES_AROUND_OBJECTS;
  for (const u32 object : objects)
  {
    u32 begin = object;
    while (object - begin < BYTES_AROUND_OBJECTS && read(begin - sizeof(u32)))
      begin -= sizeof(u32);
    if (!areas.empty())
      begin = std::max(begin, areas.back().second);
    const u32 bytes = std::min(object + BYTES_AROUND_OBJECTS - begin, bytes_left);
    bytes_left -= bytes;
    if (!areas.empty() && areas.back().second == begin)
      areas.back().second += bytes;
    else
      areas.emplace_back(begin, begin + bytes);
    if (bytes_left == 0)
      break;
  }
  const auto is_in_area = [&](u32 address) {
    return std::ranges::any_of(
        areas, [&](const auto& area) { return address - area.first < area.second - area.first; });
  };

  size_t num_logged = 0;
  for (const auto& [begin, end] : areas)
  {
    report->AddLine("around the list");
    report->AddData(begin, (end - begin) / sizeof(u32));
  }
  for (const auto& [begin, end] : areas)
  {
    for (u32 i = begin; i < end && num_logged < 2 * MAX_LOGGED_OBJECTS; i += sizeof(u32))
    {
      const u32 address = read(i).value_or(0);
      if (is_in_area(address) || !is_new_object(address))
        continue;
      ++num_logged;
      report->AddLine(fmt::format("from {:08x}: {:08x}", i, address));
      report->AddData(address, LARGE_OBJECT_WORDS);
    }
  }
}

// All that the registers and the innermost functions' stack point to, but for code.
void AddObjects(Report* report, const ReadWord& read, const std::vector<u32>& registers, u32 stack,
                const std::function<bool(u32)>& is_code)
{
  std::unordered_set<u32> logged;
  // Of these, the first is the most likely one to be damaged. Some lists are meant to be like that.
  std::vector<u32> circle;
  const auto is_new_object = [&](u32 address) {
    return address % sizeof(u32) == 0 && read(address) && !is_code(address) &&
           logged.insert(address).second;
  };
  for (const u32 address : registers)
  {
    if (!is_new_object(address))
      continue;
    const auto [objects, repeated] = FollowList(read, address);
    const size_t num_logged = std::min(objects.size(), MAX_LOGGED_OBJECTS);
    std::string text = fmt::format("list from {:08x}: {} objects", address, objects.size());
    if (repeated)
    {
      fmt::format_to(std::back_inserter(text), ", in a circle: number {} again", *repeated);
      if (circle.empty())
        circle = objects;
    }
    if (objects.size() > 1)
    {
      text += ":";
      for (size_t i = 0; i < num_logged; ++i)
        fmt::format_to(std::back_inserter(text), " {:08x}", objects[i]);
    }
    report->AddLine(text);
    for (size_t i = 0; i < num_logged; ++i)
    {
      if (i == 0 || logged.insert(objects[i]).second)
        report->AddData(objects[i], i == 0 ? LARGE_OBJECT_WORDS : SMALL_OBJECT_WORDS);
    }
  }

  report->AddLine("stack");
  report->AddData(stack, STACK_WORDS);
  for (u32 i = 0; i < STACK_WORDS / 2 && logged.size() < 4 * MAX_LOGGED_OBJECTS; ++i)
  {
    const u32 address = read(stack + i * sizeof(u32)).value_or(0);
    const bool is_on_stack = address - stack < STACK_WORDS * sizeof(u32);
    if (!is_on_stack && is_new_object(address))
    {
      report->AddLine(fmt::format("on the stack: {:08x}", address));
      report->AddData(address, LARGE_OBJECT_WORDS);
    }
  }
  if (!circle.empty())
    AddSurroundings(report, read, circle, is_new_object);
}
}  // namespace

void JitArm11::LogGameState(bool is_frozen)
{
  const ReadWord read = [this](u32 address) -> std::optional<u32> {
    const u32 host_address = HostAddress(address);
    if (host_address == 0)
      return std::nullopt;
    return Common::swap32(reinterpret_cast<const u8*>(host_address));
  };
  Report report(read);

  const std::vector<u32> registers(std::begin(m_ppc_state.gpr), std::end(m_ppc_state.gpr));
  const u32 pc = m_ppc_state.pc;
  const u32 stack = registers[1];
  report.AddLine(fmt::format("pc {:08x} lr {:08x} ctr {:08x} cr {:08x} xer {:08x} msr {:08x} srr0 "
                             "{:08x} srr1 {:08x} exceptions {:x}",
                             pc, LR(m_ppc_state), CTR(m_ppc_state), m_ppc_state.cr.Get(),
                             m_ppc_state.GetXER().Hex, m_ppc_state.msr.Hex, SRR0(m_ppc_state),
                             SRR1(m_ppc_state), m_ppc_state.Exceptions));
  std::string text = "registers";
  for (const u32 value : registers)
    fmt::format_to(std::back_inserter(text), " {:08x}", value);
  report.AddLine(text);
  const std::vector<u32> calls = GetCalls(read, stack);
  report.AddLine(DescribeCalls(calls));

  const u32 current_thread = read(CURRENT_THREAD).value_or(0);
  u32 thread = read(FIRST_THREAD).value_or(0);
  for (size_t i = 0; i < MAX_THREADS && read(thread); ++i)
  {
    AddThread(&report, read, thread, thread == current_thread);
    thread = read(thread + static_cast<u32>(offsetof(OSThread, thread_link))).value_or(0);
  }
  if (!is_frozen)
    return;

  const u32 code_begin = std::max(pc, 0x80000000 + CODE_BEFORE_PC) - CODE_BEFORE_PC;
  AddObjects(&report, read, registers, stack, [&](u32 address) {
    return address - code_begin < CODE_BEFORE_PC + CODE_AFTER_PC ||
           std::ranges::find(calls, address) != calls.end();
  });

  // How often blocks ran in the interpreter, before they were compiled.
  text = "first runs of the code from there";
  size_t count = 0;
  for (u32 address = code_begin; address < pc + CODE_AFTER_PC; address += sizeof(u32))
  {
    if (const u32 runs = m_runs[GetRunsIndex(address)].count; runs != 0)
    {
      fmt::format_to(std::back_inserter(text), "{}{:08x}*{}", count++ % 12 == 0 ? "\n " : " ",
                     address, runs);
    }
  }
  report.AddLine(text);
  text = "the last first runs";
  count = 0;
  const u32 num_known = std::min<u32>(m_num_interpreted, m_interpreted_blocks.size());
  for (u32 i = m_num_interpreted - num_known; i != m_num_interpreted; ++i)
  {
    if (count % 4096 == 4095)
      report.AddLine(std::exchange(text, "and"));
    fmt::format_to(std::back_inserter(text), "{}{:08x}", count++ % 16 == 0 ? "\n " : " ",
                   m_interpreted_blocks[i % m_interpreted_blocks.size()]);
  }
  report.AddLine(text);

  report.AddLine("code");
  report.AddCode(code_begin, (CODE_BEFORE_PC + CODE_AFTER_PC) / sizeof(u32));
  for (const u32 address : calls)
  {
    if (address - code_begin >= CODE_BEFORE_PC + CODE_AFTER_PC)
      report.AddCode(address - CODE_AROUND_CALLS, 2 * CODE_AROUND_CALLS / sizeof(u32));
  }
}
