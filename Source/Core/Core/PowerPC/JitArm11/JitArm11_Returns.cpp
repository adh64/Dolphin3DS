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
//   that isn't known. Blocks that have left it out until then are erased.
// - The stores are only left out if the function returns to where it was called from. A jump to
//   anywhere else through LR does them (see EmitReturnExit).
// - What a function has loaded from memory and not used counts as needed: it gives a thread its
//   registers back.
//
// An interrupt may come at any exit. Its handler doesn't care about registers with values that
// nobody needs, but for the stack pointer: it puts its own data below that. So r1 counts as needed
// everywhere, also where the code is about to load another value.

#include <algorithm>
#include <optional>
#include <utility>

#include "Common/BitUtils.h"
#include "Common/CommonTypes.h"
#include "Common/Logging/Log.h"
#include "Common/ScopeGuard.h"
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
// How many instructions after a block's exits to look at.
constexpr int LOOK_AHEAD_LIMIT = 60;
constexpr int LOOK_AHEAD_LIMIT_HOT = 200;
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

// stwu r1, -N(r1)
bool IsStartOfStackFrame(UGeckoInstruction inst)
{
  return inst.OPCD == 37 && inst.RS == 1 && inst.RA == 1 && inst.SIMM_16 < 0;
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

// Whether the code goes on after the instruction, or where it says (b and bc). An interrupt or an
// exception may come first, but its handler comes back.
bool HasKnownSuccessor(UGeckoInstruction inst, const GekkoOPInfo* info)
{
  return (info->flags & FL_ENDBLOCK) == 0 || inst.OPCD == 16 || inst.OPCD == 18 ||
         (inst.OPCD == 31 && (inst.SUBOP10 == 467 || inst.SUBOP10 == 146));  // mtspr, mtmsr
}
}  // namespace

// --- Exits ---

// Each exit of a block needs whatever the code there may read before it overwrites it. As most
// exits lead to the same code, this is one search for all of them. It only looks for registers that
// the block changes: there's nothing to store for the others, so those count as needed. So does
// what isn't decided when it stops looking.

// The index of the code at address.
u16 JitArm11::FindCodeAhead(u32 address, const ReturnTracker& returns)
{
  for (size_t i = 0; i < m_code_ahead.size(); ++i)
  {
    const CodeAhead& code = m_code_ahead[i];
    if (code.address == address && code.returns == returns)
      return static_cast<u16>(i);
  }
  m_code_ahead.push_back({.address = address, .returns = returns});
  return static_cast<u16>(m_code_ahead.size() - 1);
}

// For code that the program gets to with these registers undecided.
void JitArm11::VisitCodeAhead(u16 index, const LiveSet& undecided)
{
  CodeAhead& code = m_code_ahead[index];
  if ((undecided & ~code.undecided).IsEmpty())
    return;
  code.undecided |= undecided;
  if (!std::exchange(code.is_waiting, true))
    m_waiting_code.push_back(index);
}

// The index of the code after a branch that leaves the block. returns: as they are before it.
u16 JitArm11::FindCodeAtExit(const PPCAnalyst::CodeOp& op, ReturnTracker returns)
{
  if (op.inst.OPCD == 16 || op.inst.OPCD == 18 ||
      op.branchAction == PPCAnalyst::BranchAction::FollowConditional)
  {
    const u32 destination = ExitAddress(op);
    if (SetsLR(op.inst))
      UpdateReturns(&returns, op.inst, op.address);
    return FindCodeAhead(destination, returns);
  }
  CodeAhead code{.is_read = true, .live = LIVE_ALL};  // system calls, traps and computed jumps
  if (IsReturn(op.inst) && !returns.IsLost())
  {
    if (const std::optional<u32> return_address = returns.Return())
      return FindCodeAhead(*return_address, returns);
    code.live = LiveAfterReturn(op.address);
    code.returned = LIVE_ALL;
  }
  m_code_ahead.push_back(code);
  return static_cast<u16>(m_code_ahead.size() - 1);
}

// Reads up to the next branch, or until nothing is undecided.
void JitArm11::ReadCodeAhead(u16 index, int* instructions_left)
{
  u32 address = m_code_ahead[index].address;
  ReturnTracker returns = m_code_ahead[index].returns;
  const LiveSet undecided = m_code_ahead[index].undecided;
  LiveSet decided;
  LiveSet live;
  LiveSet live_at_end = LIVE_ALL;
  LiveSet returned;
  std::array<u16, 2> next = {NO_CODE, NO_CODE};
  while (true)
  {
    if ((undecided & ~decided).IsEmpty())
    {
      // Something else may get here with more.
      live_at_end = {};
      next[0] = FindCodeAhead(address, returns);
      break;
    }
    if (*instructions_left == 0)
      break;
    --*instructions_left;
    const auto result = analyzer.ReadInstruction(address);
    // Patched functions, system calls, traps, computed jumps: anything can happen.
    if (!result.valid || HLE::GetHookByAddress(address) != 0)
      break;
    const UGeckoInstruction inst = result.hex;
    const GekkoOPInfo* const info = PPCTables::GetOpInfo(inst, address);
    const bool is_system_call = analyzer.IsPassedSystemCall(inst);
    if (info->type == OpType::Unknown ||
        (!HasKnownSuccessor(inst, info) && !IsReturn(inst) && !is_system_call))
    {
      break;
    }
    // This is where a program ends. Somebody may want to look at its registers.
    if (inst.OPCD == 18 && GetBranchTarget(inst, address) == address)
      break;

    // The block depends on this code: when that changes, the block goes, too.
    const u32 end = result.physical_address + sizeof(UGeckoInstruction);
    if (!m_looked_at.empty() && m_looked_at.back().end == result.physical_address)
      m_looked_at.back().end = end;
    else
      m_looked_at.push_back({result.physical_address, end});

    const Effects e = is_system_call ? GetSystemCallEffects(true) : GetEffects(inst, info);
    live |= e.in & ~decided;
    decided |= e.in | e.out;
    address += 4;
    if (inst.OPCD != 16 && inst.OPCD != 18 && !IsReturn(inst))
    {
      returns.Update(inst, static_cast<u32>(e.out.regs & LIVE_GPRS));
      continue;
    }

    if (IsReturn(inst) && returns.IsLost())
      break;
    live_at_end = {};
    ReturnTracker returns_there = returns;
    if (!IsReturn(inst))
    {
      if (inst.LK)
      {
        UpdateReturns(&returns_there, inst, address - 4);
        returns.Update(inst, 0);
      }
      next[1] = FindCodeAhead(GetBranchTarget(inst, address - 4), returns_there);
    }
    else if (const std::optional<u32> return_address = returns_there.Return())
    {
      next[1] = FindCodeAhead(*return_address, returns_there);
    }
    else
    {
      live_at_end = LiveAfterReturn(address - 4);
      returned = LIVE_ALL & ~decided;
    }
    if (inst.OPCD != 18 && !IsUnconditional(inst))
      next[0] = FindCodeAhead(address, returns);
    break;
  }
  CodeAhead& code = m_code_ahead[index];
  code.is_read = true;
  code.next = next;
  code.decided = decided;
  code.live = live | (live_at_end & ~decided);
  code.returned = returned;
}

// Finds out what's needed after all of m_exits.
void JitArm11::LookAhead()
{
  for (const BlockExit& exit : m_exits)
    VisitCodeAhead(exit.code_ahead, m_changes);
  int instructions_left = m_is_hot ? LOOK_AHEAD_LIMIT_HOT : LOOK_AHEAD_LIMIT;
  for (size_t i = 0; i < m_waiting_code.size(); ++i)
  {
    const u16 index = m_waiting_code[i];
    m_code_ahead[index].is_waiting = false;
    if (!m_code_ahead[index].is_read)
      ReadCodeAhead(index, &instructions_left);
    const CodeAhead& code = m_code_ahead[index];
    const LiveSet undecided = code.undecided & ~code.decided;
    for (const u16 next : code.next)
    {
      if (next != NO_CODE)
        VisitCodeAhead(next, undecided);
    }
  }
  m_waiting_code.clear();

  bool is_done = false;
  while (!is_done)
  {
    is_done = true;
    for (size_t i = m_code_ahead.size(); i-- > 0;)
    {
      CodeAhead& code = m_code_ahead[i];
      LiveSet live = code.live;
      LiveSet returned = code.returned;
      for (const u16 next : code.next)
      {
        if (next == NO_CODE)
          continue;
        live |= m_code_ahead[next].live & ~code.decided;
        returned |= m_code_ahead[next].returned & ~code.decided;
      }
      is_done &= live == code.live && returned == code.returned;
      code.live = live;
      code.returned = returned;
    }
  }
}

JitArm11::LiveSet JitArm11::LiveAt(const BlockExit& exit) const
{
  if (IsDebuggingEnabled())
    return LIVE_ALL;
  const CodeAhead& code = m_code_ahead[exit.code_ahead];
  LiveSet live = code.live | (code.returned & exit.unused_loads) | (LIVE_ALL & ~m_changes);
  live.regs |= STEADY_GUEST_MASK;
  return live;
}

// What may be needed after the return instruction at address.
JitArm11::LiveSet JitArm11::LiveAfterReturn(u32 address)
{
  LiveSet live = m_live_after_return;
  if (const auto it = m_more_after_return.find(address); it != m_more_after_return.end())
    live |= it->second;
  m_undefined |= ~live;
  return live;
}

// --- The calling convention ---

// Called before a block is compiled, and so before its calls run.
void JitArm11::CheckCalls()
{
  m_calls.clear();
  m_code_reader.Clear();
  for (u32 i = 0; i < code_block.m_num_instructions; ++i)
  {
    const PPCAnalyst::CodeOp& op = m_code_buffer[i];
    if (!SetsLR(op.inst) || op.branchTo == op.address + 4)
      continue;
    m_calls.push_back(op.address);
    if (m_follows_convention && !IsDebuggingEnabled())
      CheckCall(op.inst, op.address);
  }
}

// Before a block is used again: other code may come after its calls now. If this returns false, the
// block may have been erased.
bool JitArm11::CheckCallsOf(const JitBlock& block)
{
  return !m_follows_convention || std::ranges::all_of(block.calls, [this](u32 call) {
    const u32 address = call & ~CALL_CHECKS;
    return CheckCall(m_code_reader.Read(address).hex, address);
  });
}

// For the call at address. Returns false if functions return more than what was known, which erases
// the blocks that leave it out.
bool JitArm11::CheckCall(UGeckoInstruction inst, u32 address)
{
  CheckedCall& checked_call = m_checked_calls[(address / 4) % m_checked_calls.size()];
  if (checked_call.address == address && checked_call.code_changes == m_code_changes)
    return true;
  const ReadsAfterCall all_reads =
      FindReads(address + 4, LIVE_ALL & ~m_live_after_return, CALL_CHECK_BRANCHES);
  LiveSet reads = all_reads.known | all_reads.interrupted;
  // (What's known to be needed after a return only ever gets more.)
  checked_call = {address, m_code_changes};
  if (reads.IsEmpty())
    return true;
  CompleteJob();
  bool is_news = false;
  std::optional<SimpleFunction> function;
  if (inst.OPCD == 16 || inst.OPCD == 18)
  {
    const u32 target = GetBranchTarget(inst, address);
    function = LookAtFunction(target);
    m_block_cache.WatchCode(target, FUNCTION_LIMIT * sizeof(UGeckoInstruction));
  }
  if (function)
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
    // An interrupt handler that calls a longer function can't expect that to keep any of these.
    reads = all_reads.known;
    m_live_after_return |= reads;
    is_news = !reads.IsEmpty();
  }
  if (!is_news)
    return true;
  const u32 num_erased = EraseBlocksThatLeaveOut(reads, function ? &*function : nullptr);
  NOTICE_LOG_FMT(DYNA_REC,
                 "JitArm11: the code after the call at {:08x} uses more than what functions "
                 "usually return ({:x} {:x}, {} function). {} blocks have left that out",
                 address, reads.regs, reads.fprs, function ? "this" : "any", num_erased);
  return false;
}

// Erases the blocks that leave out one of these registers where a function returns, or any function
// if it isn't given. Returns how many that were.
u32 JitArm11::EraseBlocksThatLeaveOut(const LiveSet& registers, const SimpleFunction* function)
{
  // (A block depends on all code that was looked at for it.)
  std::vector<u32> returns;
  if (function)
  {
    for (const u32 address : function->returns)
    {
      if (const auto translated = m_mmu.JitCache_TranslateAddress(address); translated.valid)
        returns.push_back(translated.address);
    }
  }
  const u32 mask = GetUndefinedMask(registers);
  return EraseBlocks([&](const JitBlock& block) {
    return (block.undefined_after_returns & mask) != 0 &&
           (!function || std::ranges::any_of(returns, [&block](u32 address) {
             return block.physical_addresses.contains(address);
           }));
  });
}

// Called when the interpreter has run a branch at address that was taken. If that was a call, the
// function's blocks may be there already.
void JitArm11::CheckInterpretedCall(u32 address)
{
  if (!m_follows_convention || LR(m_ppc_state) != address + 4)
    return;
  const CheckedCall& checked_call = m_checked_calls[(address / 4) % m_checked_calls.size()];
  if (checked_call.address == address && checked_call.code_changes == m_code_changes)
    return;
  m_code_reader.Clear();
  const UGeckoInstruction inst = m_code_reader.Read(address).hex;
  if (SetsLR(inst))
    CheckCall(inst, address);
}

// Which of these registers the code at address reads before it overwrites them, as far as a look at
// the next instructions tells. OnCodeChange() is called when that code changes.
JitArm11::ReadsAfterCall JitArm11::FindReads(u32 address, LiveSet registers, int branches,
                                             bool has_jumped)
{
  u32 start = address;  // of what's one after the other
  const auto watch_code = [&] {
    m_block_cache.WatchCode(start, address + sizeof(UGeckoInstruction) - start);
  };
  Common::ScopeGuard watch_rest([&] { watch_code(); });
  LiveSet reads;
  int limit = CALL_CHECK_LIMIT;
  for (int i = 0; i < limit && !registers.IsEmpty(); ++i)
  {
    const auto result = m_code_reader.Read(address);
    if (!result.valid)
      break;
    const UGeckoInstruction inst = result.hex;
    const GekkoOPInfo* const info = PPCTables::GetOpInfo(inst, address);
    // What was interrupted needs everything. (The call has loaded some of it: games have a function
    // that gives a thread its FPRs back.)
    if (IsReturnFromException(inst))
      return {reads, registers};
    // This is where the next function starts, so the call doesn't return.
    if (!has_jumped && IsStartOfStackFrame(inst))
      return {};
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
        const ReadsAfterCall there = FindReads(target, registers_there, branches - 1, true);
        const ReadsAfterCall next = FindReads(address + 4, registers, branches - 1, has_jumped);
        return {reads | there.known | next.known, there.interrupted | next.interrupted};
      }
      if (inst.LK)
        limit = std::min(limit, i + CALL_CHECK_LIMIT_IN_CALL);
      registers = registers_there;
      watch_code();
      start = address = target;
      has_jumped = true;
      continue;
    }
    address += 4;
  }
  return {reads, {}};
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
    const auto result = m_code_reader.Read(address);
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
    else if (IsReturnFromException(inst) && last_target <= address)
    {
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
