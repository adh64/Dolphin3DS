// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// What the code that a block leads to still needs. Whatever it doesn't isn't stored at the exits.
//
// Where a function returns to usually isn't known. But compilers follow the PowerPC EABI, which
// leaves most registers undefined after a call, so nothing reads what they had then. (Turned off by
// Config::MAIN_JIT_CALLING_CONVENTION.) That alone would be risky, as games have parts written in
// assembly language too. So:
//
// - CheckCall looks at the code after each call before it runs for the first time, in a block or in
//   the interpreter. If that reads an undefined register, or returns from an exception with it,
//   that register is stored at the returns of the function that was called, or at all returns if
//   that isn't known.
// - The stores are only left out if the function returns to where it was called from. A jump to
//   anywhere else through LR does them (see EmitReturnExit).
//
// An interrupt may come at any exit. Its handler doesn't care about registers with values that
// nobody needs, but for the stack pointer: it puts its own data below that. So r1 counts as needed
// everywhere, also where the code is about to load another value.

#include <algorithm>
#include <optional>

#include "Common/BitUtils.h"
#include "Common/CommonTypes.h"
#include "Common/Logging/Log.h"
#include "Core/HLE/HLE.h"
#include "Core/PowerPC/Gekko.h"
#include "Core/PowerPC/JitArm11/JitArm11.h"
#include "Core/PowerPC/JitArm11/JitArm11Offsets.h"
#include "Core/PowerPC/PPCAnalyst.h"
#include "Core/PowerPC/PPCTables.h"

using namespace JitArm11Offsets;
using PPCAnalyst::ReturnTracker;

namespace
{
// How many instructions to look at, after each branch along the way again.
constexpr int LIVENESS_LIMIT = 20;
constexpr int LIVENESS_LIMIT_AFTER_BRANCH = 12;
constexpr int CALL_CHECK_LIMIT = 32;
constexpr int CALL_CHECK_LIMIT_IN_CALL = 12;
constexpr int CALL_CHECK_BRANCHES = 2;
constexpr int FUNCTION_LIMIT = 128;

bool IsReturn(UGeckoInstruction inst)
{
  return inst.OPCD == 19 && inst.SUBOP10 == 16 && !inst.LK_3;
}

bool IsUnconditional(UGeckoInstruction inst)
{
  return (inst.BO & BO_DONT_CHECK_CONDITION) != 0 && (inst.BO & BO_DONT_DECREMENT_FLAG) != 0;
}

bool IsReturnFromException(UGeckoInstruction inst)
{
  return inst.OPCD == 19 && inst.SUBOP10 == 50;
}

// lswx, lswi, stswx and stswi.
bool IsStringAccess(UGeckoInstruction inst)
{
  return inst.OPCD == 31 &&
         (inst.SUBOP10 == 533 || inst.SUBOP10 == 597 || inst.SUBOP10 == 661 || inst.SUBOP10 == 725);
}

bool SetsLR(UGeckoInstruction inst)
{
  return (inst.OPCD == 16 || inst.OPCD == 18) ? inst.LK : inst.OPCD == 19 && inst.LK_3;
}

u32 GetBranchTarget(UGeckoInstruction inst, u32 address)
{
  const s32 offset =
      inst.OPCD == 18 ? SignExt26(inst.LI << 2) : SignExt16(static_cast<s16>(inst.BD << 2));
  return static_cast<u32>(offset) + (inst.AA ? 0 : address);
}

// For a branch along the way that sets LR.
void UpdateReturns(ReturnTracker* returns, UGeckoInstruction inst, u32 address)
{
  // "Calling" the next instruction is how code gets its own address. Nothing returns there.
  if (GetBranchTarget(inst, address) != address + 4)
    returns->Call(address + 4);
  else
    returns->Update(inst, 0);
}

// Whether the code goes on after the instruction, or where it says (b and bc).
bool HasKnownSuccessor(UGeckoInstruction inst, const GekkoOPInfo* info)
{
  return (info->flags & FL_ENDBLOCK) == 0 || inst.OPCD == 16 || inst.OPCD == 18 ||
         (inst.OPCD == 31 && inst.SUBOP10 == 467);  // mtspr
}
}  // namespace

// --- Exits ---

// What the code at address may read before it overwrites it. Follows the code for a few
// instructions; whatever isn't decided by then counts as needed. The block then depends on the code
// it looked at: when that changes, the block goes too.
JitArm11::LiveSet JitArm11::LiveAt(u32 address, ReturnTracker returns, int branches)
{
  LiveSet live = {STEADY_GUEST_MASK, 0};
  LiveSet undecided = LIVE_ALL & ~live;
  if (IsDebuggingEnabled())
    return LIVE_ALL;

  const int limit = branches > 0 ? LIVENESS_LIMIT : LIVENESS_LIMIT_AFTER_BRANCH;
  for (int i = 0; i < limit && !undecided.IsEmpty(); ++i)
  {
    const auto result = analyzer.ReadInstruction(address);
    if (!result.valid)
      break;
    const UGeckoInstruction inst = result.hex;
    const GekkoOPInfo* const info = PPCTables::GetOpInfo(inst, address);
    // System calls, traps, computed jumps and patched functions: anything can happen.
    if (HLE::GetHookByAddress(address) != 0)
      break;
    if (info->type == OpType::Unknown || (!HasKnownSuccessor(inst, info) && !IsReturn(inst)))
      break;

    const u32 end = result.physical_address + sizeof(UGeckoInstruction);
    if (i != 0 && m_looked_at.back().end == result.physical_address)
      m_looked_at.back().end = end;
    else
      m_looked_at.push_back({result.physical_address, end});

    const Effects e = GetEffects(inst, info);
    live |= e.in & undecided;
    undecided &= ~(e.in | e.out);

    if (inst.OPCD == 18 || (inst.OPCD == 16 && IsUnconditional(inst)))
    {
      if (inst.LK)
        UpdateReturns(&returns, inst, address);
      address = GetBranchTarget(inst, address);
      continue;
    }
    if (inst.OPCD == 16)
    {
      if (branches == 0 || undecided.IsEmpty())
        break;
      ReturnTracker returns_there = returns;
      if (inst.LK)
      {
        UpdateReturns(&returns_there, inst, address);
        returns.Update(inst, 0);
      }
      return live |
             (undecided & (LiveAt(GetBranchTarget(inst, address), returns_there, branches - 1) |
                           LiveAt(address + 4, returns, branches - 1)));
    }
    if (IsReturn(inst))
    {
      if (returns.IsLost())
        break;
      ReturnTracker returns_there = returns;
      if (const std::optional<u32> return_address = returns_there.Return())
      {
        if (IsUnconditional(inst))
        {
          address = *return_address;
          returns = returns_there;
          continue;
        }
        if (branches == 0 || undecided.IsEmpty())
          break;
        return live | (undecided & (LiveAt(*return_address, returns_there, branches - 1) |
                                    LiveAt(address + 4, returns, branches - 1)));
      }
      const LiveSet live_there = LiveAfterReturn(address);
      live |= undecided & live_there;
      undecided &= ~live_there;
      if (IsUnconditional(inst))
        return live;
      address += 4;
      continue;
    }
    returns.Update(inst, static_cast<u32>(e.out.regs & LIVE_GPRS));
    address += 4;
  }
  return live | undecided;
}

// What's needed where a branch leaves the block. returns: as they are before it.
JitArm11::LiveSet JitArm11::LiveAtExit(const PPCAnalyst::CodeOp& op, ReturnTracker returns)
{
  if (op.inst.OPCD == 16 || op.inst.OPCD == 18 ||
      op.branchAction == PPCAnalyst::BranchAction::FollowConditional)
  {
    const u32 destination = ExitAddress(op);
    if (SetsLR(op.inst))
      UpdateReturns(&returns, op.inst, op.address);
    return LiveAt(destination, returns);
  }
  if (IsReturn(op.inst) && !returns.IsLost())
  {
    const std::optional<u32> return_address = returns.Return();
    return return_address ? LiveAt(*return_address, returns) : LiveAfterReturn(op.address);
  }
  // Anything else that ends the block (system calls, traps, computed jumps) needs everything.
  return LIVE_ALL;
}

// What may be needed after the return instruction at address.
JitArm11::LiveSet JitArm11::LiveAfterReturn(u32 address) const
{
  const auto it = m_more_after_return.find(address);
  return it == m_more_after_return.end() ? m_live_after_return : m_live_after_return | it->second;
}

// --- The calling convention ---

// Called before a block is compiled, and so before its calls run. Returns false if code that was
// compiled before may have left out stores that are needed after all.
bool JitArm11::CheckCalls()
{
  if (!m_follows_convention || IsDebuggingEnabled())
    return true;
  bool is_fine = true;
  for (u32 i = 0; i < code_block.m_num_instructions; ++i)
  {
    const PPCAnalyst::CodeOp& op = m_code_buffer[i];
    if (SetsLR(op.inst) && op.branchTo != op.address + 4 && !CheckCall(op.inst, op.address))
      is_fine = false;
  }
  return is_fine;
}

// The same for the call at address.
bool JitArm11::CheckCall(UGeckoInstruction inst, u32 address)
{
  LiveSet reads = FindReads(address + 4, LIVE_ALL & ~m_live_after_return, CALL_CHECK_BRANCHES);
  if (reads.IsEmpty())
    return true;
  bool is_news = false;
  if (const std::optional<SimpleFunction> function =
          inst.OPCD == 16 || inst.OPCD == 18 ? LookAtFunction(GetBranchTarget(inst, address)) :
                                               std::nullopt)
  {
    // Functions that save or restore registers don't touch those that they aren't told to: what's
    // read was there before the call.
    reads &= function->writes;
    for (const u32 return_address : function->returns)
    {
      LiveSet& more = m_more_after_return[return_address];
      is_news |= !(reads & ~more).IsEmpty();
      more |= reads;
    }
  }
  else
  {
    m_live_after_return |= reads;
    is_news = true;
  }
  if (is_news)
  {
    NOTICE_LOG_FMT(DYNA_REC,
                   "JitArm11: the code after the call at {:08x} uses more than what functions "
                   "usually return ({:x} {:x})",
                   address, reads.regs, reads.fprs);
  }
  return !is_news;
}

// Called when the interpreter has run a branch at address that was taken. If that was a call, the
// function's blocks may be there already.
void JitArm11::CheckInterpretedCall(u32 address)
{
  if (!m_follows_convention || LR(m_ppc_state) != address + 4)
    return;
  const u32 next = m_mmu.TryReadInstruction(address + 4).hex;
  CheckedCall& checked_call = m_checked_calls[(address / 4) % m_checked_calls.size()];
  if (checked_call.address == address && checked_call.next == next)
    return;
  checked_call = {address, next};
  analyzer.ForgetInstructions();
  const UGeckoInstruction inst = analyzer.ReadInstruction(address).hex;
  if (SetsLR(inst) && !CheckCall(inst, address))
    ClearCache();
}

// Which of these registers the code at address reads before it overwrites them, as far as a look at
// the next instructions tells.
JitArm11::LiveSet JitArm11::FindReads(u32 address, LiveSet registers, int branches) const
{
  LiveSet reads;
  int limit = CALL_CHECK_LIMIT;
  for (int i = 0; i < limit && !registers.IsEmpty(); ++i)
  {
    const auto result = analyzer.ReadInstruction(address);
    if (!result.valid)
      break;
    const UGeckoInstruction inst = result.hex;
    const GekkoOPInfo* const info = PPCTables::GetOpInfo(inst, address);
    // What was interrupted needs everything. (The call has loaded some of it: games have a function
    // that gives a thread its FPRs back.)
    if (IsReturnFromException(inst))
      return reads | registers;
    // The string instructions' effects aren't known exactly.
    if (info->type == OpType::Unknown || !HasKnownSuccessor(inst, info) || IsStringAccess(inst))
      break;

    const Effects e = GetEffects(inst, info);
    // Functions with a variable number of arguments save all that there may be on the stack, and
    // those that change CR2 to CR4 save the whole CR. The CR instructions change one bit of a field
    // and keep the others, whether anybody needs them or not.
    const bool is_save = (IsBaseAccess(inst) && IsBaseStore(inst) && inst.RA == 1) ||
                         (inst.OPCD == 31 && inst.SUBOP10 == 19);  // mfcr
    if (!is_save && info->type != OpType::CR)
      reads |= e.in & registers;
    registers &= ~(e.in | e.out);

    if (inst.OPCD == 16 || inst.OPCD == 18)
    {
      // Another function gets nothing but arguments.
      LiveSet registers_there = registers;
      const u32 target = GetBranchTarget(inst, address);
      if (inst.LK && target != address + 4)
        registers_there &= GetArguments();
      if (inst.OPCD == 16 && !IsUnconditional(inst))
      {
        if (branches == 0)
          break;
        return reads | FindReads(target, registers_there, branches - 1) |
               FindReads(address + 4, registers, branches - 1);
      }
      if (inst.LK)
        limit = std::min(limit, i + CALL_CHECK_LIMIT_IN_CALL);
      registers = registers_there;
      address = target;
      continue;
    }
    address += 4;
  }
  return reads;
}

// Which registers the function at address may change and where it returns. Only for simple ones:
// they're in one piece and don't call others.
std::optional<JitArm11::SimpleFunction> JitArm11::LookAtFunction(u32 address) const
{
  SimpleFunction function;
  const u32 begin = address;
  u32 last_target = begin;  // of the branches so far
  for (int i = 0; i < FUNCTION_LIMIT; ++i, address += 4)
  {
    const auto result = analyzer.ReadInstruction(address);
    if (!result.valid || HLE::GetHookByAddress(address) != 0)
      break;
    const UGeckoInstruction inst = result.hex;
    const GekkoOPInfo* const info = PPCTables::GetOpInfo(inst, address);
    if (info->type == OpType::Unknown || SetsLR(inst))
      break;
    function.writes |= GetEffects(inst, info).out;
    if (IsReturn(inst))
    {
      function.returns.push_back(address);
      if (IsUnconditional(inst) && last_target <= address)
        return function;
    }
    else if (inst.OPCD == 16 || inst.OPCD == 18)
    {
      const u32 target = GetBranchTarget(inst, address);
      if (target < begin)
        break;
      last_target = std::max(last_target, target);
    }
    else if (!HasKnownSuccessor(inst, info))
    {
      break;
    }
  }
  return std::nullopt;
}
