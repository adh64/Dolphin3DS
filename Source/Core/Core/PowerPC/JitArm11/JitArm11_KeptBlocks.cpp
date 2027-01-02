// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Blocks that are used again.
//
// Games load code over other code all the time: for each level, each menu and each movie. Then the
// blocks of the old code can't be used any more, but most of them will be needed again: when the
// game loads the same code to the same place. Compiling them takes a while, and before that, their
// first runs are in the interpreter. So they stay where they are, out of use, until they're the
// oldest ones in their ring. When the program gets to the address of such a block, CanRevive()
// finds out whether it's still right for what's there now:
//   - All code that it was compiled from, and all that was looked at for it, has to be the same.
//     There's a checksum of that.
//   - The rest of what it was compiled for has to be so again: see Assumptions.
//   - There are no new hooks in it, and its calls still have the right kind of check in front of
//     them (see JitArm11_DrawCode.cpp).
// Where its loads and stores go, for example, doesn't matter: blocks find that out themselves.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <utility>

#include "Common/CTR/CTRMemory.h"
#include "Common/CTR/CpuProfile.h"
#include "Common/CommonTypes.h"
#include "Common/Logging/Log.h"
#include "Core/HLE/HLE.h"
#include "Core/HW/Memmap.h"
#include "Core/PowerPC/DrawCode/Skipper.h"
#include "Core/PowerPC/Gekko.h"
#include "Core/PowerPC/JitArm11/JitArm11.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/System.h"

namespace
{
// Programs run at these addresses in MEM1 and MEM2.
constexpr u32 CACHED_MEMORY = 0x80000000;
constexpr u32 LINE_SIZE = 32;
// A block takes about 300 bytes besides its code. If less than this is free, blocks that aren't in
// use have to go.
constexpr size_t MIN_FREE_MEMORY = 8 * 1024 * 1024;
constexpr u32 BLOCKS_PER_MEMORY_CHECK = 64;
constexpr size_t MAX_KNOWN_ASSUMPTIONS = 256;
// How often a kept block is looked for during the first runs. (The code may still be another one.)
constexpr u32 RUNS_PER_LOOK = 8;
}  // namespace

// --- What blocks are compiled for ---

void JitArm11::UpdateAssumptions()
{
  CompleteJob();
  m_assumptions_changed = false;
  Assumptions assumptions;
  assumptions.ram_areas = m_ram_areas;
  // (IBAT0U to DBAT3L, and IBAT4U to DBAT7L)
  static_assert(SPR_DBAT3L == SPR_IBAT0U + 15 && SPR_DBAT7L == SPR_IBAT4U + 15);
  std::copy_n(&m_ppc_state.spr[SPR_IBAT0U], 16, assumptions.bats.begin());
  std::copy_n(&m_ppc_state.spr[SPR_IBAT4U], 16, assumptions.bats.begin() + 16);
  assumptions.hid4 = m_ppc_state.spr[SPR_HID4];
  assumptions.steady_guests = m_steady;
  assumptions.is_data_cache_on = m_dce_snapshot;
  assumptions.is_so_possible = m_so_possible;
  assumptions.is_clock_usual = m_clock_factor == 1.0f;

  auto it = std::ranges::find(m_known_assumptions, assumptions);
  if (it == m_known_assumptions.end())
  {
    if (m_known_assumptions.size() == MAX_KNOWN_ASSUMPTIONS)
    {
      ClearCache();
      m_known_assumptions.clear();
    }
    m_known_assumptions.push_back(assumptions);
    it = m_known_assumptions.end() - 1;
  }
  m_assumptions = static_cast<u16>(it - m_known_assumptions.begin());
}

// --- Out of use ---

void JitArm11::SetBlocksAside(bool is_code_running)
{
  if (!m_dispatch_table)  // (before Init)
    return;
  DropJob();
  AssignSamples();

  // Their exits are linked again before they're used. So there's nothing to change in them now,
  // except that running code mustn't get into one of them any more.
  m_skip_patches = !is_code_running;
  m_block_cache.SetAllAside();
  m_skip_patches = false;
  m_pending_patches.clear();
  ClearDispatchTable();
  m_steady_unchecked = 0;
  m_clear_requested = false;
  m_assumptions_changed = true;
}

// After a block was compiled.
void JitArm11::PrepareToKeep(JitBlock* block)
{
  block->is_hot = m_is_hot;
  block->unchecked_guests = static_cast<u8>(m_unchecked_guests);
  block->assumptions = m_assumptions;
  block->can_be_kept = CanBeKept(*block);
  if (!block->can_be_kept)
    return;
  block->code_checksum = GetCodeChecksum(*block);
  block->calls = m_calls;
  ++m_num_new_blocks;
}

bool JitArm11::CanBeKept(const JitBlock& block) const
{
  return !m_is_compatible && !IsDebuggingEnabled() && !IsBranchWatchEnabled() && !jo.memcheck &&
         IsSupervisorMode() && m_ppc_state.spr[SPR_SDR] == 0 &&
         block.effectiveAddress == (block.physicalAddress | CACHED_MEMORY) && !HasHook(block) &&
         !HasFunctionCheck(block);
}

bool JitArm11::KeepBlock(JitBlock* block)
{
  if (!block->can_be_kept)
    return false;
  if (m_blocks_until_memory_check-- == 0)
  {
    m_blocks_until_memory_check = BLOCKS_PER_MEMORY_CHECK - 1;
    m_has_memory_for_kept_blocks = Common::CTR::GetFreeAppMemory() >= MIN_FREE_MEMORY;
    if (!m_has_memory_for_kept_blocks)
      EraseKeptBlocks();
  }
  if (!m_has_memory_for_kept_blocks)
    return false;

  if (!m_skip_patches)
  {
    // DestroyBlockEntry() is going to overwrite this.
    u32* words = block->entry_code.data();
    for (const u8* const code : GetRedirectedCode(*block))
    {
      std::memcpy(words, code, REDIRECT_WORDS * sizeof(u32));
      words += REDIRECT_WORDS;
    }
    block->is_redirected = true;
  }
  m_runs[GetRunsIndex(block->effectiveAddress)].has_kept_block = true;
  return true;
}

void JitArm11::EraseKeptBlocks()
{
  if (m_block_cache.GetKeptBlockCount() == 0)
    return;
  NOTICE_LOG_FMT(DYNA_REC, "JitArm11: no memory for {} blocks that aren't in use",
                 m_block_cache.GetKeptBlockCount());
  AssignSamples();
  ForEachHeader([](BlockHeader* header) {
    if (header->block && header->block->is_kept)
      header->block = nullptr;
  });
  m_block_cache.EraseKeptBlocks();
}

// Erases all blocks that is_wrong accepts, in use or not, and returns how many that were. Generated
// code mustn't be running.
u32 JitArm11::EraseBlocks(const std::function<bool(const JitBlock&)>& is_wrong)
{
  u32 num_erased = 0;
  m_skip_redirects = true;
  ForEachHeader([&](BlockHeader* header) {
    JitBlock* const block = header->block;
    if (!block || !is_wrong(*block))
      return;
    if (num_erased++ == 0)
      AssignSamples();
    if (block->is_kept)
    {
      header->block = nullptr;
      m_block_cache.EraseKeptBlock(*block);
    }
    else
    {
      m_block_cache.EraseSingleBlock(*block);
    }
  });
  m_skip_redirects = false;
  FlushCode(nullptr, nullptr);
  return num_erased;
}

// --- Back into use ---

// Undoes what DestroyBlockEntry() has done.
void JitArm11::RestoreEntries(JitBlock* block)
{
  if (!std::exchange(block->is_redirected, false))
    return;
  const u32* words = block->entry_code.data();
  for (u8* const code : GetRedirectedCode(*block))
  {
    std::memcpy(code, words, REDIRECT_WORDS * sizeof(u32));
    words += REDIRECT_WORDS;
  }
}

bool JitArm11::HasHook(const JitBlock& block)
{
  return std::ranges::any_of(block.physical_addresses, [](const auto& range) {
    return HLE::HasHook(range.first | CACHED_MEMORY, range.second - range.first);
  });
}

// Of the code that the emulated CPU finds at all of the block's addresses.
u64 JitArm11::GetCodeChecksum(const JitBlock& block) const
{
  constexpr u64 START = 0xCBF29CE484222325;
  constexpr u64 FACTOR = 0x9E3779B97F4A7C15;
  u64 checksum = START;
  auto& memory = m_system.GetMemory();
  std::array<u32, LINE_SIZE / sizeof(u32)> line;
  for (const auto& [begin, end] : block.physical_addresses)
  {
    for (u32 address = begin; address < end;)
    {
      const u32 line_address = address & ~(LINE_SIZE - 1);
      m_ppc_state.iCache.ReadInstructionLine(memory, m_ppc_state, line_address, line);
      const u32 line_end = std::min(end, line_address + LINE_SIZE);
      for (; address < line_end; address += sizeof(u32))
      {
        checksum = (checksum ^ line[(address - line_address) / sizeof(u32)]) * FACTOR;
        checksum ^= checksum >> 32;
      }
    }
  }
  return checksum;
}

// Comes after IsFirstRun().
bool JitArm11::MayHaveKeptBlock(u32 address, bool is_first_run) const
{
  const FirstRuns& runs = m_runs[GetRunsIndex(address)];
  return runs.has_kept_block && (!is_first_run || runs.count % RUNS_PER_LOOK == 1);
}

bool JitArm11::CanRevive(const JitBlock& block) const
{
  if (block.assumptions != m_assumptions || HasHook(block) || HasFunctionCheck(block) ||
      GetCodeChecksum(block) != block.code_checksum)
  {
    return false;
  }
  return !m_skipper.IsOn() || std::ranges::all_of(block.calls, [this](u32 call) {
    const u32 address = call & ~CALL_CHECKS;
    const UGeckoInstruction inst = m_code_reader.Read(address).hex;
    const u32 function = SignExt26(inst.LI << 2) + (inst.AA ? 0 : address);
    const DrawCode::CallKind kind =
        inst.OPCD == 18 ? m_skipper.GetCallKind(address + 4, function) : DrawCode::CallKind::Other;
    // (There's no room for more about the kind.)
    const u32 check = call & CALL_CHECKS;
    return kind == DrawCode::CallKind::ThisPicture ? check == CHECKED_DRAW_CALL :
                                                     !DrawCode::CanBeSkipped(kind) && check == 0;
  });
}

const u8* JitArm11::ReviveBlock()
{
  const Common::CTR::CpuProfile::Scope reviving(Common::CTR::CpuProfile::Activity::Compile,
                                                REVIVING);
  m_code_reader.Clear();
  const u32 address = m_ppc_state.pc;
  const bool has_to_be_hot = IsHot(address);
  JitBlock* block = nullptr;
  do
  {
    block = m_block_cache.FindKeptBlock(
        address, m_ppc_state.feature_flags, [this, has_to_be_hot](const JitBlock& kept_block) {
          return (kept_block.is_hot || !has_to_be_hot) && CanRevive(kept_block);
        });
    if (!block)
      return nullptr;
  } while (!CheckCallsOf(*block));

  AddStep(Step::Revive, address);
  ++m_revived_blocks;
  m_steady_unchecked |= block->unchecked_guests;
  const u32 index = GetRunsIndex(address);
  m_runs[index].count = static_cast<u8>(GetMaxFirstRuns(index));
  if (!block->is_hot)
    m_skipper.OnNewBlock();
  else if (m_hot_blocks.insert(address).second)
    m_watches_left[address] = WATCHES;
  NoteDoubles(address, block->double_operands);

  RestoreEntries(block);
  m_new_block_begin = block->near_begin + sizeof(BlockHeader);
  m_new_block_end = block->near_end;
  m_block_cache.ReviveBlock(*block, jo.enableBlocklink);
  FlushCode(std::exchange(m_new_block_begin, nullptr), std::exchange(m_new_block_end, nullptr));
  return block->normalEntry;
}
