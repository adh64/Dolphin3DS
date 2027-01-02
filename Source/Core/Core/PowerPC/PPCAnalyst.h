// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <functional>
#include <limits>
#include <optional>
#include <span>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Common/BitSet.h"
#include "Common/CommonTypes.h"
#include "Common/FlatRangeSet.h"
#include "Common/SmallVector.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PPCTables.h"

class PPCSymbolDB;

namespace Common
{
struct Symbol;
}

namespace Core
{
class CPUThreadGuard;
}

namespace PPCAnalyst
{
enum class BranchAction : u8
{
  Normal,
  // The analyzer followed the branch, and thus the next instruction corresponds to its target. This
  // can only be done if the branch is unconditional.
  Follow,
  // The analyzer followed a conditional branch, because only its target leads back to the start of
  // the block, or because it's usually taken. The next instruction in the block corresponds to the
  // target, and the block is left if the branch isn't taken.
  FollowConditional,
  // A short forward branch over instructions that the JIT can run conditionally. They are in the
  // block, and the block goes on at the branch's target, whether it's taken or not.
  Skip,
  // The jump at the end of the instructions that a Skip branch skips, over a few that only run if
  // the first branch was taken: the "else" part.
  SkipElse,
  // The branch represents a loop with idempotent properties: if the condition is true, then the
  // emulation should skip directly to timing handling, as interrupts are the only thing that can
  // change the loop's effects.
  IdleLoop,
};

struct CodeOp  // 16B
{
  UGeckoInstruction inst;
  const GekkoOPInfo* opinfo = nullptr;
  u32 address = 0;
  u32 branchTo = 0;  // if UINT32_MAX, not a branch
  BitSet32 regsIn;
  BitSet32 regsOut;
  BitSet32 fregsIn;
  s8 fregOut = 0;
  BitSet8 crIn;
  BitSet8 crOut;
  BranchAction branchAction = {};
  BitSet8 wantsCR;
  bool wantsFPRF = false;
  bool wantsCA = false;
  bool wantsCAInFlags = false;
  BitSet8 outputCR;
  bool outputFPRF = false;
  bool outputCA = false;
  bool canEndBlock = false;
  bool canCauseException = false;
  bool skipLRStack = false;
  bool skip = false;  // followed BL-s for example
  u8 skipCount = 0;   // for Skip and SkipElse: how many instructions there are before the target
  bool turnsInterruptsOff = false;  // for an mtmsr that doesn't end the block
  BitSet8 crWillBeRead;
  BitSet8 crWillBeWritten;
  BitSet8 crDiscardable;
  // which registers are still needed after this instruction in this block
  BitSet32 gprWillBeRead;
  BitSet32 gprWillBeWritten;
  BitSet32 fprWillBeRead;
  BitSet32 fprWillBeWritten;
  // which registers have values which are known to be unused after this instruction
  BitSet32 gprDiscardable;
  BitSet32 fprDiscardable;
  // we do double stores from GPRs, so we don't want to load a PowerPC floating point register into
  // an XMM only to move it again to a GPR afterwards.
  BitSet32 fprInXmm;
  // whether an fpr is known to be an actual single-precision value at this point in the block.
  BitSet32 fprIsSingle;
  // whether an fpr is known to have identical top and bottom halves (e.g. due to a single
  // instruction)
  BitSet32 fprIsDuplicated;
  // whether an fpr is the output of a single-precision arithmetic instruction, i.e. whether we can
  // convert between single and double formats by just using the host machine's instruction for it.
  // (The reason why we can't always do this is because some games rely on the exact bits of
  // denormals and SNaNs being preserved as long as no arithmetic operation is performed on them.)
  BitSet32 fprIsStoreSafeBeforeInst;
  BitSet32 fprIsStoreSafeAfterInst;

  BitSet32 GetFregsOut() const
  {
    BitSet32 result;

    if (fregOut >= 0)
      result[fregOut] = true;

    return result;
  }
};

struct BlockStats
{
  u32 numCycles;
};

struct BlockRegStats
{
  bool any;
};

using CodeBuffer = std::vector<CodeOp>;

struct CodeBlock
{
  // Beginning PPC address.
  u32 m_address = 0;

  // Number of instructions
  // Gives us the size of the block.
  u32 m_num_instructions = 0;

  // Some basic statistics about the block.
  BlockStats* m_stats = nullptr;

  // Register statistics about the block.
  BlockRegStats* m_gpa = nullptr;
  BlockRegStats* m_fpa = nullptr;

  // Are we a broken block?
  bool m_broken = false;

  // Did we have a memory_exception?
  bool m_memory_exception = false;

  // From AnalyzeUsualPath: does a busy wait loop start where the block ends?
  bool m_leads_to_busy_wait = false;

  // Which GQRs this block uses, if any.
  BitSet8 m_gqr_used;

  // Which GQRs this block modifies, if any.
  BitSet8 m_gqr_modified;

  // Which GPRs this block reads from before defining, if any.
  BitSet32 m_gpr_inputs;

  // Which memory locations are occupied by this block.
  Common::FlatRangeSet<u32> m_physical_addresses;
};

// Reads the instructions that are looked at to compile a block, a cache line at a time: compiling
// reads many of them more than once, and looking each one up in the emulated instruction cache
// took a quarter of its time.
class InstructionReader
{
public:
  static constexpr u32 LINE_SIZE = 32;
  struct Line
  {
    u32 address = NO_LINE;
    PowerPC::TryReadInstResult first{};
    std::array<u32, LINE_SIZE / sizeof(u32)> instructions{};
  };

  // Has to be called whenever the emulated CPU has run.
  void Clear();

  // From here on, it only uses what works while the emulated CPU runs on another thread (see
  // MMU::TranslateCodeWithBats), and remembers what it has read since Clear().
  void SetInBackground(bool is_in_background) { m_is_in_background = is_in_background; }
  // Whether any of that isn't what the emulated CPU finds there, as it has changed or as the
  // instruction cache has something else. (The emulated CPU must not run meanwhile.)
  bool HasCodeChanged() const;

  const Line& ReadLine(u32 address)
  {
    Line& line = m_lines[(address / LINE_SIZE) % m_lines.size()];
    if (line.address != (address & ~(LINE_SIZE - 1))) [[unlikely]]
      Fill(&line, address);
    return line;
  }

  PowerPC::TryReadInstResult Read(u32 address)
  {
    const Line& line = ReadLine(address);
    const u32 offset = address & (LINE_SIZE - 1);
    return {line.first.valid, line.first.from_bat, line.instructions[offset / sizeof(u32)],
            line.first.physical_address + offset};
  }

private:
  static constexpr u32 NO_LINE = 1;
  void Fill(Line* line, u32 address);

  std::array<Line, 16> m_lines;
  bool m_is_in_background = false;
  std::vector<Line> m_read_lines;
};

class BranchHistory;

// What's known about where the code returns to, while going along it.
class ReturnTracker
{
public:
  void Call(u32 return_address);  // a call that's followed
  // A return that's followed. Without a value, it's to whatever called the first function.
  std::optional<u32> Return();
  // Any other instruction, with the GPRs it writes.
  void Update(UGeckoInstruction inst, u32 written_gprs)
  {
    switch (inst.OPCD)
    {
    case 16:  // bc
    case 18:  // b
    case 19:  // bclr, bcctr
    case 31:  // mflr, mtlr
    case 32:  // lwz
      UpdateSpecial(inst, written_gprs);
      break;
    default:
      m_saved_addresses &= ~written_gprs;
      break;
    }
  }
  // Whether LR may have something other than a return address.
  bool IsLost() const { return m_is_lost; }
  void SetLost() { m_is_lost = true; }
  bool operator==(const ReturnTracker&) const = default;
  // How many of the functions that were called haven't returned yet.
  std::size_t GetDepth() const { return m_count; }

  static constexpr std::size_t MAX_DEPTH = 3;

private:
  void UpdateSpecial(UGeckoInstruction inst, u32 written_gprs);

  std::array<u32, MAX_DEPTH> m_addresses{};
  u8 m_count = 0;
  bool m_is_lost = false;
  // GPRs that have a return address: at first r0, which functions use for theirs.
  u32 m_saved_addresses = 1;
};

// Games switch interrupts off and back on all the time. For JITs that don't end a block there:
// finds the mtmsr instructions that only do that. What they write is a copy of the MSR from the
// same block in which nothing but the EE bit may have changed.
class InterruptSwitchFinder
{
public:
  bool IsSwitch(UGeckoInstruction inst) const;
  // Of these: whether it turns interrupts off for sure.
  bool TurnsOff(UGeckoInstruction inst) const { return ((m_off >> inst.RS) & 1) != 0; }
  // Any instruction, with the GPRs it writes. (Most code never reads the MSR.)
  void Update(UGeckoInstruction inst, u32 written_gprs)
  {
    const bool is_mfmsr = inst.OPCD == 31 && inst.SUBOP10 == 83;
    if (is_mfmsr || m_copies != 0)
      UpdateCopies(inst, written_gprs);
  }
  // The program may also have come here another way.
  void Join(const InterruptSwitchFinder& other);

private:
  void UpdateCopies(UGeckoInstruction inst, u32 written_gprs);

  // GPRs with a copy of the MSR, and those of them in which EE is 0.
  u32 m_copies = 0;
  u32 m_off = 0;
};

class PPCAnalyzer
{
public:
  enum AnalystOption
  {
    // Conditional branch continuing
    // If the JIT core supports conditional branches within the blocks
    // Block will end on unconditional branch or other ENDBLOCK flagged instruction.
    // Requires JIT support to be enabled.
    OPTION_CONDITIONAL_CONTINUE = (1 << 0),

    // Try to inline unconditional branches/calls/returns.
    // Also track the LR value to follow unconditional return instructions.
    // Might require JIT intervention to support it correctly.
    // Especially if the BLR optimization is used.
    OPTION_BRANCH_FOLLOW = (1 << 1),

    // Complex blocks support jumping backwards on to themselves.
    // Happens commonly in loops, pretty complex to support.
    // May require register caches to use register usage metrics.
    // XXX: NOT COMPLETE
    OPTION_COMPLEX_BLOCK = (1 << 2),

    // Similar to complex blocks.
    // Instead of jumping backwards, this jumps forwards within the block.
    // Requires JIT support to work.
    // XXX: NOT COMPLETE
    OPTION_FORWARD_JUMP = (1 << 3),

    // Reorder compare/Rc instructions next to their associated branches and
    // merge in the JIT (for common cases, anyway).
    OPTION_BRANCH_MERGE = (1 << 4),

    // Reorder carry instructions next to their associated branches and pass
    // carry flags in the x86 flags between them, instead of in XER.
    OPTION_CARRY_MERGE = (1 << 5),

    // Reorder cror instructions next to their associated fcmp.
    OPTION_CROR_MERGE = (1 << 6),
  };

  // Option setting/getting
  void SetOption(AnalystOption option) { m_options |= option; }
  void ClearOption(AnalystOption option) { m_options &= ~(option); }
  bool HasOption(AnalystOption option) const { return !!(m_options & option); }
  void SetDebuggingEnabled(bool enabled) { m_is_debugging_enabled = enabled; }
  void SetBranchFollowingEnabled(bool enabled) { m_enable_branch_following = enabled; }
  void SetFloatExceptionsEnabled(bool enabled) { m_enable_float_exceptions = enabled; }
  void SetDivByZeroExceptionsEnabled(bool enabled) { m_enable_div_by_zero_exceptions = enabled; }
  // For JITs with little room for code. Blocks that go on as far as they can have most code in
  // them several times, once for every path that leads there. With a threshold, they end where
  // another path joins, if they have at least that many instructions, and before loops; and only
  // calls of short functions and short jumps are followed. A block that starts in a short loop is
  // the way around that loop instead. 0: no such limits.
  void SetJoinThreshold(u32 instructions) { m_join_threshold = instructions; }
  // For JITs that can run some instructions conditionally: says which ones. (See
  // BranchAction::Skip. Only for use with a join threshold.)
  using CanRunConditionally = bool (*)(UGeckoInstruction inst);
  void SetShortSkips(CanRunConditionally function) { m_can_run_conditionally = function; }
  // Whether a whole loop may become one block.
  void SetLoops(bool enabled) { m_finds_loops = enabled; }
  // For JITs that have code of their own for some loops: says whether a round of one of them starts
  // with this instruction. No block goes on in there from elsewhere. It's only asked about the
  // instructions in this list. (Only for use with a join threshold.)
  using IsOwnLoop = std::function<bool(u32 address, UGeckoInstruction first)>;
  void SetOwnLoops(std::span<const u32> first_instructions, IsOwnLoop function);
  // For JITs that find out by themselves which registers and flags the instructions use, and don't
  // need to know anything about them but where they lead: that saves a good part of the time.
  void SetRegisterUse(bool enabled) { m_finds_register_use = enabled; }
  // For JITs that do a system call themselves if its handler only changes these registers and comes
  // back: whether blocks go on after one.
  static constexpr u32 SYSTEM_CALL_GPRS = (1U << 9) | (1U << 10);
  void SetPassesSystemCalls(bool enabled) { m_passes_system_calls = enabled; }
  bool IsPassedSystemCall(UGeckoInstruction inst) const
  {
    return m_passes_system_calls && inst.OPCD == 17;
  }
  u32 Analyze(u32 address, CodeBlock* block, CodeBuffer* buffer, std::size_t block_size) const;
  // For code that runs often: the block is the way that the program usually goes from there, as far
  // as the history of its branches tells. That includes the functions it calls, if they're short
  // that way. (Only for use with a join threshold.)
  struct PathRules
  {
    const BranchHistory& history;
    // Where other such blocks start. This one ends there if it's long enough by then, so that not
    // every one of them has the same code.
    const std::unordered_set<u32>& other_starts;
    // Whether functions that get their return address back from the stack are expected to return to
    // where they were called from.
    bool trusts_returns;
    // Whether the block goes on after an mtmsr that only switches interrupts on or off.
    bool passes_interrupt_switches;
  };
  u32 AnalyzeUsualPath(u32 address, CodeBlock* block, CodeBuffer* buffer,
                       const PathRules& rules) const;
  // Whether this is the loop of the SDK's functions for a range of memory, and nothing else:
  //   dcbf 0, rB (or dcbst or dcbi); addi rB, rB, 32; bdnz
  static bool IsCacheLoop(std::span<const CodeOp> code);
  // For the rest of the block's compilation.
  PowerPC::TryReadInstResult ReadInstruction(u32 address) const { return m_reader.Read(address); }
  // Has to be called before ReadInstruction if the emulated CPU has run since the last analysis.
  void ForgetInstructions() const { m_reader.Clear(); }
  // See InstructionReader.
  void SetInBackground(bool is_in_background) { m_reader.SetInBackground(is_in_background); }
  bool HasCodeChanged() const { return m_reader.HasCodeChanged(); }

private:
  enum class ReorderType
  {
    Carry,
    CMP,
    CROR
  };

  bool CanEndBlock(UGeckoInstruction inst, const GekkoOPInfo* opinfo) const;
  bool CanSwapAdjacentOps(const CodeOp& a, const CodeOp& b) const;
  void ReorderInstructionsCore(u32 instructions, CodeOp* code, bool reverse,
                               ReorderType type) const;
  void ReorderInstructions(u32 instructions, CodeOp* code) const;
  void SetInstructionStats(CodeBlock* block, CodeOp* code, const GekkoOPInfo* opinfo) const;
  void SetRegisterUse(CodeBlock* block, CodeOp* code) const;
  void BeginBlock(u32 address, CodeBlock* block) const;
  void AddInstruction(CodeBlock* block, CodeOp* op, u32 address, UGeckoInstruction inst) const;
  void FinishBlock(CodeBlock* block, CodeOp* code, u32 instructions) const;
  bool IsBusyWaitLoop(CodeBlock* block, CodeOp* code, size_t instructions) const;
  // Whether these instructions, which lead from the start of a block back to it, are a busy wait
  // loop that starts at another one of them. (That's so if the block starts after a call within the
  // loop: what the call returned is still used, but the next round loads it again.) call_of: which
  // of the block's calls each instruction belongs to.
  std::optional<u32> FindStartOfBusyWait(CodeOp* code, std::span<const u8> call_of) const;
  bool IsShortFunction(u32 address) const;

  // The usual path from an address, before a block is made of it.
  struct UsualPath
  {
    enum class End
    {
      Loops,    // leads back to where it starts
      Returns,  // to the caller of the function
      Leaves,   // whatever a block can't follow, or it's too long
    };
    End end = End::Leaves;
    u32 instructions = 0;
    // About how often the program goes this way before it leaves it once.
    u32 in_a_row = std::numeric_limits<u32>::max();
  };
  UsualPath FindUsualPath(u32 start, u32 max_instructions, const PathRules& rules,
                          std::size_t max_depth) const;
  std::optional<u32> GetCallLength(u32 function, u32 caller, u32 max_instructions,
                                   const PathRules& rules, std::size_t max_depth) const;
  static u32 GetRoundsPerBlock(const UsualPath& path);

  // How long the usual path may be, and functions along it that are called from elsewhere, too.
  static constexpr u32 MAX_USUAL_PATH = 128;
  static constexpr u32 MAX_COPIED_FUNCTION = 32;

  static constexpr size_t MAX_LOOP_INSTRUCTIONS = 48;
  // The way from the start of a block back to it.
  struct LoopPath
  {
    // The instructions that lead back. None: the start isn't in a (short) loop.
    Common::SmallVector<u32, MAX_LOOP_INSTRUCTIONS> addresses;
    // The branches among them that have to be taken for that. At the others, the next instruction
    // leads back.
    Common::SmallVector<u32, MAX_LOOP_INSTRUCTIONS> followed;
  };
  // How many instructions there are up to the target of a branch that skips only a few which can
  // run conditionally (the jump to the end of an else part counts, too), and how many are in the
  // else part. Zero: it isn't such a branch.
  struct ShortSkip
  {
    u8 count = 0;
    u8 else_count = 0;

    // Whether the block goes on after it. If the branch hardly ever leads elsewhere, leaving out
    // more than a few instructions that never run is worth an exit.
    bool IsPartOfPath(bool is_sure, bool is_taken) const;
  };
  ShortSkip FindShortSkip(UGeckoInstruction inst, u32 address, u32 block_start) const;
  bool CanBeInLoop(u32 start) const;
  // The instruction at this address, as it was read.
  bool StartsOwnLoop(u32 address, const PowerPC::TryReadInstResult& first) const
  {
    return ((m_own_loops_filter >> GetFilterBit(first.hex)) & 1) != 0 && first.valid &&
           m_is_own_loop(address, first.hex);
  }
  LoopPath FindLoopPath(u32 start) const;

  // Options
  u32 m_options = 0;

  bool m_is_debugging_enabled = false;
  bool m_enable_branch_following = false;
  bool m_enable_float_exceptions = false;
  bool m_enable_div_by_zero_exceptions = false;
  u32 m_join_threshold = 0;
  CanRunConditionally m_can_run_conditionally = nullptr;
  bool m_finds_loops = true;
  IsOwnLoop m_is_own_loop;
  // A bit for each instruction that such a loop may start with. (Others can have the same bit.)
  u32 m_own_loops_filter = 0;
  static u32 GetFilterBit(u32 instruction) { return (instruction * 0x9E3779B1) >> 27; }
  bool m_finds_register_use = true;
  bool m_passes_system_calls = false;

  mutable InstructionReader m_reader;
};

void FindFunctions(const Core::CPUThreadGuard& guard, u32 startAddr, u32 endAddr,
                   PPCSymbolDB* func_db);
bool AnalyzeFunction(const Core::CPUThreadGuard& guard, u32 startAddr, Common::Symbol& func,
                     u32 max_size = 0);
bool ReanalyzeFunction(const Core::CPUThreadGuard& guard, u32 start_addr, Common::Symbol& func,
                       u32 max_size = 0);

}  // namespace PPCAnalyst
