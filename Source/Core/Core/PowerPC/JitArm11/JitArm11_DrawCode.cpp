// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Leaves out calls of functions that only draw, while the game makes a frame that nobody will see.
// DrawCode::Skipper knows which ones.
//
// `bl` instructions that call such a function are compiled with a check in front of them. All calls
// through pointers go through the same few instructions, which look for the call in a table of the
// last ones.
//
// While a frame is shown, all of them run. Then this has a look at what is called through pointers:
// if a function that is left out in other frames calls something unknown, it can't be left out any
// more.

#include <algorithm>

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
constexpr u32 KIND_BITS = 3;
constexpr u32 TAG_BITS = 3;
// No return address has this one.
constexpr u32 NO_TAG = 0xFFFFFFFF;
constexpr u32 CODE_LINE_SIZE = 32;
// Of a called function. DrawCode::GameKnowledge looks at these.
constexpr u32 WATCHED_LINES = 2;

u32 CheckPointerCallHelper(JitArm11* jit, u32 function, u32 tag)
{
  return jit->CheckPointerCall(function, tag);
}
}  // namespace

// --- Generated code ---

// Comes before a call at the current instruction. Keeps nothing in r0-r3.
void JitArm11::EmitDrawCallCheck(u32 function, u32 return_address, u32 cycles)
{
  if (m_skipper.GetCallKind(return_address, function) != CallKind::Skippable)
    return;
  // The answer is only right for this function.
  const auto line = m_mmu.JitCache_TranslateAddress(function & ~(CODE_LINE_SIZE - 1));
  if (!line.valid)
    return;
  code_block.m_physical_addresses.insert(line.address,
                                         line.address + WATCHED_LINES * CODE_LINE_SIZE);
  std::ranges::replace(m_calls, js.compilerPC, js.compilerPC | CHECKED_DRAW_CALL);

  static_assert(JitArm11Context::HIDDEN_FRAME == 0xFFFFFFFF);
  const Reg stack_pointer = ReadStateGuest(m_regs, STACK_POINTER, R1);
  LDR(R0, PPC_REG, CTX_OFF(outer_draw_call));
  CMP(stack_pointer, Op(R0));
  STR(stack_pointer, PPC_REG, CTX_OFF(outer_draw_call), CC_HS);
  CMN(R0, Operand2::Imm(1));
  const SlowBranch skip = BranchToSlow(CC_EQ);
  AddFarCode(skip.branch,
             [this, regs = skip.regs, compares = m_compares, return_address, cycles]() mutable {
               EmitPendingCompares(compares, regs);
               SetConstant(&regs, GUEST_LR, return_address);
               EmitExit(regs, return_address, cycles, LIVE_ALL);
             });
}

// A call to R0. R1 = the tag of its return address, whose code is where the BL came from. All guest
// registers are in PowerPCState.
void JitArm11::GenerateCallDispatcher()
{
  constexpr Reg ENTRY_REG = R12;
  constexpr Reg KIND_REG = R2;
  constexpr Reg OUTER_REG = R3;

  m_dispatch_call = GetCodePtr();
  LDR(ENTRY_REG, PPC_REG, CTX_OFF(pointer_calls));
  CMP(ENTRY_REG, Operand2::Imm(0));
  const FixupBranch look_up = B(CC_NE);
  const u8* const run = GetCodePtr();
  PUSH((1U << 1) | (1U << LR));
  B(m_dispatch_r0);

  // See GetPointerCall().
  SetJumpTarget(look_up);
  EOR(R2, R0, Operand2::Reg(R1, ST_LSL, POINTER_CALL_TAG_SHIFT));
  LSL(R2, R2, 30 - POINTER_CALL_BITS);
  ADD(ENTRY_REG, ENTRY_REG, Operand2::Reg(R2, ST_LSR, 29 - POINTER_CALL_BITS));
  LDRD(R2, ENTRY_REG);
  CMP(R3, Op(R1));
  const FixupBranch other_place = B(CC_NE);
  EOR(KIND_REG, KIND_REG, Op(R0));
  CMP(KIND_REG, Operand2::Imm(static_cast<u32>(CallKind::Harmless)));
  B(run, CC_EQ);
  CMP(KIND_REG, Operand2::Imm(static_cast<u32>(CallKind::Other)));
  const FixupBranch other_function = B(CC_HI);
  LDR(R12, PPC_REG, GuestOffset(STACK_POINTER));
  LDR(OUTER_REG, PPC_REG, CTX_OFF(outer_draw_call));
  const FixupBranch is_other = B(CC_EQ);

  // It can be skipped.
  static_assert(static_cast<u32>(CallKind::Skippable) < static_cast<u32>(CallKind::Other));
  CMP(R12, Op(OUTER_REG));
  STR(R12, PPC_REG, CTX_OFF(outer_draw_call), CC_HS);
  CMN(OUTER_REG, Operand2::Imm(1));
  B(run, CC_NE);
  const u8* const skip = GetCodePtr();
  CMP(DOWNCOUNT_REG, Operand2::Imm(0));
  BX(LR, CC_GT);
  BIC(R0, R1, Operand2::Imm(TAG_BITS));
  B(m_dispatch_r0);

  // It's only of interest in a call that could be skipped, but isn't.
  SetJumpTarget(is_other);
  CMP(R12, Op(OUTER_REG));
  CMN(OUTER_REG, Operand2::Imm(1), CC_LO);  // (sets the carry for HIDDEN_FRAME, and only then)
  B(run, CC_HS);

  SetJumpTarget(other_place);
  SetJumpTarget(other_function);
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
  B(skip);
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
    const u32 function = call.function_and_kind & ~KIND_BITS;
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
  call.function_and_kind = function | static_cast<u32>(kind);
  call.tag = tag;
  return CheckCall(kind, return_address, function, true);
}

// The same for the interpreter, after a branch that was taken.
void JitArm11::CheckInterpretedDrawCall(u32 address)
{
  const u32 return_address = address + sizeof(UGeckoInstruction);
  if (!m_skipper.IsOn() || LR(m_ppc_state) != return_address)
    return;
  const UGeckoInstruction inst = m_mmu.TryReadInstruction(address).hex;
  const bool through_pointer = inst.OPCD == 19;
  if (!through_pointer && inst.OPCD != 18)
    return;
  const u32 function = m_ppc_state.pc;
  if (CheckCall(m_skipper.GetCallKind(return_address, function), return_address, function,
                through_pointer))
  {
    m_ppc_state.pc = m_ppc_state.npc = return_address;
  }
}

bool JitArm11::CheckCall(CallKind kind, u32 return_address, u32 function, bool through_pointer)
{
  if (m_context.outer_draw_call == JitArm11Context::HIDDEN_FRAME)
    return kind == CallKind::Skippable;

  const u32 stack_pointer = m_ppc_state.gpr[STACK_POINTER];
  const bool is_part = stack_pointer < m_context.outer_draw_call;
  if (kind == CallKind::Skippable && !is_part)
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
  // Whatever it does, all functions run until the end of the frame.
  if (!m_skipper.Update())
    return;
  ForgetPointerCalls();
  m_context.pointer_calls = m_skipper.IsOn() ? m_pointer_calls.data() : nullptr;
  m_context.outer_draw_call = 0;
}

void JitArm11::OnFrameEnd()
{
  m_context.outer_draw_call = m_skipper.OnFrameEnd() ? JitArm11Context::HIDDEN_FRAME : 0;
}
