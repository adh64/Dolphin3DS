// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Skips calls of functions that only draw, while the game makes a frame that nobody will see.
// DrawCode::Skipper knows which ones.
//
// `bl` instructions that call such a function are compiled with a check in front of them. All calls
// through pointers go through the same few instructions, which look for the call in a table of the
// last ones.
//
// The calls that aren't skipped, such as those in frames that are shown, may have something new in
// them. So this has a look at what they call through pointers: if it's unknown, they can't be
// skipped any more.
//
// Some functions go through lists that other calls have prepared. They have a check of their own at
// their start, for calls that nobody knows about. If the list is missing, they return right away.

#include <algorithm>
#include <cstddef>
#include <optional>

#include "Common/CTR/CpuProfile.h"
#include "Common/CommonTypes.h"
#include "Common/Swap.h"
#include "Core/PowerPC/DrawCode/Skipper.h"
#include "Core/PowerPC/Gekko.h"
#include "Core/PowerPC/JitArm11/JitArm11.h"
#include "Core/PowerPC/JitArm11/JitArm11Offsets.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PowerPC.h"

using namespace Arm11Gen;
using namespace JitArm11Offsets;
using DrawCode::CallKind;
namespace CpuProfile = Common::CTR::CpuProfile;

namespace
{
constexpr u32 STACK_POINTER = 1;
// What addresses of instructions don't use.
constexpr u32 TAG_BITS = 3;
// No return address has this one.
constexpr u32 NO_TAG = 0xFFFFFFFF;
constexpr u32 CODE_LINE_SIZE = 32;
// Of a called function. DrawCode::GameKnowledge looks at these.
constexpr u32 WATCHED_LINES = 2;
// Programs run at these addresses in MEM1 and MEM2.
constexpr u32 CACHED_MEMORY = 0x80000000;

u32 CheckPointerCallHelper(JitArm11* jit, u32 function, u32 tag)
{
  return jit->CheckPointerCall(function, tag);
}
}  // namespace

// --- Generated code ---

// If other code comes to the place of this function, the block isn't right any more. Returns false
// if it isn't clear where that is.
bool JitArm11::DependOnFunction(u32 function)
{
  const auto line = m_mmu.JitCache_TranslateAddress(function & ~(CODE_LINE_SIZE - 1));
  if (!line.valid)
    return false;
  code_block.m_physical_addresses.insert(line.address,
                                         line.address + WATCHED_LINES * CODE_LINE_SIZE);
  return true;
}

// Comes before a call at the current instruction. Keeps nothing in r0-r3.
void JitArm11::EmitDrawCallCheck(u32 function, u32 return_address, u32 cycles)
{
  const CallKind kind = m_skipper.GetCallKind(return_address, function);
  if (!DrawCode::CanBeSkipped(kind) || !DependOnFunction(function))
    return;
  const u32 check = kind == CallKind::ThisPicture ? CHECKED_DRAW_CALL : OTHER_CHECKED_CALL;
  std::ranges::replace(m_calls, js.compilerPC, js.compilerPC | check);

  LDR(R0, PPC_REG, CTX_OFF(skipped_kinds));
  TST(R0, Operand2::Imm(GetMask(kind)));
  const SlowBranch skip = BranchToSlow(CC_NE);
  const Reg stack_pointer = ReadStateGuest(m_regs, STACK_POINTER, R1);
  LDR(R0, PPC_REG, CTX_OFF(outer_draw_call));
  CMP(stack_pointer, Op(R0));
  STR(stack_pointer, PPC_REG, CTX_OFF(outer_draw_call), CC_HS);
  AddFarCode(skip.branch,
             [this, regs = skip.regs, compares = m_compares, return_address, cycles]() mutable {
               EmitPendingCompares(compares, regs);
               SetConstant(&regs, GUEST_LR, return_address);
               EmitExit(regs, return_address, cycles, LIVE_ALL);
             });
}

// Comes before the first instruction of a function, wherever the block has got there from. Keeps
// nothing in r0-r3.
void JitArm11::EmitFunctionCheck(u32 function, u32 cycles)
{
  const std::optional<CallKind> kind = m_skipper.GetFunctionCheck(function);
  if (!kind || !DependOnFunction(function))
    return;
  LDR(R0, PPC_REG, CTX_OFF(skipped_kinds));
  TST(R0, Operand2::Imm(GetMask(*kind)));
  const SlowBranch skip = BranchToSlow(CC_NE);
  AddFarCode(skip.branch,
             [this, regs = skip.regs, compares = m_compares, function, cycles]() mutable {
               EmitPendingCompares(compares, regs);
               MOVI2R(R0, function);
               STR(R0, PPC_REG, CTX_OFF(unknown_call));
               BIC(R0, ReadStateGuest(regs, GUEST_LR, R0), Operand2::Imm(3));
               EmitIndirectExit(regs, cycles);
             });
}

// A call to R0. R1 = the tag of its return address, whose code is where the BL came from. All guest
// registers are in PowerPCState.
void JitArm11::GenerateCallDispatcher()
{
  constexpr Reg ENTRY_REG = R12;
  constexpr Reg KIND_REG = R2;

  m_dispatch_call = GetCodePtr();
  LDR(ENTRY_REG, PPC_REG, CTX_OFF(pointer_calls));
  CMP(ENTRY_REG, Operand2::Imm(0));
  const FixupBranch look_up = B(CC_NE);
  const u8* const run = GetCodePtr();
  PUSH((1U << 1) | (1U << LR));
  B(m_dispatch_r0);

  // See GetPointerCall().
  SetJumpTarget(look_up);
  static_assert(sizeof(PointerCall) == 16);
  EOR(R2, R0, Operand2::Reg(R1, ST_LSL, POINTER_CALL_TAG_SHIFT));
  LSL(R2, R2, 30 - POINTER_CALL_BITS);
  ADD(ENTRY_REG, ENTRY_REG, Operand2::Reg(R2, ST_LSR, 28 - POINTER_CALL_BITS));
  static_assert(offsetof(PointerCall, function) == 0 && offsetof(PointerCall, tag) == 4);
  LDRD(R2, ENTRY_REG);
  CMP(R3, Op(R1));
  CMP(R2, Op(R0), CC_EQ);
  const FixupBranch is_new = B(CC_NE);
  LDR(KIND_REG, ENTRY_REG, offsetof(PointerCall, kind));
  LDR(R3, PPC_REG, CTX_OFF(skipped_kinds));
  TST(KIND_REG, Op(R3));
  const FixupBranch is_skipped = B(CC_NE);
  LDR(R3, PPC_REG, CTX_OFF(outer_draw_call));
  LDR(R12, PPC_REG, GuestOffset(STACK_POINTER));
  CMP(R12, Op(R3));
  const FixupBranch is_part = B(CC_LO);
  CMP(KIND_REG, Operand2::Imm(GetMask(CallKind::Harmless)));
  STR(R12, PPC_REG, CTX_OFF(outer_draw_call), CC_LO);
  B(run);

  // Something unknown is only of interest in a call that could be skipped.
  SetJumpTarget(is_part);
  TST(KIND_REG, Operand2::Imm(GetMask(CallKind::Other)));
  B(run, CC_EQ);

  SetJumpTarget(is_new);
  constexpr u32 KEPT_REGS = (1U << 0) | (1U << 1) | (1U << 2) | (1U << LR);
  PUSH(KEPT_REGS);
  MOV(R2, Op(R1));
  MOV(R1, Op(R0));
  LDR(R0, PPC_REG, CTX_OFF(jit));
  SETEND(false);
  QuickCall(reinterpret_cast<const void*>(&CheckPointerCallHelper));
  SETEND(true);
  CMP(R0, Operand2::Imm(0));
  POP(KEPT_REGS);
  B(run, CC_EQ);

  SetJumpTarget(is_skipped);
  CMP(DOWNCOUNT_REG, Operand2::Imm(0));
  BX(LR, CC_GT);
  BIC(R0, R1, Operand2::Imm(TAG_BITS));
  B(m_dispatch_r0);
}

// --- What it asks ---

// Generated code finds the entry in the same way.
JitArm11::PointerCall& JitArm11::GetPointerCall(u32 function, u32 tag)
{
  const u32 hash = function ^ tag << POINTER_CALL_TAG_SHIFT;
  return m_pointer_calls[(hash >> 2) % m_pointer_calls.size()];
}

void JitArm11::ForgetPointerCalls()
{
  for (PointerCall& call : m_pointer_calls)
    call.tag = NO_TAG;
}

// There's other code now, or there will be.
void JitArm11::OnCodeChange(u32 address, u32 length)
{
  ++m_code_changes;
  // (If that's all of the memory, the same code is to be compiled in another way.)
  if (length != 0xFFFFFFFF)
    ForgetRuns(address, length);
  if (!m_skipper.IsOn())
    return;
  if (length > CODE_LINE_SIZE)
  {
    ForgetPointerCalls();
    return;
  }
  const auto is_in_code = [&](u32 other) { return other - address < length; };
  for (PointerCall& call : m_pointer_calls)
  {
    const u32 function = call.function;
    const u32 instruction = (call.tag & ~TAG_BITS) - sizeof(UGeckoInstruction);
    if (is_in_code(function) || is_in_code(function + CODE_LINE_SIZE) || is_in_code(instruction))
      call.tag = NO_TAG;
  }
}

// For a call that isn't in the table, or that may matter. Returns whether it's skipped.
bool JitArm11::CheckPointerCall(u32 function, u32 tag)
{
  const u32 return_address = tag & ~TAG_BITS;
  const CallKind kind = m_skipper.GetCallKind(return_address, function);
  m_block_cache.WatchCode(function, WATCHED_LINES * CODE_LINE_SIZE);
  m_block_cache.WatchCode(return_address - sizeof(UGeckoInstruction), sizeof(UGeckoInstruction));
  PointerCall& call = GetPointerCall(function, tag);
  call.function = function;
  call.tag = tag;
  call.kind = GetMask(kind);
  return CheckCall(kind, return_address, function, true);
}

// The program is about to run the instruction at pc. If that's a function that can't run now, this
// returns from it.
bool JitArm11::SkipFunction()
{
  const u32 function = m_ppc_state.pc;
  const std::optional<CallKind> kind = m_skipper.GetFunctionCheck(function);
  if (!kind || (m_context.skipped_kinds & GetMask(*kind)) == 0)
    return false;
  m_context.unknown_call = function;
  m_ppc_state.pc = m_ppc_state.npc = LR(m_ppc_state) & ~3;
  return true;
}

// The same for the interpreter, after a branch that was taken.
void JitArm11::CheckInterpretedDrawCall(u32 address)
{
  if (!m_skipper.IsOn())
    return;
  const u32 return_address = address + sizeof(UGeckoInstruction);
  if (LR(m_ppc_state) == return_address)
  {
    const UGeckoInstruction inst = m_mmu.TryReadInstruction(address).hex;
    const bool through_pointer = inst.OPCD == 19;
    const u32 function = m_ppc_state.pc;
    if ((through_pointer || inst.OPCD == 18) &&
        CheckCall(m_skipper.GetCallKind(return_address, function), return_address, function,
                  through_pointer))
    {
      m_ppc_state.pc = m_ppc_state.npc = return_address;
      return;
    }
  }
  // (This takes whoever is left for an unknown caller, so it comes last, as in generated code.)
  if (m_context.skipped_kinds != 0)
    SkipFunction();
}

bool JitArm11::CheckCall(CallKind kind, u32 return_address, u32 function, bool through_pointer)
{
  if ((m_context.skipped_kinds & GetMask(kind)) != 0)
    return true;

  const u32 stack_pointer = m_ppc_state.gpr[STACK_POINTER];
  const bool is_part = stack_pointer < m_context.outer_draw_call;
  if (DrawCode::CanBeSkipped(kind) && !is_part)
    m_context.outer_draw_call = stack_pointer;
  else if (kind == CallKind::Other && is_part && through_pointer && !IsInInterruptHandler())
    DoubtCallers(return_address, function);
  return false;
}

u32 JitArm11::ReadRam(u32 address) const
{
  const u32 host_address = HostAddress(address);
  return host_address != 0 ? Common::swap32(reinterpret_cast<const u8*>(host_address)) : 0;
}

// Handlers use the stack of the function that they have interrupted. Some of them switch interrupts
// on again, those for sound for example. But in Nintendo's operating system, a handler has its own
// place for the registers of the CPU then, instead of the thread's, which is in the thread's
// structure.
bool JitArm11::IsInInterruptHandler() const
{
  constexpr u32 OS_CURRENT_CONTEXT = 0x800000D4;
  constexpr u32 OS_CURRENT_THREAD = 0x800000E4;
  const u32 thread = ReadRam(OS_CURRENT_THREAD);
  return m_ppc_state.msr.EE == 0 || (thread != 0 && ReadRam(OS_CURRENT_CONTEXT) != thread);
}

// Nobody knows this function, which the game has called from the instruction before
// return_address. So all functions that are running now do more than what is known about them.
void JitArm11::DoubtCallers(u32 return_address, u32 function)
{
  constexpr u32 MAX_CALLERS = 100;
  bool matters = false;
  u32 frame = m_ppc_state.gpr[STACK_POINTER];
  u32 address = return_address - sizeof(UGeckoInstruction);
  for (u32 i = 0; i < MAX_CALLERS; ++i)
  {
    // Each function's part of the stack begins with the address of its caller's, and that's where
    // the function has left its return address.
    const u32 last_frame = frame;
    frame = ReadRam(last_frame);
    if (frame <= last_frame)
      break;
    return_address = ReadRam(frame + sizeof(u32));
    matters |= m_skipper.DoubtFunction(return_address, address, function);
    address = return_address - sizeof(UGeckoInstruction);
  }
  // The call that could be skipped has returned long ago.
  if (!matters)
    m_context.outer_draw_call = 0;
}

// --- The skipper ---

void JitArm11::UpdateSkipper()
{
  const CpuProfile::Scope learning(CpuProfile::Activity::Compile, LEARNING);
  if (!m_skipper.Update())
    return;
  ForgetPointerCalls();
  m_context.pointer_calls = m_skipper.IsOn() ? m_pointer_calls.data() : nullptr;
  m_context.outer_draw_call = 0;
}

void JitArm11::UpdateSkippedKinds()
{
  m_context.skipped_kinds = m_skipper.GetSkippedKinds();
  if (const u32 function = m_context.unknown_call; function != 0)
  {
    m_skipper.OnUnknownCall(function);
    m_context.unknown_call = 0;
  }
}

void JitArm11::OnFrameEnd()
{
  m_skipper.OnFrameEnd();
  m_context.skipped_kinds = m_skipper.GetSkippedKinds();
  m_context.outer_draw_call = 0;
}

bool JitArm11::HasFunctionCheck(const JitBlock& block) const
{
  return std::ranges::any_of(block.physical_addresses, [this](const auto& range) {
    return m_skipper.HasFunctionCheck(range.first | CACHED_MEMORY, range.second - range.first);
  });
}
