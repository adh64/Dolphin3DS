// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/PowerPC/BadAccessLog.h"

#include <algorithm>
#include <bit>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

#include <fmt/format.h>

#include "Common/Align.h"
#include "Common/CommonTypes.h"
#include "Common/Logging/Log.h"
#include "Common/MsgHandler.h"
#include "Common/Swap.h"
#include "Core/HW/Memmap.h"
#include "Core/PowerPC/Gekko.h"
#include "Core/PowerPC/JitInterface.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/System.h"

namespace PowerPC
{
namespace
{
constexpr size_t MAX_REPORTS = 12;
constexpr u32 MAX_JUMP_REPORTS = 2;
constexpr size_t MAX_CALLS = 16;
constexpr size_t CALLS_WITH_CODE = 4;
constexpr u32 WORDS_PER_LINE = 8;

u32 PhysicalAddress(u32 address)
{
  return address & 0x3FFFFFFF;
}

// Reads emulated RAM without a word if there's none at the address.
std::optional<u32> ReadWord(Memory::MemoryManager& memory, u32 address)
{
  const u32 physical = PhysicalAddress(address);
  if ((address & 3) != 0)
    return std::nullopt;
  if (physical < memory.GetRamSizeReal())
    return Common::swap32(memory.GetRAM() + physical);
  if (const u32 offset = physical - 0x10000000;
      memory.GetEXRAM() && offset < memory.GetExRamSizeReal())
  {
    return Common::swap32(memory.GetEXRAM() + offset);
  }
  return std::nullopt;
}

// A line for each 8 words, in the form that the code in the profile has, too.
void AddWords(std::string* text, Memory::MemoryManager& memory, u32 address, u32 count)
{
  for (u32 i = 0; i < count; ++i)
  {
    const u32 word_address = address + i * sizeof(u32);
    const std::optional<u32> word = ReadWord(memory, word_address);
    if (!word)
      return;
    if (i % WORDS_PER_LINE == 0)
      fmt::format_to(std::back_inserter(*text), "\n {:08x}:", PhysicalAddress(word_address));
    fmt::format_to(std::back_inserter(*text), " {:08x}", *word);
  }
}

// The return addresses on the stack, innermost first.
std::vector<u32> FindCalls(Memory::MemoryManager& memory, u32 stack_pointer)
{
  std::vector<u32> calls;
  std::optional<u32> frame = ReadWord(memory, stack_pointer);
  while (frame && *frame > stack_pointer && calls.size() < MAX_CALLS)
  {
    const std::optional<u32> return_address = ReadWord(memory, *frame + sizeof(u32));
    if (!return_address)
      break;
    calls.push_back(*return_address);
    stack_pointer = *frame;
    frame = ReadWord(memory, stack_pointer);
  }
  return calls;
}

std::string Describe(Core::System& system)
{
  const PowerPCState& state = system.GetPPCState();
  Memory::MemoryManager& memory = system.GetMemory();
  std::string text = fmt::format("LR {:08x} CTR {:08x} CR {:08x}. Registers when this block began, "
                                 "or later:",
                                 u32(LR(state)), u32(CTR(state)), state.cr.Get());
  for (u32 i = 0; i < std::size(state.gpr); ++i)
    fmt::format_to(std::back_inserter(text), "{}{:08x}", i % 8 == 0 ? "\n  " : " ",
                   u32(state.gpr[i]));

  const std::vector<u32> calls = FindCalls(memory, state.gpr[1]);
  text += "\nReturn addresses on the stack:";
  for (const u32 call : calls)
    fmt::format_to(std::back_inserter(text), " {:08x}", call);

  text += "\nCode:";
  AddWords(&text, memory, state.pc - 32 * sizeof(u32), 40);
  AddWords(&text, memory, LR(state) - 16 * sizeof(u32), 24);
  for (size_t i = 0; i < std::min(calls.size(), CALLS_WITH_CODE); ++i)
  {
    if (calls[i] != LR(state))
      AddWords(&text, memory, calls[i] - 16 * sizeof(u32), 24);
  }

  text += "\nMemory at the registers that point to some:";
  for (u32 i = 3; i < std::size(state.gpr); ++i)
  {
    if (i == 13 || !ReadWord(memory, state.gpr[i] & ~3U) || state.gpr[i] < 0x80000000)
      continue;
    fmt::format_to(std::back_inserter(text), "\n r{}", i);
    AddWords(&text, memory, state.gpr[i] & ~3U, 16);
  }
  return text;
}
}  // namespace

void BadAccessLog::Add(Core::System& system, u32 address, bool write)
{
  const char* const kind = write ? "write to" : "read from";
  const u32 pc = system.GetPPCState().pc;
  ++m_count;
  if (std::ranges::find(m_reported, pc) != m_reported.end() || m_reported.size() >= MAX_REPORTS)
  {
    if (m_count >= 100 && std::has_single_bit(m_count))
    {
      WARN_LOG_FMT(MASTER_LOG, "{} invalid memory accesses so far. This one: {} {:08x}, PC {:08x}",
                   m_count, kind, address, pc);
    }
    return;
  }

  if (m_reported.empty())
  {
    PanicAlertFmtT("The game used an address where there's nothing ({0:#010x}). It would have "
                   "crashed on real hardware, so this is probably a mistake of the emulator's. "
                   "dolphin.log has the details.",
                   address);
  }
  m_reported.push_back(pc);
  WARN_LOG_FMT(MASTER_LOG, "Invalid {} {:08x} at {:08x}. {}", kind, address, pc, Describe(system));
}

void BadAccessLog::AddJump(Core::System& system, u32 address)
{
  const PowerPCState& state = system.GetPPCState();
  // For games that use a page table, it's normal that there's no memory yet.
  if (state.spr[SPR_SDR] != 0 || m_jumps++ >= MAX_JUMP_REPORTS)
    return;

  Memory::MemoryManager& memory = system.GetMemory();
  std::string text = Describe(system);
  text += "\nThe stack:";
  AddWords(&text, memory, Common::AlignDown(u32(state.gpr[1]), 32) - 128, 96);
  // Where the SDK keeps the address of the registers of the current thread or interrupt handler.
  constexpr u32 CURRENT_CONTEXT = 0x800000D4;
  constexpr u32 CONTEXT_WORDS = 0x72;
  if (const std::optional<u32> context = ReadWord(memory, CURRENT_CONTEXT))
  {
    text += "\nThe current context:";
    AddWords(&text, memory, *context, CONTEXT_WORDS);
  }
  WARN_LOG_FMT(MASTER_LOG, "The game went on at {:08x}, where there's no code. {}", address, text);
  WARN_LOG_FMT(MASTER_LOG, "The last exceptions, {}",
               system.GetPowerPC().GetExceptionHistory().Describe());
  WARN_LOG_FMT(MASTER_LOG, "{}", system.GetJitInterface().DescribeLastSteps());
  if (m_jumps == 1)
  {
    PanicAlertFmtT("The game has crashed: it went on at {0:#010x}, where there's no code. This is "
                   "probably a mistake of the emulator's. dolphin.log has the details.",
                   address);
  }
}
}  // namespace PowerPC
