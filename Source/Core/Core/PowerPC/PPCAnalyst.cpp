// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/PowerPC/PPCAnalyst.h"

#include <algorithm>
#include <array>
#include <limits>
#include <map>
#include <string>
#include <vector>

#include <fmt/format.h>

#include "Common/Assert.h"
#include "Common/CommonTypes.h"
#include "Common/Logging/Log.h"
#include "Common/SmallVector.h"
#include "Core/ConfigManager.h"
#include "Core/Core.h"
#include "Core/HLE/HLE.h"
#include "Core/PowerPC/BranchHistory.h"
#include "Core/PowerPC/JitCommon/JitBase.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PPCSymbolDB.h"
#include "Core/PowerPC/PPCTables.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/PowerPC/SignatureDB/SignatureDB.h"
#include "Core/System.h"

// Analyzes PowerPC code in memory to find functions
// After running, for each function we will know what functions it calls
// and what functions calls it. That is, we will have an incomplete call graph,
// but only missing indirect branches.

// The results of this analysis is displayed in the code browsing sections at the bottom left
// of the disassembly window (debugger).

// It is also useful for finding function boundaries so that we can find, fingerprint and detect
// library functions.
// We don't do this much currently. Only for the special case Super Monkey Ball.

namespace PPCAnalyst
{
// 0 does not perform block merging
constexpr u32 BRANCH_FOLLOWING_THRESHOLD = 2;
// With a join threshold: how long a function may be to be followed, how long a block may get by
// that, and how many instructions before a loop are worth a block.
constexpr u32 SHORT_FUNCTION_INSTRUCTIONS = 24;
constexpr u32 MAX_BLOCK_WITH_CALLS = 128;
constexpr u32 MIN_BLOCK_BEFORE_LOOP = 8;
// How many branches to other paths a block can have that end it where those join again.
constexpr size_t MAX_JOINS = 64;
// The most instructions in each part of a short skip.
constexpr u32 MAX_SKIPPED_INSTRUCTIONS = 5;
// The most instructions that hardly ever run in a short skip on the usual path.
constexpr u32 MAX_RARE_INSTRUCTIONS = 2;
// The most instructions in a block that follows the usual path. (The last short skip stays whole.)
constexpr size_t MAX_PATH_INSTRUCTIONS = 128 + 2 * MAX_SKIPPED_INSTRUCTIONS + 1;

constexpr u32 INVALID_BRANCH_TARGET = 0xFFFFFFFF;

static u32 EvaluateBranchTarget(UGeckoInstruction instr, u32 pc)
{
  switch (instr.OPCD)
  {
  case 16:  // bcx - Branch Conditional instructions
  {
    u32 target = SignExt16(instr.BD << 2);
    if (!instr.AA)
      target += pc;

    return target;
  }
  case 18:  // bx - Branch instructions
  {
    u32 target = SignExt26(instr.LI << 2);
    if (!instr.AA)
      target += pc;

    return target;
  }
  default:
    return INVALID_BRANCH_TARGET;
  }
}

// To find the size of each found function, scan
// forward until we hit blr or rfi. In the meantime, collect information
// about which functions this function calls.
// Also collect which internal branch goes the farthest.
// If any one goes farther than the blr or rfi, assume that there is more than
// one blr or rfi, and keep scanning.
bool AnalyzeFunction(const Core::CPUThreadGuard& guard, u32 startAddr, Common::Symbol& func,
                     u32 max_size)
{
  if (func.name.empty())
    func.Rename(fmt::format("zz_{:08x}_", startAddr));
  if (func.analyzed)
    return true;  // No error, just already did it.

  auto& mmu = guard.GetSystem().GetMMU();

  func.calls.clear();
  func.callers.clear();
  func.size = 0;
  func.flags = Common::FFLAG_LEAF;

  u32 farthestInternalBranchTarget = startAddr;
  int numInternalBranches = 0;
  for (u32 addr = startAddr; true; addr += 4)
  {
    func.size += 4;
    if (func.size >= JitBase::code_buffer_size * 4 ||
        !PowerPC::MMU::HostIsInstructionRAMAddress(guard, addr))
    {
      return false;
    }

    if (max_size && func.size > max_size)
    {
      func.address = startAddr;
      func.analyzed = true;
      func.size -= 4;
      func.hash = HashSignatureDB::ComputeCodeChecksum(guard, startAddr, addr - 4);
      if (numInternalBranches == 0)
        func.flags |= Common::FFLAG_STRAIGHT;
      return true;
    }
    const PowerPC::TryReadInstResult read_result = mmu.TryReadInstruction(addr);
    const UGeckoInstruction instr = read_result.hex;
    if (read_result.valid && PPCTables::IsValidInstruction(instr, addr))
    {
      // BLR or RFI
      // 4e800021 is blrl, not the end of a function
      if (instr.hex == 0x4e800020 || instr.hex == 0x4C000064)
      {
        // Not this one, continue..
        if (farthestInternalBranchTarget > addr)
          continue;

        // A final blr!
        // We're done! Looks like we have a neat valid function. Perfect.
        // Let's calc the checksum and get outta here
        func.address = startAddr;
        func.analyzed = true;
        func.hash = HashSignatureDB::ComputeCodeChecksum(guard, startAddr, addr);
        if (numInternalBranches == 0)
          func.flags |= Common::FFLAG_STRAIGHT;
        return true;
      }
      else if (instr.hex == 0x4e800021 || instr.hex == 0x4e800420 || instr.hex == 0x4e800421)
      {
        func.flags &= ~Common::FFLAG_LEAF;
        func.flags |= Common::FFLAG_EVIL;
      }
      else if (instr.hex == 0x4c000064)
      {
        func.flags &= ~Common::FFLAG_LEAF;
        func.flags |= Common::FFLAG_RFI;
      }
      else
      {
        u32 target = EvaluateBranchTarget(instr, addr);
        if (target == INVALID_BRANCH_TARGET)
          continue;

        const bool is_external = target < startAddr || (max_size && target >= startAddr + max_size);
        if (instr.LK || is_external)
        {
          // Found a function call
          func.calls.emplace_back(target, addr);
          func.flags &= ~Common::FFLAG_LEAF;
        }
        else if (instr.OPCD == 16)
        {
          // Found a conditional branch
          if (target > farthestInternalBranchTarget)
          {
            farthestInternalBranchTarget = target;
          }
          numInternalBranches++;
        }
      }
    }
    else
    {
      return false;
    }
  }
}

bool ReanalyzeFunction(const Core::CPUThreadGuard& guard, u32 start_addr, Common::Symbol& func,
                       u32 max_size)
{
  ASSERT_MSG(SYMBOLS, func.analyzed, "The function wasn't previously analyzed!");

  func.analyzed = false;
  return AnalyzeFunction(guard, start_addr, func, max_size);
}

// Second pass analysis, done after the first pass is done for all functions
// so we have more information to work with
static void AnalyzeFunction2(PPCSymbolDB* func_db, Common::Symbol* func)
{
  u32 flags = func->flags;

  bool nonleafcall = std::ranges::any_of(func->calls, [&](const auto& call) {
    const Common::Symbol* const called_func = func_db->GetSymbolFromAddr(call.function);
    return called_func && (called_func->flags & Common::FFLAG_LEAF) == 0;
  });

  if (nonleafcall && !(flags & Common::FFLAG_EVIL) && !(flags & Common::FFLAG_RFI))
    flags |= Common::FFLAG_ONLYCALLSNICELEAFS;

  func->flags = flags;
}

static bool IsFrsp(UGeckoInstruction inst)
{
  return inst.OPCD == 63 && inst.SUBOP10 == 12;
}

static bool IsLfs(UGeckoInstruction inst)
{
  return inst.OPCD == 48 || inst.OPCD == 49 ||
         (inst.OPCD == 31 && (inst.SUBOP10 == 535 || inst.SUBOP10 == 567));
}

static bool IsMfspr(UGeckoInstruction inst)
{
  return inst.OPCD == 31 && inst.SUBOP10 == 339;
}

static bool IsMtfs(UGeckoInstruction inst)
{
  return inst.OPCD == 63 &&
         (inst.SUBOP10 == 70 || inst.SUBOP10 == 38 || inst.SUBOP10 == 134 || inst.SUBOP10 == 711);
}

static bool IsMtspr(UGeckoInstruction inst)
{
  return inst.OPCD == 31 && inst.SUBOP10 == 467;
}

static bool IsStfd(UGeckoInstruction inst)
{
  return inst.OPCD == 54 || inst.OPCD == 55 ||
         (inst.OPCD == 31 && (inst.SUBOP10 == 727 || inst.SUBOP10 == 759));
}

static u32 GetSPRIndex(UGeckoInstruction inst)
{
  DEBUG_ASSERT(IsMfspr(inst) || IsMtspr(inst));
  return (inst.SPRU << 5) | (inst.SPRL & 0x1F);
}

bool PPCAnalyzer::CanEndBlock(UGeckoInstruction inst, const GekkoOPInfo* opinfo) const
{
  return (opinfo->flags & FL_ENDBLOCK) && !IsPassedSystemCall(inst) &&
         (!IsMtspr(inst) || GetSPRIndex(inst) == SPR_MMCR0 || GetSPRIndex(inst) == SPR_MMCR1);
}

bool PPCAnalyzer::CanSwapAdjacentOps(const CodeOp& a, const CodeOp& b) const
{
  const GekkoOPInfo* a_info = a.opinfo;
  const GekkoOPInfo* b_info = b.opinfo;
  u64 a_flags = a_info->flags;
  u64 b_flags = b_info->flags;

  // can't reorder around breakpoints
  if (m_is_debugging_enabled)
  {
    auto& breakpoints = Core::System::GetInstance().GetPowerPC().GetBreakPoints();
    if (breakpoints.IsAddressBreakPoint(a.address) || breakpoints.IsAddressBreakPoint(b.address))
      return false;
  }
  // Any instruction which can raise an interrupt is *not* a possible swap candidate:
  // see [1] for an example of a crash caused by this error.
  //
  // [1] https://bugs.dolphin-emu.org/issues/5864#note-7
  if (a.canCauseException || b.canCauseException)
    return false;
  if (a.canEndBlock || b.canEndBlock)
    return false;
  if (a_flags & (FL_TIMER | FL_NO_REORDER | FL_SET_OE))
    return false;
  if (b_flags & (FL_TIMER | FL_NO_REORDER | FL_SET_OE))
    return false;
  if ((a_flags & (FL_SET_CA | FL_READ_CA)) && (b_flags & (FL_SET_CA | FL_READ_CA)))
    return false;

  // For now, only integer ops are acceptable.
  if (b_info->type != OpType::Integer)
    return false;

  // Check that we have no register collisions.
  // That is, check that none of b's outputs matches any of a's inputs,
  // and that none of a's outputs matches any of b's inputs.

  // register collision: b outputs to one of a's inputs
  if (b.regsOut & a.regsIn)
    return false;
  if (b.crOut & a.crIn)
    return false;
  // register collision: a outputs to one of b's inputs
  if (a.regsOut & b.regsIn)
    return false;
  if (a.crOut & b.crIn)
    return false;
  // register collision: b outputs to one of a's outputs (overwriting it)
  if (b.regsOut & a.regsOut)
    return false;
  if (b.crOut & a.crOut)
    return false;

  return true;
}

// Most functions that are relevant to analyze should be
// called by another function. Therefore, let's scan the
// entire space for bl operations and find what functions
// get called.
static void FindFunctionsFromBranches(const Core::CPUThreadGuard& guard, u32 startAddr, u32 endAddr,
                                      Common::SymbolDB* func_db)
{
  auto& mmu = guard.GetSystem().GetMMU();
  for (u32 addr = startAddr; addr < endAddr; addr += 4)
  {
    const PowerPC::TryReadInstResult read_result = mmu.TryReadInstruction(addr);
    const UGeckoInstruction instr = read_result.hex;

    if (read_result.valid && PPCTables::IsValidInstruction(instr, addr))
    {
      switch (instr.OPCD)
      {
      case 18:  // branch instruction
      {
        if (instr.LK)  // bl
        {
          u32 target = SignExt26(instr.LI << 2);
          if (!instr.AA)
            target += addr;
          if (PowerPC::MMU::HostIsRAMAddress(guard, target))
          {
            func_db->AddFunction(guard, target);
          }
        }
      }
      break;
      default:
        break;
      }
    }
  }
}

static void FindFunctionsFromHandlers(const Core::CPUThreadGuard& guard, PPCSymbolDB* func_db)
{
  static const std::map<u32, const char* const> handlers = {
      {0x80000100, "system_reset_exception_handler"},
      {0x80000200, "machine_check_exception_handler"},
      {0x80000300, "dsi_exception_handler"},
      {0x80000400, "isi_exception_handler"},
      {0x80000500, "external_interrupt_exception_handler"},
      {0x80000600, "alignment_exception_handler"},
      {0x80000700, "program_exception_handler"},
      {0x80000800, "floating_point_unavailable_exception_handler"},
      {0x80000900, "decrementer_exception_handler"},
      {0x80000C00, "system_call_exception_handler"},
      {0x80000D00, "trace_exception_handler"},
      {0x80000E00, "floating_point_assist_exception_handler"},
      {0x80000F00, "performance_monitor_interrupt_handler"},
      {0x80001300, "instruction_address_breakpoint_exception_handler"},
      {0x80001400, "system_management_interrupt_handler"},
      {0x80001700, "thermal_management_interrupt_exception_handler"}};

  auto& mmu = guard.GetSystem().GetMMU();
  for (const auto& entry : handlers)
  {
    const PowerPC::TryReadInstResult read_result = mmu.TryReadInstruction(entry.first);
    if (read_result.valid && PPCTables::IsValidInstruction(read_result.hex, entry.first))
    {
      // Check if this function is already mapped
      const Common::Symbol* f = func_db->AddFunction(guard, entry.first);
      if (!f)
        continue;
      func_db->RenameSymbol(*f, entry.second);
    }
  }
}

static void FindFunctionsAfterReturnInstruction(const Core::CPUThreadGuard& guard,
                                                PPCSymbolDB* func_db)
{
  std::vector<u32> funcAddrs;

  func_db->ForEachSymbol(
      [&](const Common::Symbol& symbol) { funcAddrs.push_back(symbol.address + symbol.size); });

  auto& mmu = guard.GetSystem().GetMMU();
  for (u32& location : funcAddrs)
  {
    while (true)
    {
      // Skip zeroes (e.g. Donkey Kong Country Returns) and nop (e.g. libogc)
      // that sometimes pad function to 16 byte boundary.
      PowerPC::TryReadInstResult read_result = mmu.TryReadInstruction(location);
      while (read_result.valid && (location & 0xf) != 0)
      {
        if (read_result.hex != 0 && read_result.hex != 0x60000000)
          break;
        location += 4;
        read_result = mmu.TryReadInstruction(location);
      }
      if (read_result.valid && PPCTables::IsValidInstruction(read_result.hex, location))
      {
        // check if this function is already mapped
        const Common::Symbol* f = func_db->AddFunction(guard, location);
        if (!f)
          break;
        else
          location += f->size;
      }
      else
        break;
    }
  }
}

void FindFunctions(const Core::CPUThreadGuard& guard, u32 startAddr, u32 endAddr,
                   PPCSymbolDB* func_db)
{
  // Step 1: Find all functions
  FindFunctionsFromBranches(guard, startAddr, endAddr, func_db);
  FindFunctionsFromHandlers(guard, func_db);
  FindFunctionsAfterReturnInstruction(guard, func_db);

  // Step 2:
  func_db->FillInCallers();
  func_db->Index();

  int numLeafs = 0, numNice = 0, numUnNice = 0;
  int numTimer = 0, numRFI = 0, numStraightLeaf = 0;
  int leafSize = 0, niceSize = 0, unniceSize = 0;
  func_db->ForEachSymbolWithMutation([&](Common::Symbol& f) {
    if (f.address == 4)
    {
      WARN_LOG_FMT(SYMBOLS, "Weird function");
    }
    else
    {
      AnalyzeFunction2(func_db, &f);
      if (f.name.substr(0, 3) == "zzz")
      {
        if (f.flags & Common::FFLAG_LEAF)
          f.Rename(f.name + "_leaf");
        if (f.flags & Common::FFLAG_STRAIGHT)
          f.Rename(f.name + "_straight");
      }
      if (f.flags & Common::FFLAG_LEAF)
      {
        numLeafs++;
        leafSize += f.size;
      }
      else if (f.flags & Common::FFLAG_ONLYCALLSNICELEAFS)
      {
        numNice++;
        niceSize += f.size;
      }
      else
      {
        numUnNice++;
        unniceSize += f.size;
      }

      if (f.flags & Common::FFLAG_TIMERINSTRUCTIONS)
        numTimer++;
      if (f.flags & Common::FFLAG_RFI)
        numRFI++;
      if ((f.flags & Common::FFLAG_STRAIGHT) && (f.flags & Common::FFLAG_LEAF))
        numStraightLeaf++;
    }
  });
  if (numLeafs == 0)
    leafSize = 0;
  else
    leafSize /= numLeafs;

  if (numNice == 0)
    niceSize = 0;
  else
    niceSize /= numNice;

  if (numUnNice == 0)
    unniceSize = 0;
  else
    unniceSize /= numUnNice;

  INFO_LOG_FMT(SYMBOLS,
               "Functions analyzed. {} leafs, {} nice, {} unnice."
               "{} timer, {} rfi. {} are branchless leafs.",
               numLeafs, numNice, numUnNice, numTimer, numRFI, numStraightLeaf);
  INFO_LOG_FMT(SYMBOLS, "Average size: {} (leaf), {} (nice), {}(unnice)", leafSize, niceSize,
               unniceSize);
}

static bool isCarryOp(const CodeOp& a)
{
  return (a.opinfo->flags & FL_SET_CA) && !(a.opinfo->flags & FL_SET_OE) &&
         a.opinfo->type == OpType::Integer;
}

static bool isCror(const CodeOp& a)
{
  return a.inst.OPCD == 19 && a.inst.SUBOP10 == 449;
}

void PPCAnalyzer::ReorderInstructionsCore(u32 instructions, CodeOp* code, bool reverse,
                                          ReorderType type) const
{
  // Instruction Reordering Pass
  // Carry pass: bubble carry-using instructions as close to each other as possible, so we can avoid
  // storing the carry flag.
  // Compare pass: bubble compare instructions next to branches, so they can be merged.

  const int start = reverse ? instructions - 1 : 0;
  const int end = reverse ? 0 : instructions - 1;
  const int increment = reverse ? -1 : 1;

  int i = start;
  int next = start;
  bool go_backwards = false;

  while (true)
  {
    if (go_backwards)
    {
      i -= increment;
      go_backwards = false;
    }
    else
    {
      i = next;
      next += increment;
    }

    if (i == end)
      break;

    CodeOp& a = code[i];
    CodeOp& b = code[i + increment];

    // Reorder integer compares, rlwinm., and carry-affecting ops
    // (if we add more merged branch instructions, add them here!)
    if ((type == ReorderType::CROR && isCror(a)) || (type == ReorderType::Carry && isCarryOp(a)) ||
        (type == ReorderType::CMP && a.crOut))
    {
      // once we're next to a carry instruction, don't move away!
      if (type == ReorderType::Carry && i != start)
      {
        // if we read the CA flag, and the previous instruction sets it, don't move away.
        if (!reverse && (a.opinfo->flags & FL_READ_CA) &&
            (code[i - increment].opinfo->flags & FL_SET_CA))
        {
          continue;
        }

        // if we set the CA flag, and the next instruction reads it, don't move away.
        if (reverse && (a.opinfo->flags & FL_SET_CA) &&
            (code[i - increment].opinfo->flags & FL_READ_CA))
        {
          continue;
        }
      }

      if (CanSwapAdjacentOps(a, b))
      {
        // Alright, let's bubble it!
        std::swap(a, b);

        if (i != start)
        {
          // Bubbling an instruction sometimes reveals another opportunity to bubble an instruction,
          // so go one step backwards and check if we have such an opportunity.
          go_backwards = true;
        }
      }
    }
  }
}

void PPCAnalyzer::ReorderInstructions(u32 instructions, CodeOp* code) const
{
  // For carry, bubble instructions *towards* each other; one direction often isn't enough
  // to get pairs like addc/adde next to each other.
  if (HasOption(OPTION_CARRY_MERGE))
  {
    ReorderInstructionsCore(instructions, code, false, ReorderType::Carry);
    ReorderInstructionsCore(instructions, code, true, ReorderType::Carry);
  }

  // Reorder instructions which write to CR (typically compare instructions) towards branches.
  if (HasOption(OPTION_BRANCH_MERGE))
    ReorderInstructionsCore(instructions, code, false, ReorderType::CMP);

  // Reorder cror instructions upwards (e.g. towards an fcmp). Technically we should be more
  // picky about this, but cror seems to almost solely be used for this purpose in real code.
  // Additionally, the other boolean ops seem to almost never be used.
  if (HasOption(OPTION_CROR_MERGE))
    ReorderInstructionsCore(instructions, code, true, ReorderType::CROR);
}

// The GPRs that an instruction reads and writes.
static void SetGPRUse(CodeOp* code)
{
  const UGeckoInstruction inst = code->inst;
  const auto flags = code->opinfo->flags;
  u32 in = 0;
  u32 out = 0;
  if ((flags & FL_OUT_A) != 0)
    out |= 1U << inst.RA;
  if ((flags & FL_OUT_D) != 0)
    out |= 1U << inst.RD;
  if ((flags & FL_IN_A) != 0 || ((flags & FL_IN_A0) != 0 && inst.RA != 0))
    in |= 1U << inst.RA;
  if ((flags & FL_IN_B) != 0)
    in |= 1U << inst.RB;
  if ((flags & FL_IN_C) != 0)
    in |= 1U << inst.RC;
  if ((flags & FL_IN_S) != 0)
    in |= 1U << inst.RS;
  if (inst.OPCD == 46)  // lmw
    out |= ~0U << inst.RD;
  else if (inst.OPCD == 47)  // stmw
    in |= ~0U << inst.RS;
  code->regsIn = BitSet32(in);
  code->regsOut = BitSet32(out);
}

void PPCAnalyzer::SetInstructionStats(CodeBlock* block, CodeOp* code,
                                      const GekkoOPInfo* opinfo) const
{
  code->canEndBlock = CanEndBlock(code->inst, opinfo);
  // For branches with immediate addresses, the destination.
  const bool is_direct_branch = code->inst.OPCD == 16 || code->inst.OPCD == 18;  // bcx, bx
  code->branchTo = is_direct_branch ? EvaluateBranchTarget(code->inst, code->address) : UINT32_MAX;
  if (m_finds_register_use)
    SetRegisterUse(block, code);
}

void PPCAnalyzer::SetRegisterUse(CodeBlock* block, CodeOp* code) const
{
  const GekkoOPInfo* const opinfo = code->opinfo;
  bool first_fpu_instruction = false;
  if (opinfo->flags & FL_USE_FPU)
  {
    first_fpu_instruction = !block->m_fpa->any;
    block->m_fpa->any = true;
  }

  code->crIn = BitSet8(0);
  if (opinfo->flags & FL_READ_ALL_CR)
  {
    code->crIn = BitSet8::AllTrue();
  }
  else if (opinfo->flags & FL_READ_CRn)
  {
    code->crIn[code->inst.CRFS] = true;
  }
  else if (opinfo->flags & FL_READ_CR_BI)
  {
    code->crIn[code->inst.BI >> 2] = true;
  }
  else if (opinfo->type == OpType::CR)
  {
    code->crIn[code->inst.CRBA >> 2] = true;
    code->crIn[code->inst.CRBB >> 2] = true;

    // CR instructions only write to one bit of the destination CR,
    // so treat the other three bits of the destination as inputs
    code->crIn[code->inst.CRBD >> 2] = true;
  }

  code->crOut = BitSet8(0);
  if (opinfo->flags & FL_SET_ALL_CR)
    code->crOut = BitSet8::AllTrue();
  else if (opinfo->flags & FL_SET_CRn)
    code->crOut[code->inst.CRFD] = true;
  else if ((opinfo->flags & FL_SET_CR0) || ((opinfo->flags & FL_RC_BIT) && code->inst.Rc))
    code->crOut[0] = true;
  else if ((opinfo->flags & FL_SET_CR1) || ((opinfo->flags & FL_RC_BIT_F) && code->inst.Rc))
    code->crOut[1] = true;
  else if (opinfo->type == OpType::CR)
    code->crOut[code->inst.CRBD >> 2] = true;

  code->wantsFPRF = (opinfo->flags & FL_READ_FPRF) != 0;
  code->outputFPRF = (opinfo->flags & FL_SET_FPRF) != 0;

  code->canCauseException = first_fpu_instruction ||
                            (opinfo->flags & (FL_LOADSTORE | FL_PROGRAMEXCEPTION)) != 0 ||
                            (m_enable_float_exceptions && (opinfo->flags & FL_FLOAT_EXCEPTION)) ||
                            (m_enable_div_by_zero_exceptions && (opinfo->flags & FL_FLOAT_DIV));

  code->wantsCA = (opinfo->flags & FL_READ_CA) != 0;
  code->outputCA = (opinfo->flags & FL_SET_CA) != 0;

  // We're going to try to avoid storing carry in XER if we can avoid it -- keep it in the x86 carry
  // flag!
  // If the instruction reads CA but doesn't write it, we still need to store CA in XER; we can't
  // leave it in flags.
  if (HasOption(OPTION_CARRY_MERGE))
    code->wantsCAInFlags = code->wantsCA && code->outputCA && opinfo->type == OpType::Integer;
  else
    code->wantsCAInFlags = false;

  // mfspr/mtspr can affect/use XER, so be super careful here
  // we need to note specifically that mfspr needs CA in XER, not in the x86 carry flag
  if (IsMfspr(code->inst))
    code->wantsCA = GetSPRIndex(code->inst) == SPR_XER;
  if (IsMtspr(code->inst))
    code->outputCA = GetSPRIndex(code->inst) == SPR_XER;

  SetGPRUse(code);

  code->fregOut = -1;
  if (opinfo->flags & FL_OUT_FLOAT_D)
    code->fregOut = code->inst.FD;

  code->fregsIn = BitSet32(0);
  if (opinfo->flags & FL_IN_FLOAT_A)
    code->fregsIn[code->inst.FA] = true;
  if (opinfo->flags & FL_IN_FLOAT_B)
    code->fregsIn[code->inst.FB] = true;
  if (opinfo->flags & FL_IN_FLOAT_C)
    code->fregsIn[code->inst.FC] = true;
  if (opinfo->flags & FL_IN_FLOAT_D)
    code->fregsIn[code->inst.FD] = true;
  if (opinfo->flags & FL_IN_FLOAT_S)
    code->fregsIn[code->inst.FS] = true;
}

static bool DoesBranchUseCtr(CodeOp* code)
{
  if (code->inst.OPCD == 16 ||                                // bcx
      (code->inst.OPCD == 19 && code->inst.SUBOP10 == 16) ||  // bclrx
      (code->inst.OPCD == 19 && code->inst.SUBOP10 == 528)    // bcctrx
  )
    return !(code->inst.BO & BO_DONT_DECREMENT_FLAG);
  else
    return false;
}

namespace
{
// Very basic algorithm to detect busy wait loops:
//   * It loops to itself and does not contain any other branches.
//   * It does not write to memory.
//   * It only reads from registers it wrote to earlier in the loop, or it
//     does not write to these registers.
//
// Would benefit a lot from basic inlining support - a lot of the most
// used busy loops are DSP register interactions, which are bl/cmp/bne
// (with the bl target a pure function that follows the above rules). We
// don't detect these at the moment. (AnalyzeUsualPath does, as such a function is in its blocks.)
class BusyWaitRules
{
public:
  // Whether a busy wait loop may go on with this instruction.
  bool Allow(CodeOp* op)
  {
    const bool is_conditional = m_conditional != 0;
    if (is_conditional)
      --m_conditional;

    if (op->opinfo->type == OpType::Branch)
    {
      if (op->branchAction == BranchAction::Skip || op->branchAction == BranchAction::SkipElse)
        m_conditional = op->skipCount;
      return !DoesBranchUseCtr(op);
    }
    // A `nop` is actually a `ori r0, r0, 0`, which would violate the rules (unless `r0` was written
    // earlier).
    if (op->inst.hex == 0x60000000)
      return true;
    // In the future, some subsets of other instruction types might get
    // supported. Right now, only try loops that have this very
    // restricted instruction set.
    if (op->opinfo->type != OpType::Integer && op->opinfo->type != OpType::Load)
      return false;

    for (int reg : op->regsIn)
    {
      if (reg != -1 && !m_written_regs[reg])
        m_write_disallowed_regs[reg] = true;
    }
    for (int reg : op->regsOut)
    {
      if (reg == -1)
        continue;
      if (m_write_disallowed_regs[reg])
        return false;
      // If the instruction may be skipped, the register can still have its old value.
      if (!is_conditional)
        m_written_regs[reg] = true;
    }
    return true;
  }

private:
  std::bitset<32> m_write_disallowed_regs;
  std::bitset<32> m_written_regs;
  // How many of the next instructions may be skipped.
  u32 m_conditional = 0;
};
}  // namespace

bool PPCAnalyzer::IsBusyWaitLoop(CodeBlock* block, CodeOp* code, size_t instructions) const
{
  if (code[instructions].branchTo != block->m_address)
    return false;
  BusyWaitRules rules;
  for (size_t i = 0; i <= instructions; ++i)
  {
    if (!m_finds_register_use)
      SetGPRUse(&code[i]);
    if (!rules.Allow(&code[i]))
      return false;
  }
  return code[instructions].opinfo->type == OpType::Branch;
}

std::optional<u32> PPCAnalyzer::FindStartOfBusyWait(CodeOp* code, std::span<const u8> call_of) const
{
  const u32 instructions = static_cast<u32>(call_of.size());
  if (!m_finds_register_use)
  {
    for (CodeOp& op : std::span(code, instructions))
      SetGPRUse(&op);
  }
  for (u32 start = 1; start < instructions; ++start)
  {
    if (call_of[start] != 0 || code[start].address == code[start - 1].address + 4)
      continue;
    BusyWaitRules rules;
    u32 i = 0;
    while (i < instructions && rules.Allow(&code[(start + i) % instructions]))
      ++i;
    if (i == instructions)
      return start;
  }
  return std::nullopt;
}

void InstructionReader::Clear()
{
  for (Line& line : m_lines)
    line.address = NO_LINE;
  m_read_lines.clear();
}

void InstructionReader::Fill(Line* line, u32 address)
{
  PowerPC::MMU& mmu = Core::System::GetInstance().GetMMU();
  line->address = address & ~(LINE_SIZE - 1);
  if (!m_is_in_background)
  {
    line->first = mmu.TryReadInstructionLine(address, line->instructions);
    return;
  }
  line->first = mmu.TryReadInstructionLineWithBats(address, line->instructions);
  m_read_lines.push_back(*line);
}

bool InstructionReader::HasCodeChanged() const
{
  PowerPC::MMU& mmu = Core::System::GetInstance().GetMMU();
  return std::ranges::any_of(m_read_lines, [&mmu](const Line& line) {
    std::array<u32, LINE_SIZE / sizeof(u32)> instructions;
    const auto first = mmu.TryReadInstructionLine(line.address, instructions);
    return first.valid != line.first.valid ||
           (first.valid && (first.physical_address != line.first.physical_address ||
                            instructions != line.instructions));
  });
}

static bool CanCauseGatherPipeInterruptCheck(const CodeOp& op)
{
  // eieio
  if (op.inst.OPCD == 31 && op.inst.SUBOP10 == 854)
    return true;

  return op.opinfo->type == OpType::Store || op.opinfo->type == OpType::StoreFP ||
         op.opinfo->type == OpType::StorePS;
}

bool PPCAnalyzer::ShortSkip::IsPartOfPath(bool is_sure, bool is_taken) const
{
  const u32 left_out = is_taken ? count : else_count;
  return count != 0 && !(is_sure && left_out > MAX_RARE_INSTRUCTIONS);
}

PPCAnalyzer::ShortSkip PPCAnalyzer::FindShortSkip(UGeckoInstruction inst, u32 address,
                                                  u32 block_start) const
{
  if (!m_can_run_conditionally || inst.OPCD != 16 || inst.LK ||
      (inst.BO & BO_DONT_DECREMENT_FLAG) == 0 || (inst.BO & BO_DONT_CHECK_CONDITION) != 0)
  {
    return {};
  }

  // Goes on from the place as long as the instructions can run conditionally.
  UGeckoInstruction last;
  const auto find_end = [&](u32 place, u32 end) {
    for (; place != end; place += 4)
    {
      const auto result = m_reader.Read(place);
      last = result.hex;
      if (!result.valid || !m_can_run_conditionally(last) || place == block_start ||
          HLE::GetHookByAddress(place) != 0)
      {
        break;
      }
    }
    return place;
  };

  const u32 start = address + 4;
  const u32 target = EvaluateBranchTarget(inst, address);
  if (target <= start || target > start + (MAX_SKIPPED_INSTRUCTIONS + 1) * 4)
    return {};
  const u8 count = static_cast<u8>((target - start) / 4);
  const u32 end = find_end(start, target);
  if (end == target)
    return count <= MAX_SKIPPED_INSTRUCTIONS ? ShortSkip{count, 0} : ShortSkip{};

  // The jump over the else part has to be the last one.
  if (end != target - 4 || end == block_start || last.OPCD != 18 || last.LK || last.AA ||
      HLE::GetHookByAddress(end) != 0)
  {
    return {};
  }
  const u32 else_end = end + SignExt26(last.LI << 2);
  if (else_end <= target || else_end > target + MAX_SKIPPED_INSTRUCTIONS * 4 ||
      find_end(target, else_end) != else_end)
  {
    return {};
  }
  return {count, static_cast<u8>((else_end - target) / 4)};
}

// Most blocks aren't in short loops. This finds out quickly: somewhere, a loop has to jump back
// over its start, or to it. That can't be after the end of the function.
bool PPCAnalyzer::CanBeInLoop(u32 start) const
{
  constexpr u32 MAX_SIZE = MAX_LOOP_INSTRUCTIONS * sizeof(UGeckoInstruction);
  constexpr u32 LINE_SIZE = InstructionReader::LINE_SIZE;
  constexpr u32 BLR = 0x4E800020;
  constexpr u32 BCTR = 0x4E800420;
  u32 last_target = start;  // of the branches so far
  for (u32 offset = 0; offset < MAX_SIZE;)
  {
    const InstructionReader::Line& line = m_reader.ReadLine(start + offset);
    if (!line.first.valid)
      break;
    const u32 line_end = std::min(line.address + LINE_SIZE - start, MAX_SIZE);
    for (; offset != line_end; offset += sizeof(UGeckoInstruction))
    {
      const u32 address = start + offset;
      const UGeckoInstruction inst =
          line.instructions[address % LINE_SIZE / sizeof(UGeckoInstruction)];
      // Opcodes 16 and 18 (bc and b) differ in one bit. No LK.
      const bool is_branch = (inst.hex & 0xF4000001) == 0x40000000;
      if (is_branch)
      {
        const u32 target = EvaluateBranchTarget(inst, address);
        if (target <= start && start - target < MAX_SIZE)
          return true;
        last_target = std::max(last_target, target);
      }
      if ((is_branch ? inst.OPCD == 18 : inst.hex == BLR || inst.hex == BCTR) &&
          last_target <= address)
      {
        return false;
      }
    }
  }
  return false;
}

// Looks at the code that a block can get to, both sides of the branches included.
PPCAnalyzer::LoopPath PPCAnalyzer::FindLoopPath(u32 start) const
{
  if (!m_finds_loops || !CanBeInLoop(start))
    return {};

  // Where an instruction goes on: the index of another one, or
  constexpr u8 LEAVES = 0xFF;
  constexpr u8 LOOPS = 0xFE;
  static_assert(MAX_LOOP_INSTRUCTIONS < LOOPS);
  struct Place
  {
    u32 address;
    u8 next;
    u8 target;  // of a branch
    bool loops;
  };
  std::array<Place, MAX_LOOP_INSTRUCTIONS> places;
  size_t count = 1;
  places[0] = {start, LEAVES, LEAVES, false};

  const auto find = [&](u32 address) {
    if (address == start)
      return LOOPS;
    for (size_t i = 1; i < count; ++i)
    {
      if (places[i].address == address)
        return static_cast<u8>(i);
    }
    if (count == places.size())
      return LEAVES;
    places[count] = {address, LEAVES, LEAVES, false};
    return static_cast<u8>(count++);
  };

  // The shortest ways come first.
  bool any_loop = false;
  for (size_t i = 0; i < count; ++i)
  {
    const u32 address = places[i].address;
    const auto result = m_reader.Read(address);
    if (!result.valid)
      continue;
    const UGeckoInstruction inst = result.hex;
    if (inst.OPCD == 18)
    {
      const u32 target = SignExt26(inst.LI << 2) + (inst.AA ? 0 : address);
      if (!inst.LK)
        places[i].target = find(target);
      else if (IsShortFunction(target))
        places[i].next = find(address + 4);
    }
    else if (inst.OPCD == 16)
    {
      const bool conditional =
          (inst.BO & BO_DONT_DECREMENT_FLAG) == 0 || (inst.BO & BO_DONT_CHECK_CONDITION) == 0;
      if (conditional)
        places[i].next = find(address + 4);
      if (!inst.LK)
        places[i].target = find(SignExt16(inst.BD << 2) + (inst.AA ? 0 : address));
    }
    else if (!CanEndBlock(inst, PPCTables::GetOpInfo(inst, address)) ||
             (inst.OPCD == 19 && inst.SUBOP10 == 16 &&
              ((inst.BO & BO_DONT_DECREMENT_FLAG) == 0 ||
               (inst.BO & BO_DONT_CHECK_CONDITION) == 0)))
    {
      places[i].next = find(address + 4);
    }
    any_loop |= places[i].next == LOOPS || places[i].target == LOOPS;
  }

  LoopPath path;
  if (!any_loop)
    return path;

  const auto loops = [&](u8 place) {
    return place == LOOPS || (place != LEAVES && places[place].loops);
  };
  for (bool changed = true; changed;)
  {
    changed = false;
    for (size_t i = count; i-- > 0;)
    {
      if (!places[i].loops && (loops(places[i].next) || loops(places[i].target)))
        places[i].loops = changed = true;
    }
  }
  if (!places[0].loops)
    return path;
  for (size_t i = 0; i < count; ++i)
  {
    const Place& place = places[i];
    if (!place.loops)
      continue;
    path.addresses.push_back(place.address);
    if (!loops(place.next) && place.target != LOOPS)
      path.followed.push_back(place.address);
  }
  return path;
}

// Whether the function just runs through and returns after a few instructions.
bool PPCAnalyzer::IsShortFunction(u32 address) const
{
  for (u32 i = 0; i < SHORT_FUNCTION_INSTRUCTIONS; ++i, address += 4)
  {
    const auto result = m_reader.Read(address);
    if (!result.valid)
      return false;
    const UGeckoInstruction inst = result.hex;
    if (inst.hex == 0x4E800020)  // blr
      return true;
    // Another branch, something else that ends blocks, or a new return address.
    if ((PPCTables::GetOpInfo(inst, address)->flags & FL_ENDBLOCK) != 0 &&
        !IsPassedSystemCall(inst) && (!IsMtspr(inst) || GetSPRIndex(inst) == SPR_LR))
    {
      return false;
    }
  }
  return false;
}

void PPCAnalyzer::BeginBlock(u32 address, CodeBlock* block) const
{
  // Clear block stats
  *block->m_stats = {};

  // Clear register stats
  block->m_gpa->any = true;
  block->m_fpa->any = false;

  // Set the blocks start address
  block->m_address = address;

  // Reset our block state
  block->m_broken = false;
  block->m_memory_exception = false;
  block->m_leads_to_busy_wait = false;
  block->m_num_instructions = 0;
  block->m_gqr_used = BitSet8(0);
  block->m_physical_addresses.clear();
  m_reader.Clear();
}

void PPCAnalyzer::AddInstruction(CodeBlock* block, CodeOp* op, u32 address,
                                 UGeckoInstruction inst) const
{
  *op = {};
  op->opinfo = PPCTables::GetOpInfo(inst, address);
  op->address = address;
  op->inst = inst;
  block->m_stats->numCycles += op->opinfo->num_cycles;
  SetInstructionStats(block, op, op->opinfo);
}

// Everything about the block's instructions that depends on those before and after them.
void PPCAnalyzer::FinishBlock(CodeBlock* block, CodeOp* code, u32 instructions) const
{
  block->m_num_instructions = instructions;
  if (!m_finds_register_use)
    return;

  if (block->m_num_instructions > 1)
    ReorderInstructions(block->m_num_instructions, code);

  auto& power_pc = Core::System::GetInstance().GetPowerPC();
  auto& ppc_symbol_db = power_pc.GetSymbolDB();
  // Scan for flag dependencies; assume the next block (or any branch that can leave the block)
  // wants flags, to be safe.
  bool wantsFPRF = true;
  bool wantsCA = true;
  BitSet8 crWillBeRead, crWillBeWritten, crDiscardable;
  BitSet32 gprWillBeRead, gprWillBeWritten, fprWillBeRead, fprWillBeWritten, gprDiscardable,
      fprDiscardable, fprInXmm;
  for (int i = block->m_num_instructions - 1; i >= 0; i--)
  {
    CodeOp& op = code[i];

    if (CanCauseGatherPipeInterruptCheck(op))
    {
      // If we're doing a gather pipe interrupt check after this instruction, we need to
      // be able to flush all registers, so we can't have any discarded registers.
      gprDiscardable = BitSet32{};
      fprDiscardable = BitSet32{};
      crDiscardable = BitSet8{};
    }

    const auto ppc_mode = power_pc.GetMode();
    const bool hle = !!HLE::TryReplaceFunction(ppc_symbol_db, op.address, ppc_mode);
    const bool breakpoint = power_pc.GetBreakPoints().IsAddressBreakPoint(op.address);
    const bool may_exit_block = hle || breakpoint || op.canEndBlock || op.canCauseException;

    const bool opWantsFPRF = op.wantsFPRF;
    const bool opWantsCA = op.wantsCA;
    op.wantsFPRF = wantsFPRF || may_exit_block;
    op.wantsCA = wantsCA || may_exit_block;
    wantsFPRF |= opWantsFPRF || may_exit_block;
    wantsCA |= opWantsCA || may_exit_block;
    wantsFPRF &= !op.outputFPRF || opWantsFPRF;
    wantsCA &= !op.outputCA || opWantsCA;
    op.gprWillBeRead = gprWillBeRead;
    op.gprWillBeWritten = gprWillBeWritten;
    op.fprWillBeRead = fprWillBeRead;
    op.fprWillBeWritten = fprWillBeWritten;
    op.crWillBeRead = crWillBeRead;
    op.crWillBeWritten = crWillBeWritten;
    op.gprDiscardable = gprDiscardable;
    op.fprDiscardable = fprDiscardable;
    op.crDiscardable = crDiscardable;
    op.fprInXmm = fprInXmm;
    gprWillBeRead &= ~op.regsOut;
    gprWillBeRead |= op.regsIn;
    gprWillBeWritten |= op.regsOut;
    fprWillBeRead &= ~op.GetFregsOut();
    fprWillBeRead |= op.fregsIn;
    fprWillBeWritten |= op.GetFregsOut();
    crWillBeRead &= ~op.crOut;
    crWillBeRead |= op.crIn;
    crWillBeWritten |= op.crOut;

    if (!IsStfd(op.inst))
      fprInXmm |= op.fregsIn;

    if (hle || breakpoint)
    {
      gprWillBeRead = BitSet32{};
      gprWillBeWritten = BitSet32{};
      fprWillBeRead = BitSet32{};
      fprWillBeWritten = BitSet32{};
      fprInXmm = BitSet32{};
      crWillBeRead = BitSet8{};
      crWillBeWritten = BitSet8{};
      gprDiscardable = BitSet32{};
      fprDiscardable = BitSet32{};
      crDiscardable = BitSet8{};
    }
    else if (op.canEndBlock || op.canCauseException)
    {
      gprDiscardable = BitSet32{};
      fprDiscardable = BitSet32{};
      crDiscardable = BitSet8{};
    }
    else
    {
      gprDiscardable |= op.regsOut;
      gprDiscardable &= ~op.regsIn;
      fprDiscardable |= op.GetFregsOut();
      fprDiscardable &= ~op.fregsIn;
      crDiscardable |= op.crOut;
      crDiscardable &= ~op.crIn;
    }
  }

  // Forward scan, for flags that need the other direction for calculation.
  BitSet32 fprIsSingle, fprIsDuplicated, fprIsStoreSafe;
  BitSet8 gqrUsed, gqrModified;
  for (u32 i = 0; i < block->m_num_instructions; i++)
  {
    CodeOp& op = code[i];

    op.fprIsSingle = fprIsSingle;
    op.fprIsDuplicated = fprIsDuplicated;
    op.fprIsStoreSafeBeforeInst = fprIsStoreSafe;
    if (op.fregOut >= 0)
    {
      BitSet32 bitexact_inputs;
      if (op.opinfo->flags &
          (FL_IN_FLOAT_A_BITEXACT | FL_IN_FLOAT_B_BITEXACT | FL_IN_FLOAT_C_BITEXACT))
      {
        if (op.opinfo->flags & FL_IN_FLOAT_A_BITEXACT)
          bitexact_inputs[op.inst.FA] = true;
        if (op.opinfo->flags & FL_IN_FLOAT_B_BITEXACT)
          bitexact_inputs[op.inst.FB] = true;
        if (op.opinfo->flags & FL_IN_FLOAT_C_BITEXACT)
          bitexact_inputs[op.inst.FC] = true;
      }

      if (op.opinfo->type == OpType::SingleFP || IsFrsp(op.inst))
      {
        fprIsSingle[op.fregOut] = true;
        fprIsDuplicated[op.fregOut] = true;
      }
      else if (IsLfs(op.inst))
      {
        fprIsSingle[op.fregOut] = true;
        fprIsDuplicated[op.fregOut] = true;
      }
      else if (bitexact_inputs)
      {
        fprIsSingle[op.fregOut] = (fprIsSingle & bitexact_inputs) == bitexact_inputs;
        fprIsDuplicated[op.fregOut] = false;
      }
      else if (op.opinfo->type == OpType::PS || op.opinfo->type == OpType::LoadPS)
      {
        fprIsSingle[op.fregOut] = true;
        fprIsDuplicated[op.fregOut] = false;
      }
      else
      {
        fprIsSingle[op.fregOut] = false;
        fprIsDuplicated[op.fregOut] = false;
      }

      if (IsMtfs(op.inst))
      {
        // Careful: changing the float mode in a block breaks the store-safe optimization,
        // since a previous float op might have had FTZ off while the later store has FTZ on.
        // So, discard all information we have.
        fprIsStoreSafe = BitSet32(0);
      }
      else if (bitexact_inputs)
      {
        // If the instruction copies bits between registers (without flushing denormals to zero
        // or turning SNaN into QNaN), the output is store-safe if the inputs are.
        fprIsStoreSafe[op.fregOut] = (fprIsStoreSafe & bitexact_inputs) == bitexact_inputs;
      }
      else
      {
        // Other FPU instructions are store-safe if they perform a single-precision
        // arithmetic operation.

        // TODO: if we go directly from a load to store, skip conversion entirely?
        // TODO: if we go directly from a load to a float instruction, and the value isn't used
        // for anything else, we can use fast single -> double conversion after the load.

        fprIsStoreSafe[op.fregOut] =
            op.opinfo->type == OpType::SingleFP || op.opinfo->type == OpType::PS || IsFrsp(op.inst);
      }
    }
    op.fprIsStoreSafeAfterInst = fprIsStoreSafe;

    if (op.opinfo->type == OpType::StorePS || op.opinfo->type == OpType::LoadPS)
    {
      const int gqr = op.inst.OPCD == 4 ? op.inst.Ix : op.inst.I;
      gqrUsed[gqr] = true;
    }

    if (IsMtspr(op.inst))
    {
      const int gqr = GetSPRIndex(op.inst) - SPR_GQR0;
      if (gqr >= 0 && gqr <= 7)
        gqrModified[gqr] = true;
    }
  }
  block->m_gqr_used = gqrUsed;
  block->m_gqr_modified = gqrModified;
  block->m_gpr_inputs = gprWillBeRead;
}

namespace
{
// Collects the memory that a block's instructions are in. Consecutive ones are added at once.
class PhysicalRun
{
public:
  explicit PhysicalRun(CodeBlock* block) : m_block(block) {}
  void Add(u32 address)
  {
    if (address != m_end)
    {
      Finish();
      m_start = address;
    }
    m_end = address + sizeof(UGeckoInstruction);
  }
  void Finish()
  {
    if (m_start != m_end)
      m_block->m_physical_addresses.insert(m_start, m_end);
  }

private:
  CodeBlock* m_block;
  u32 m_start = 0;
  u32 m_end = 0;
};

// Where a block can end at the latest if this instruction is to be the first one that's not in it:
// short skips stay in one piece.
const CodeOp* FindStartOfPiece(const CodeOp* code, const CodeOp* start)
{
  for (const CodeOp* op = start; op != code;)
  {
    --op;
    if (op + op->skipCount >= start)
      start = op;
  }
  return start;
}
}  // namespace

u32 PPCAnalyzer::Analyze(u32 address, CodeBlock* block, CodeBuffer* buffer,
                         std::size_t block_size) const
{
  BeginBlock(address, block);

  CodeOp* const code = buffer->data();

  bool found_exit = false;
  bool found_call = false;
  size_t caller = 0;
  u32 numFollows = 0;
  u32 num_inst = 0;

  const bool enable_follow = m_enable_branch_following;
  const u32 follow_limit =
      m_join_threshold != 0 ? std::numeric_limits<u32>::max() : BRANCH_FOLLOWING_THRESHOLD;

  // Targets of the block's forward branches, where the other path joins again.
  Common::SmallVector<u32, MAX_JOINS> joins;
  const LoopPath loop = m_join_threshold != 0 ? FindLoopPath(address) : LoopPath{};

  PhysicalRun physical_run(block);

  // The jump to the end of the else part, and the end, of the short skip that was found last.
  size_t skip_else = 0;
  size_t skip_end = 0;

  for (std::size_t i = 0; i < block_size; ++i)
  {
    const auto result = m_reader.Read(address);
    if (m_join_threshold != 0 && i >= std::max<size_t>(skip_end, 1))
    {
      if (StartsOwnLoop(address, result))
        break;
      if (std::ranges::contains(loop.addresses, address))
      {
        // Once around.
        if (address == block->m_address)
          break;
      }
      else if (i >= m_join_threshold && std::ranges::contains(joins, address))
      {
        break;
      }
    }

    if (!result.valid)
    {
      if (i == 0)
        block->m_memory_exception = true;
      break;
    }

    num_inst++;

    const UGeckoInstruction inst = result.hex;
    AddInstruction(block, &code[i], address, inst);
    physical_run.Add(result.physical_address);

    if (i != 0 && i == skip_else)
    {
      code[i].branchAction = BranchAction::SkipElse;
      code[i].skipCount = static_cast<u8>(skip_end - skip_else - 1);
      address += 4;
      continue;
    }

    bool follow = false;

    bool conditional_continue = false;

    // (If the target is in the block already, that's another loop.)
    const bool follow_loop =
        std::ranges::contains(loop.followed, address) &&
        std::none_of(code, code + i + 1, [target = code[i].branchTo](const CodeOp& op) {
          return op.address == target;
        });

    // TODO: Find the optimal value for BRANCH_FOLLOWING_THRESHOLD.
    //       If it is small, the performance will be down.
    //       If it is big, the size of generated code will be big and
    //       cache clearning will happen many times.
    if (enable_follow && HasOption(OPTION_BRANCH_FOLLOW))
    {
      if (inst.OPCD == 18 && block_size > 1)
      {
        // Always follow BX instructions.
        follow = true;
        if (m_join_threshold != 0)
        {
          follow = inst.LK ? i < MAX_BLOCK_WITH_CALLS && IsShortFunction(code[i].branchTo) :
                             follow_loop || (i < m_join_threshold && code[i].branchTo > address);
        }
        if (inst.LK)
        {
          found_call = true;
          caller = i;
        }
      }
      else if (inst.OPCD == 16 && (inst.BO & BO_DONT_DECREMENT_FLAG) &&
               (inst.BO & BO_DONT_CHECK_CONDITION) && block_size > 1)
      {
        // Always follow unconditional BCX instructions, but they are very rare.
        follow = true;
        if (inst.LK)
        {
          found_call = true;
          caller = i;
        }
      }
      else if (inst.OPCD == 19 && inst.SUBOP10 == 16 && !inst.LK && found_call)
      {
        code[i].branchTo = code[caller].address + 4;
        if ((inst.BO & BO_DONT_DECREMENT_FLAG) && (inst.BO & BO_DONT_CHECK_CONDITION) &&
            numFollows < follow_limit)
        {
          // bclrx with unconditional branch = return
          // Follow it if we can propagate the LR value of the last CALL instruction.
          // Through it would be easy to track the upper level of call/return,
          // we can't guarantee the LR value. The PPC ABI forces all functions to push
          // the LR value on the stack as there are no spare registers. So we'd need
          // to check all store instructions to not alias with the stack.
          follow = true;
          found_call = false;
          code[i].skip = true;

          // Skip the RET, so also don't generate the stack entry for the BLR optimization.
          code[caller].skipLRStack = true;
        }
      }
      else if (IsMtspr(inst) && GetSPRIndex(inst) == SPR_LR)
      {
        // LR has been overwritten, so we give up on following the return address.
        found_call = false;
      }
    }

    if (HasOption(OPTION_CONDITIONAL_CONTINUE))
    {
      if (inst.OPCD == 16 &&
          ((inst.BO & BO_DONT_DECREMENT_FLAG) == 0 || (inst.BO & BO_DONT_CHECK_CONDITION) == 0))
      {
        // bcx with conditional branch
        const ShortSkip skip = FindShortSkip(code[i].inst, address, block->m_address);
        if (skip.count != 0 && i + skip.count + skip.else_count < block_size)
        {
          code[i].branchAction = BranchAction::Skip;
          code[i].skipCount = skip.count;
          skip_else = skip.else_count != 0 ? i + skip.count : 0;
          skip_end = i + 1 + skip.count + skip.else_count;
          address += 4;
          continue;
        }
        conditional_continue = true;
        // (Leaving the block on two conditions at once isn't worth it.)
        if (follow_loop &&
            ((inst.BO & BO_DONT_DECREMENT_FLAG) != 0 || (inst.BO & BO_DONT_CHECK_CONDITION) != 0))
        {
          code[i].branchAction = BranchAction::FollowConditional;
          address = code[i].branchTo;
          found_call = false;
          continue;
        }
      }
      else if (inst.OPCD == 19 && inst.SUBOP10 == 16 &&
               ((inst.BO & BO_DONT_DECREMENT_FLAG) == 0 ||
                (inst.BO & BO_DONT_CHECK_CONDITION) == 0))
      {
        // bclrx with conditional branch
        conditional_continue = true;
      }
      else if (inst.OPCD == 3 || (inst.OPCD == 31 && inst.SUBOP10 == 4))
      {
        // tw/twi tests and raises an exception
        conditional_continue = true;
      }
      else if (inst.OPCD == 19 && inst.SUBOP10 == 528 && (inst.BO_2 & BO_DONT_CHECK_CONDITION) == 0)
      {
        // Rare bcctrx with conditional branch
        // Seen in NES games
        conditional_continue = true;
      }
    }

    if (code[i].branchTo == block->m_address && IsBusyWaitLoop(block, code, i))
      code[i].branchAction = BranchAction::IdleLoop;

    if (m_join_threshold != 0 && !inst.LK && (inst.OPCD == 16 || inst.OPCD == 18))
    {
      const u32 target = code[i].branchTo;
      if (target > address)
      {
        if (inst.OPCD == 16 && joins.size() < MAX_JOINS)
          joins.push_back(target);
      }
      else if (target != block->m_address && i > MIN_BLOCK_BEFORE_LOOP)
      {
        // A loop. If its start is in the block, it gets a block of its own, and this one ends
        // there.
        const CodeOp* start =
            std::find_if(code + MIN_BLOCK_BEFORE_LOOP, code + i,
                         [target](const CodeOp& op) { return op.address == target; });
        if (start != code + i)
          start = FindStartOfPiece(code, start);
        if (start != code && start != code + i)
        {
          for (const CodeOp* op = start; op <= code + i; ++op)
            block->m_stats->numCycles -= op->opinfo->num_cycles;
          num_inst = static_cast<u32>(start - code);
          address = start->address;
          break;
        }
      }
    }

    if (follow && code[i].branchAction != BranchAction::IdleLoop && numFollows < follow_limit)
    {
      // Follow the unconditional branch.
      code[i].branchAction = BranchAction::Follow;
      numFollows++;
      address = code[i].branchTo;
    }
    else
    {
      // Just pick the next instruction
      address += 4;
      // right now we stop early
      if (!conditional_continue && CanEndBlock(code[i].inst, code[i].opinfo))
      {
        found_exit = true;
        break;
      }
      if (conditional_continue)
      {
        // If we skip any conditional branch, we can't guarantee to get the matching CALL/RET pair.
        // So we stop inlining the RET here and let the BLR optimization handle this case.
        found_call = false;
      }
    }
  }

  physical_run.Finish();
  FinishBlock(block, code, num_inst);

  if ((!found_exit && num_inst > 0) || block_size == 1)
  {
    // We couldn't find an exit
    block->m_broken = true;
  }
  return address;
}

// --- The usual path ---

void ReturnTracker::Call(u32 return_address)
{
  if (m_count == m_addresses.size())
    m_is_lost = true;
  else
    m_addresses[m_count++] = return_address;
}

std::optional<u32> ReturnTracker::Return()
{
  if (m_count == 0)
    return std::nullopt;
  return m_addresses[--m_count];
}

void ReturnTracker::UpdateSpecial(UGeckoInstruction inst, u32 written_gprs)
{
  const bool sets_lr =
      inst.OPCD == 16 || inst.OPCD == 18 ? inst.LK != 0 : inst.OPCD == 19 && inst.LK_3 != 0;
  if (sets_lr)
  {
    m_is_lost = true;
    return;
  }
  if (IsMtspr(inst) && GetSPRIndex(inst) == SPR_LR)
  {
    // mtlr at the end of a function: the return address comes from the stack. If it's something
    // else, this is about to be a jump.
    if (((m_saved_addresses >> inst.RS) & 1) == 0)
      m_is_lost = true;
    return;
  }
  m_saved_addresses &= ~written_gprs;
  const bool is_mflr = inst.OPCD == 31 && inst.SUBOP10 == 339 && GetSPRIndex(inst) == SPR_LR;
  const bool is_from_stack =
      inst.OPCD == 32 && (inst.RA == 1 || (inst.RA == 11 && inst.RD == 0));  // lwz
  if (is_mflr || is_from_stack)
    m_saved_addresses |= 1U << inst.RD;
}

bool InterruptSwitchFinder::IsSwitch(UGeckoInstruction inst) const
{
  return inst.OPCD == 31 && inst.SUBOP10 == 146 && ((m_copies >> inst.RS) & 1) != 0;  // mtmsr
}

void InterruptSwitchFinder::UpdateCopies(UGeckoInstruction inst, u32 written_gprs)
{
  UReg_MSR ee{};
  ee.EE = 1;
  bool is_copy = ((m_copies >> inst.RS) & 1) != 0;
  bool is_off = ((m_off >> inst.RS) & 1) != 0;
  if (inst.OPCD == 31 && inst.SUBOP10 == 83)  // mfmsr
  {
    is_copy = true;
    is_off = false;
  }
  else if (inst.OPCD == 31 && inst.SUBOP10 == 444)  // or: this may be a mr
  {
    is_copy = is_copy && inst.RS == inst.RB;
  }
  else if (inst.OPCD == 24)  // ori
  {
    is_copy = is_copy && (inst.UIMM & ~ee.Hex) == 0;
    is_off = is_off && inst.UIMM == 0;
  }
  else if (inst.OPCD == 21)  // rlwinm
  {
    const u32 mask = MakeRotationMask(inst.MB, inst.ME);
    is_copy = is_copy && inst.SH == 0 && (mask | ee.Hex) == ~0U;
    is_off = is_off || (mask & ee.Hex) == 0;
  }
  else
  {
    is_copy = false;
  }
  m_copies &= ~written_gprs;
  m_off &= ~written_gprs;
  if (is_copy)
    m_copies |= written_gprs;
  if (is_copy && is_off)
    m_off |= written_gprs;
}

void InterruptSwitchFinder::Join(const InterruptSwitchFinder& other)
{
  m_copies &= other.m_copies;
  m_off &= other.m_off;
}

namespace
{
bool DecrementsCounter(UGeckoInstruction inst)
{
  return (inst.BO & BO_DONT_DECREMENT_FLAG) == 0;
}

bool ChecksCondition(UGeckoInstruction inst)
{
  return (inst.BO & BO_DONT_CHECK_CONDITION) == 0;
}

// Of a bc or bclr.
bool IsAlwaysTaken(UGeckoInstruction inst)
{
  return !DecrementsCounter(inst) && !ChecksCondition(inst);
}

bool IsReturn(UGeckoInstruction inst)
{
  return inst.OPCD == 19 && inst.SUBOP10 == 16 && !inst.LK_3;
}

bool IsTrap(UGeckoInstruction inst)
{
  return inst.OPCD == 3 || (inst.OPCD == 31 && inst.SUBOP10 == 4);  // twi, tw
}

u32 GetWrittenGPRs(UGeckoInstruction inst, const GekkoOPInfo* opinfo)
{
  u32 written = 0;
  if ((opinfo->flags & FL_OUT_A) != 0)
    written |= 1U << inst.RA;
  if ((opinfo->flags & FL_OUT_D) != 0)
    written |= 1U << inst.RD;
  if (inst.OPCD == 46)  // lmw
    written |= ~0U << inst.RD;
  if (inst.OPCD == 17)  // sc: what blocks go on after (see PPCAnalyzer::SetPassesSystemCalls)
    written |= PPCAnalyzer::SYSTEM_CALL_GPRS;
  return written;
}

// Something else than a branch, on the way of the path.
void UpdateReturns(ReturnTracker* returns, const PPCAnalyzer::PathRules& rules,
                   UGeckoInstruction inst, u32 written_gprs)
{
  if (!rules.trusts_returns && IsMtspr(inst) && GetSPRIndex(inst) == SPR_LR)
    returns->SetLost();
  returns->Update(inst, written_gprs);
}

// The instructions of a path so far, in pieces of those that are one after the other in memory.
// That makes it quick to find out whether it has been somewhere before: most paths have few of
// them.
class PathPieces
{
public:
  // The next instruction, and which of the path's calls it belongs to.
  void Add(u32 address, u8 call = 0)
  {
    if (m_pieces.empty() || m_pieces.back().next != address || m_pieces.back().call != call)
      m_pieces.push_back({.start = address, .next = address, .index = m_count, .call = call});
    m_pieces.back().next += sizeof(UGeckoInstruction);
    ++m_count;
  }

  // The index of the first instruction there, from that index on.
  std::optional<u32> Find(u32 address, u8 call = 0, u32 begin = 0) const
  {
    for (const Piece& piece : m_pieces)
    {
      const u32 offset = address - piece.start;
      if (offset >= piece.next - piece.start || piece.call != call)
        continue;
      const u32 index = piece.index + offset / u32{sizeof(UGeckoInstruction)};
      if (index >= begin)
        return index;
    }
    return std::nullopt;
  }

private:
  struct Piece
  {
    u32 start;
    u32 next;   // the address after it
    u32 index;  // of its first instruction
    u8 call;
  };
  Common::SmallVector<Piece, MAX_PATH_INSTRUCTIONS> m_pieces;
  u32 m_count = 0;
};
}  // namespace

void PPCAnalyzer::SetOwnLoops(std::span<const u32> first_instructions, IsOwnLoop function)
{
  m_is_own_loop = std::move(function);
  m_own_loops_filter = 0;
  for (const u32 instruction : first_instructions)
    m_own_loops_filter |= 1U << GetFilterBit(instruction);
}

// Goes along the path without making a block of it. max_depth: how many calls inside of each other
// may be followed.
PPCAnalyzer::UsualPath PPCAnalyzer::FindUsualPath(u32 start, u32 max_instructions,
                                                  const PathRules& rules,
                                                  std::size_t max_depth) const
{
  UsualPath path;
  PathPieces pieces;
  ReturnTracker returns;
  InterruptSwitchFinder switches;
  u32 address = start;
  while (path.instructions < max_instructions)
  {
    if (pieces.Find(address))
    {
      if (address == start)
        path.end = UsualPath::End::Loops;
      return path;
    }
    const auto result = m_reader.Read(address);
    if (address != start && StartsOwnLoop(address, result))
      return path;
    pieces.Add(address);
    ++path.instructions;

    if (!result.valid || HLE::GetHookByAddress(address) != 0)
      return path;
    const UGeckoInstruction inst = result.hex;
    const GekkoOPInfo* const opinfo = PPCTables::GetOpInfo(inst, address);
    const u32 next = address + 4;
    if (inst.OPCD == 18)
    {
      const u32 target = EvaluateBranchTarget(inst, address);
      if (!inst.LK)
      {
        address = target;
        continue;
      }
      if (target == next)  // no call: this only gets the address, into LR
        return path;
      const std::optional<u32> function =
          GetCallLength(target, address, max_instructions - path.instructions, rules, max_depth);
      if (!function)
        return path;
      path.instructions += *function;
    }
    else if ((inst.OPCD == 16 && !inst.LK) || IsReturn(inst))
    {
      const std::optional<BranchHistory::Guess> guess = rules.history.Find(address);
      const bool is_taken = IsAlwaysTaken(inst) || (guess && guess->next != next);
      if (!IsAlwaysTaken(inst) &&
          !FindShortSkip(inst, address, start).IsPartOfPath(guess && guess->is_sure, is_taken))
      {
        path.in_a_row = std::min(path.in_a_row, guess ? guess->in_a_row : 0);
      }
      if (is_taken)
      {
        if (inst.OPCD == 16)
        {
          address = EvaluateBranchTarget(inst, address);
          continue;
        }
        if (!returns.IsLost())
          path.end = UsualPath::End::Returns;
        return path;
      }
    }
    else if (inst.OPCD == 16 || (CanEndBlock(inst, opinfo) && !IsTrap(inst) &&
                                 !(rules.passes_interrupt_switches && switches.IsSwitch(inst))))
    {
      return path;
    }
    else
    {
      const u32 written_gprs = GetWrittenGPRs(inst, opinfo);
      UpdateReturns(&returns, rules, inst, written_gprs);
      switches.Update(inst, written_gprs);
    }
    address = next;
  }
  return path;
}

// How many instructions a call adds to a block, if it's to be followed: either the function is
// short, or hardly anything else calls it, so that the program needs no other copy of it.
std::optional<u32> PPCAnalyzer::GetCallLength(u32 function, u32 caller, u32 max_instructions,
                                              const PathRules& rules, std::size_t max_depth) const
{
  if (max_depth == 0)
    return std::nullopt;
  if (!rules.history.IsUsualCaller(function, caller))
    max_instructions = std::min(max_instructions, MAX_COPIED_FUNCTION);
  const UsualPath path = FindUsualPath(function, max_instructions, rules, max_depth - 1);
  if (path.end != UsualPath::End::Returns)
    return std::nullopt;
  return path.instructions;
}

// How many rounds of a loop go into a block, one behind the other. Every jump back has a price (the
// jump itself, the check whether the time slice is over, and pointers that have to move on), but
// more code also takes more room in the instruction cache, so it has to be a short loop that goes
// around often.
u32 PPCAnalyzer::GetRoundsPerBlock(const UsualPath& path)
{
  constexpr u32 MIN_IN_A_ROW = 16;
  constexpr u32 MAX_ROUNDS = 4;
  constexpr u32 MAX_INSTRUCTIONS = 32;
  if (path.end != UsualPath::End::Loops || path.in_a_row < MIN_IN_A_ROW)
    return 1;
  return std::clamp(MAX_INSTRUCTIONS / path.instructions, 1U, MAX_ROUNDS);
}

bool PPCAnalyzer::IsCacheLoop(std::span<const CodeOp> code)
{
  if (code.size() != 3 || code[2].branchTo != code[0].address)
    return false;

  constexpr u32 LINE_SIZE = 32;
  constexpr u32 BDNZ_MASK = BO_DONT_CHECK_CONDITION | BO_DONT_DECREMENT_FLAG | BO_BRANCH_IF_CTR_0;
  const UGeckoInstruction first = code[0].inst;
  const UGeckoInstruction second = code[1].inst;
  const UGeckoInstruction last = code[2].inst;
  const bool is_for_cache =
      first.OPCD == 31 && (first.SUBOP10 == 86 || first.SUBOP10 == 54 || first.SUBOP10 == 470);
  return is_for_cache && first.RA == 0 && first.RB != 0 && second.OPCD == 14 &&
         second.RA == first.RB && second.RD == first.RB && second.SIMM_16 == LINE_SIZE &&
         last.OPCD == 16 && !last.LK && (last.BO & BDNZ_MASK) == BO_DONT_CHECK_CONDITION;
}

u32 PPCAnalyzer::AnalyzeUsualPath(u32 address, CodeBlock* block, CodeBuffer* buffer,
                                  const PathRules& rules) const
{
  BeginBlock(address, block);

  CodeOp* const code = buffer->data();
  u32 count = 0;
  bool found_exit = false;
  ReturnTracker returns;
  PhysicalRun physical_run(block);
  // The jump to the end of the else part, and the end, of the short skip that was found last.
  u32 skip_else = 0;
  u32 skip_end = 0;
  InterruptSwitchFinder switches;
  InterruptSwitchFinder switches_without;  // if that skip's branch goes the other way
  // Which of the calls each instruction belongs to (0: none), and those that haven't returned yet.
  static_assert(MAX_PATH_INSTRUCTIONS == MAX_USUAL_PATH + 2 * MAX_SKIPPED_INSTRUCTIONS + 1);
  Common::SmallVector<u8, MAX_PATH_INSTRUCTIONS> call_of;
  std::array<u8, ReturnTracker::MAX_DEPTH + 1> calls{};
  u8 last_call = 0;
  PathPieces pieces;

  // Short loops can be found without a history.
  const LoopPath loop = FindLoopPath(address);
  // For the others, it takes a look at the whole path. Most blocks never get to where that matters.
  std::optional<UsualPath> usual_path;
  const auto get_usual_path = [&] {
    if (!usual_path)
    {
      usual_path = FindUsualPath(block->m_address, MAX_USUAL_PATH, rules, ReturnTracker::MAX_DEPTH);
    }
    return *usual_path;
  };
  const auto goes_around = [&] {
    return !loop.addresses.empty() || get_usual_path().end == UsualPath::End::Loops;
  };
  // Of the rounds after the first one, how many the block already has.
  u32 more_rounds = 0;
  const auto has_rounds_left = [&] {
    return more_rounds + 1 < GetRoundsPerBlock(get_usual_path());
  };
  u32 round_start = 0;
  // Where another path that isn't rare may join. That ends the block, unless it goes around.
  Common::SmallVector<u32, MAX_JOINS> joins;

  const auto end_before = [&](u32 instruction) {
    for (const CodeOp& op : std::span(code, count).subspan(instruction))
      block->m_stats->numCycles -= op.opinfo->num_cycles;
    count = instruction;
    address = code[instruction].address;
  };

  while (!found_exit && (count < MAX_USUAL_PATH || count < skip_end))
  {
    const u8 call = calls[returns.GetDepth()];
    const auto result = m_reader.Read(address);
    if (count != 0 && count >= skip_end)
    {
      if (StartsOwnLoop(address, result))
        break;
      if (address == block->m_address && call == 0)
      {
        if (round_start == 0)
        {
          if (const std::optional<u32> start = FindStartOfBusyWait(code, call_of))
          {
            end_before(*start);
            block->m_leads_to_busy_wait = true;
            break;
          }
        }
        if (!has_rounds_left())
          break;
        ++more_rounds;
        round_start = count;
      }
      if (count >= m_join_threshold &&
          (std::ranges::contains(joins, address) ||
           (call == 0 && rules.other_starts.contains(address))) &&
          !goes_around())
      {
        break;
      }
      // Another loop gets a block of its own. This one ends there, if that's worth a block.
      if (const std::optional<u32> index = pieces.Find(address, call, round_start))
      {
        const CodeOp* const start = FindStartOfPiece(code, code + *index);
        if (start >= code + MIN_BLOCK_BEFORE_LOOP)
          end_before(static_cast<u32>(start - code));
        break;
      }
    }

    if (!result.valid)
    {
      if (count == 0)
        block->m_memory_exception = true;
      break;
    }
    const u32 index = count++;
    call_of.push_back(call);
    pieces.Add(address, call);
    CodeOp& op = code[index];
    const UGeckoInstruction inst = result.hex;
    AddInstruction(block, &op, address, inst);
    physical_run.Add(result.physical_address);

    const u32 next = address + 4;
    if (index != 0 && index == skip_else)
    {
      op.branchAction = BranchAction::SkipElse;
      op.skipCount = static_cast<u8>(skip_end - skip_else - 1);
      std::swap(switches, switches_without);
      address = next;
      continue;
    }
    if (index != 0 && index == skip_end)
      switches.Join(switches_without);

    if (inst.OPCD == 18 || (inst.OPCD == 16 && IsAlwaysTaken(inst)))
    {
      // Code that wants to know its own address "calls" the next instruction. Nothing returns
      // there.
      const bool is_call = inst.LK && op.branchTo != next;
      const bool is_idle = op.branchTo == block->m_address && IsBusyWaitLoop(block, code, index);
      const bool is_followed =
          is_call ? count < MAX_USUAL_PATH &&
                        GetCallLength(op.branchTo, address, MAX_USUAL_PATH - count, rules,
                                      ReturnTracker::MAX_DEPTH - returns.GetDepth()) :
                    op.branchTo != block->m_address || (call == 0 && !is_idle && has_rounds_left());
      if (is_followed)
      {
        op.branchAction = BranchAction::Follow;
        if (is_call)
        {
          returns.Call(next);
          calls[returns.GetDepth()] = ++last_call;
        }
        else
        {
          returns.Update(inst, 0);
        }
        address = op.branchTo;
        continue;
      }
      if (is_idle)
        op.branchAction = BranchAction::IdleLoop;
      found_exit = true;
    }
    else if (inst.OPCD == 16 && !inst.LK)
    {
      const std::optional<BranchHistory::Guess> guess = rules.history.Find(address);
      const bool is_sure = guess && guess->is_sure;
      const bool is_taken =
          guess ? guess->next != next : std::ranges::contains(loop.followed, address);
      const ShortSkip skip = FindShortSkip(inst, address, block->m_address);
      if (skip.IsPartOfPath(is_sure, is_taken))
      {
        op.branchAction = BranchAction::Skip;
        op.skipCount = skip.count;
        skip_else = skip.else_count != 0 ? index + skip.count : 0;
        skip_end = index + 1 + skip.count + skip.else_count;
        switches_without = switches;
      }
      else if (op.branchTo == block->m_address && IsBusyWaitLoop(block, code, index))
      {
        op.branchAction = BranchAction::IdleLoop;
      }
      else if (IsCacheLoop(std::span(code, count)))
      {
        // The JIT runs all the rounds at once.
        found_exit = true;
      }
      else
      {
        if (!is_sure && op.branchTo > address && joins.size() < MAX_JOINS)
          joins.push_back(op.branchTo);
        // After the last round, the JIT goes around from here. The block goes on where that ends.
        const bool is_followed =
            is_taken && (op.branchTo != block->m_address || (call == 0 && has_rounds_left()));
        // (Leaving the block on two conditions at once isn't worth it.)
        if (is_followed && !(DecrementsCounter(inst) && ChecksCondition(inst)))
        {
          op.branchAction = BranchAction::FollowConditional;
          address = op.branchTo;
          continue;
        }
      }
    }
    else if (IsReturn(inst))
    {
      const bool is_always = IsAlwaysTaken(inst);
      const std::optional<BranchHistory::Guess> guess = rules.history.Find(address);
      const bool is_taken = is_always || (guess && guess->next != next);
      if (is_taken && returns.GetDepth() != 0 && !returns.IsLost() &&
          !(DecrementsCounter(inst) && ChecksCondition(inst)))
      {
        op.branchTo = *returns.Return();
        op.branchAction = is_always ? BranchAction::Follow : BranchAction::FollowConditional;
        op.skip = is_always;
        address = op.branchTo;
        continue;
      }
      if (is_always)
      {
        found_exit = true;
      }
      else if (is_taken && guess->is_sure)
      {
        // What comes next hardly ever runs.
        address = next;
        break;
      }
    }
    else
    {
      const u32 written_gprs = GetWrittenGPRs(inst, op.opinfo);
      UpdateReturns(&returns, rules, inst, written_gprs);
      if (rules.passes_interrupt_switches && switches.IsSwitch(inst))
      {
        op.canEndBlock = false;
        op.turnsInterruptsOff = switches.TurnsOff(inst);
      }
      switches.Update(inst, written_gprs);
      found_exit = op.canEndBlock && !IsTrap(inst);
    }
    address = next;
  }

  physical_run.Finish();
  FinishBlock(block, code, count);
  block->m_broken = !found_exit && count != 0;
  return address;
}

}  // namespace PPCAnalyst
