// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <span>
#include <vector>

#include "Common/CommonTypes.h"

namespace Arm11Gen
{
// Puts generated code in an order in which the CPU waits less.
//
// The ARM11 starts one instruction after the other, at most one per cycle. An instruction that
// needs a result which isn't there yet waits, and everything after it does, too: two cycles after a
// load, up to seven after most of what the VFP does. Often there is something else to do in the
// meantime, just a few instructions further on.
//
// Only what's between two instructions that have to stay where they are changes its order. These
// are branches, their targets, calls, all instructions that Arm11Emitter has for special purposes,
// and those that the caller names. What the code does stays the same if it accesses the memory at
// state_base (the address in that register, plus or minus a constant) in no other way.
class Scheduler
{
public:
  explicit Scheduler(u8 state_base) : m_state_base(state_base) {}

  // code: all code that may branch to its first main_count instructions, which are the ones that
  // get reordered. fixed: indices of instructions to leave where they are, in ascending order.
  void Run(std::span<u32> code, size_t main_count, std::span<const u32> fixed);

private:
  // What instructions read and write, as bits: r0-r14, the flags of the core and the VFP, and
  // memory. That's one bit per word for the CPU state, where words with the same bit are at least
  // this many words apart, and one for everything else.
  static constexpr u32 FLAGS = 16;
  static constexpr u32 VFP_FLAGS = 17;
  static constexpr u32 FIRST_STATE_WORD = 18;
  static constexpr u32 STATE_WORDS = 8;
  static constexpr u32 OTHER_MEMORY = FIRST_STATE_WORD + STATE_WORDS;
  static constexpr size_t CORE_REGS = 18;
  static constexpr u32 CORE_REGS_MASK = (1U << CORE_REGS) - 1;
  static constexpr size_t VFP_REGS = 32;

  // How many instructions can change places with each other, and how many after them may matter.
  static constexpr size_t MAX_GROUP = 32;
  static constexpr size_t MAX_FOLLOWING = 8;

  struct Instruction
  {
    u32 reads;
    u32 writes;
    u32 vfp_reads;  // S registers
    u32 vfp_writes;
    u32 early_reads;   // these are needed a cycle earlier than the others
    u32 quick_writes;  // these can be used in the next cycle, whatever the latency
    u8 latency;        // cycles until the results can be used
    u8 cycles;         // cycles until the next instruction can start
    bool can_move;
    bool goes_elsewhere;  // the next instruction doesn't follow, or only after a call
  };

  Instruction Decode(u32 word) const;
  // These return false for instructions they don't know.
  static bool DecodeDataProcessing(u32 word, Instruction* instruction);
  static bool DecodeMultiply(u32 word, Instruction* instruction);
  static bool DecodeMedia(u32 word, Instruction* instruction);
  static bool DecodeVFPDataProcessing(u32 word, Instruction* instruction);
  static bool DecodeVFPTransfer(u32 word, Instruction* instruction);
  bool DecodeLoadStore(u32 word, Instruction* instruction) const;
  bool DecodeExtraLoadStore(u32 word, Instruction* instruction) const;
  bool DecodeVFPLoadStore(u32 word, Instruction* instruction) const;
  // offset: from the base register, before any change of it.
  void AddMemoryAccess(u32 base, s32 offset, u32 size, bool is_load,
                       Instruction* instruction) const;
  static void AddBaseUpdate(u32 base, Instruction* instruction);

  void FindMarks(std::span<const u32> code, size_t main_count);

  // The first cycle in which an instruction has everything it needs.
  u32 GetReadyTime(const Instruction& instruction) const;
  void Execute(const Instruction& instruction, u32 time);

  void FindDependencies(std::span<const Instruction> group);
  void FindPriorities(std::span<const Instruction> group, std::span<const Instruction> following);
  void ReorderGroup(std::span<u32> code, std::span<const Instruction> group,
                    std::span<const Instruction> following);

  const u8 m_state_base;

  enum class Mark : u8
  {
    None,
    BranchTarget,
    Data,
  };
  std::vector<Mark> m_marks;
  std::vector<Instruction> m_instructions;

  // The cycle in which the next instruction can start, and those from which on the registers'
  // values can be used.
  u32 m_now;
  std::array<u32, CORE_REGS> m_core_ready;
  std::array<u32, VFP_REGS> m_vfp_ready;

  // For the instructions of a group: which others have to come first, and how many cycles before
  // the group's end each one should start.
  std::array<u32, MAX_GROUP> m_before;
  std::array<s16, MAX_GROUP> m_priority;
};
}  // namespace Arm11Gen
