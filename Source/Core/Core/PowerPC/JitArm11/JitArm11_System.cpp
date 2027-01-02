// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// System registers, the condition register as a whole, the time base, system calls and returns from
// exceptions. Everything here must give exactly the results of Interpreter_SystemRegisters.cpp and
// Interpreter_Branch.cpp; what isn't handled returns false and runs through the interpreter
// instead.

#include <algorithm>
#include <array>
#include <cstddef>
#include <iterator>
#include <string>

#include <fmt/format.h>

#include "Common/CommonTypes.h"
#include "Common/Logging/Log.h"
#include "Common/Swap.h"
#include "Core/CoreTiming.h"
#include "Core/HLE/HLE.h"
#include "Core/HW/Memmap.h"
#include "Core/HW/SystemTimers.h"
#include "Core/PowerPC/ConditionRegister.h"
#include "Core/PowerPC/ExceptionHistory.h"
#include "Core/PowerPC/Gekko.h"
#include "Core/PowerPC/JitArm11/JitArm11.h"
#include "Core/PowerPC/JitArm11/JitArm11Offsets.h"
#include "Core/PowerPC/PPCAnalyst.h"
#include "Core/PowerPC/PPCTables.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/System.h"

using namespace Arm11Gen;
using namespace JitArm11Offsets;

namespace
{
constexpr u32 MSR_RI = 0x00000002;
constexpr u32 MSR_FP = 0x00002000;
constexpr u32 MSR_EE = 0x00008000;
constexpr u32 MSR_POW = 0x00040000;
// What an exception saves in SRR1, and rfi gets back from there. The other bits stay.
constexpr u32 MSR_SAVED_BITS = 0x87C0FFFF;

constexpr u32 HID0_ICFI = 0x00000800;
constexpr u32 HID0_DCE = 0x00004000;

constexpr u32 XER_SO = 1U << XER_SO_SHIFT;

// An offset that's too long for one instruction gets split here.
constexpr s32 MAX_LDR_OFFSET = 0xFFF;

// SPRs that are plain memory for mtspr: nothing happens when they change.
bool IsPlainSPRToWrite(u32 spr)
{
  return spr == SPR_SRR0 || spr == SPR_SRR1 || (spr >= SPR_SPRG0 && spr <= SPR_SPRG3) ||
         spr == SPR_DSISR || spr == SPR_DAR || (spr >= SPR_GQR0 && spr < SPR_GQR0 + 8) ||
         spr == SPR_DMAU;
}

// SPRs that mfspr just reads.
bool IsPlainSPRToRead(u32 spr)
{
  return IsPlainSPRToWrite(spr) || spr == SPR_HID0 || spr == SPR_HID1 || spr == SPR_HID2 ||
         spr == SPR_HID4 || spr == SPR_PVR || spr == SPR_L2CR || spr == SPR_DMAL ||
         (spr >= SPR_IBAT0U && spr <= SPR_DBAT3L) || spr == SPR_SDR;
}

// For what isn't BigEndian in PowerPCState: the same bits in a register that was loaded from there.
Operand2 SwappedImm(u32 value)
{
  return Operand2::Imm(Common::swap32(value));
}

// Called from generated code.
void MSRUpdatedHelper(PowerPC::PowerPCManager* power_pc)
{
  power_pc->MSRUpdated();
}
}  // namespace

// In user mode the interpreter raises an exception for most of these instructions. Games never
// leave supervisor mode, so generated code only checks when compiling.
bool JitArm11::IsSupervisorMode() const
{
  return m_guest.msr.PR == 0;
}

// --- Special purpose registers ---

bool JitArm11::CompileSystemRegister(UGeckoInstruction inst)
{
  const u32 spr = GetSPR(inst);
  const bool is_write = inst.SUBOP10 == 467;  // mtspr. The others are mfspr and mftb.
  if (spr == SPR_LR || spr == SPR_CTR)
  {
    const u32 guest = spr == SPR_LR ? GUEST_LR : GUEST_CTR;
    if (m_info->restores_return_address)
      FinishConstant(GUEST_LR, m_followed_calls[m_info->call].return_address);
    else
      CopyGuest(is_write ? guest : inst.RD, is_write ? inst.RD : guest);
    return true;
  }
  if (spr == SPR_XER)
    return is_write ? CompileWriteXER(inst) : CompileReadXER(inst);
  if (!is_write && (spr == SPR_TL || spr == SPR_TU))
    return CompileReadTimeBase(inst);
  if (!IsSupervisorMode())
    return false;
  if (!is_write)
  {
    if (!IsPlainSPRToRead(spr))
      return false;
    const Reg d = DestGuest(inst.RD, R0);
    EmitLoadSPR(d, spr);
    REV(d, d);
    FinishGuest(inst.RD, d);
    return true;
  }
  if (spr == SPR_HID0)
    return CompileWriteHID0(inst);
  if (!IsPlainSPRToWrite(spr))
    return false;
  REV(R3, ReadGuest(inst.RD, R0));
  STR(R3, PPC_REG, SPROffset(spr));
  if (spr >= SPR_GQR0 && spr < SPR_GQR0 + 8)
  {
    const u32 gqr = spr - SPR_GQR0;
    m_gqr_checked &= ~(1U << gqr);
    if (IsConstant(inst.RD))
    {
      m_gqr_checked |= 1U << gqr;
      m_gqr_value[gqr] = ConstantValue(inst.RD);
    }
  }
  return true;
}

// The value's bytes come in the other order.
void JitArm11::EmitLoadSPR(Reg dest, u32 spr)
{
  const s32 offset = SPROffset(spr);
  if (offset <= MAX_LDR_OFFSET)
  {
    LDR(dest, PPC_REG, offset);
    return;
  }
  ADD(dest, PPC_REG, Operand2::Imm(MAX_LDR_OFFSET + 1));
  LDR(dest, dest, offset - (MAX_LDR_OFFSET + 1));
}

// The far code for what generated code can't do: the interpreter runs the instruction, and the
// block is left.
void JitArm11::AddInterpreterExit(const SlowBranch& slow, AfterInterpreter after)
{
  AddFarCode(slow.branch,
             [this, regs = slow.regs, compares = m_compares, inst = js.op->inst,
              info = js.op->opinfo, pc = js.op->address, cycles = js.downcountAmount, after] {
               EmitPendingCompares(compares, regs);
               EmitExitStores(regs, LIVE_ALL);  // before the calls, which don't keep all registers
               StorePC(pc, pc + 4);
               EmitInterpreterCall(inst, info);
               if (after == AfterInterpreter::SetsSO)
                 EmitSummaryOverflowCall();
               EmitSubtractCycles(cycles);
               if (after == AfterInterpreter::Dispatch)
                 BL(m_dispatch_npc);
               else
                 EmitJumpWithAddress(pc + 4, m_exit_to_r0);
             });
}

bool JitArm11::CompileReadXER(UGeckoInstruction inst)
{
  const Reg d = DestGuest(inst.RD, R0);
  LDRH(R1, PPC_REG, PPCSTATE_OFF(xer_stringctrl));
  LDRB(R2, PPC_REG, PPCSTATE_OFF(xer_ca));
  LDRB(R3, PPC_REG, PPCSTATE_OFF(xer_so_ov));
  REV16(R1, R1);
  ORR(R1, R1, Operand2::Reg(R2, ST_LSL, XER_CA_SHIFT));
  ORR(d, R1, Operand2::Reg(R3, ST_LSL, XER_OV_SHIFT));
  FinishGuest(inst.RD, d);
  return true;
}

bool JitArm11::CompileWriteXER(UGeckoInstruction inst)
{
  const Reg value = ReadGuest(inst.RS, R0);
  if (!m_so_possible)
  {
    TST(value, Operand2::Imm(XER_SO));
    AddInterpreterExit(BranchToSlow(CC_NE), AfterInterpreter::SetsSO);
  }
  LSR(R1, value, XER_OV_SHIFT);
  STRB(R1, PPC_REG, PPCSTATE_OFF(xer_so_ov));
  LSR(R1, value, XER_CA_SHIFT);
  AND(R1, R1, Operand2::Imm(1));
  STRB(R1, PPC_REG, PPCSTATE_OFF(xer_ca));
  // The byte count and the byte to compare with: bits 0-6 and 8-15.
  BIC(R1, value, Operand2::Imm(0x80));
  REV16(R1, R1);
  STRH(R1, PPC_REG, PPCSTATE_OFF(xer_stringctrl));
  return true;
}

// Only turning the data cache on or off and resetting the instruction cache mean anything here.
bool JitArm11::CompileWriteHID0(UGeckoInstruction inst)
{
  constexpr s32 FIRST_OFFSET = MAX_LDR_OFFSET + 1;
  static_assert(SPROffset(SPR_HID0) >= FIRST_OFFSET);
  REV(R3, ReadGuest(inst.RS, R0));
  ADD(R2, PPC_REG, Operand2::Imm(FIRST_OFFSET));
  LDR(R1, R2, SPROffset(SPR_HID0) - FIRST_OFFSET);
  EOR(R1, R1, Op(R3));
  TST(R1, SwappedImm(HID0_DCE));
  TST(R3, SwappedImm(HID0_ICFI), CC_EQ);
  AddInterpreterExit(BranchToSlow(CC_NE), AfterInterpreter::Recheck);
  STR(R3, R2, SPROffset(SPR_HID0) - FIRST_OFFSET);
  return true;
}

// --- The machine state register ---

// Whether blocks may go on after an mtmsr that changes nothing but EE. CompileMtmsr mustn't refuse
// it then.
bool JitArm11::CanPassInterruptSwitches() const
{
  return !bJITOff && !bJITSystemRegistersOff && IsSupervisorMode();
}

bool JitArm11::CompileMfmsr(UGeckoInstruction inst)
{
  if (!IsSupervisorMode())
    return false;
  const Reg d = DestGuest(inst.RD, R0);
  LDR(d, PPC_REG, PPCSTATE_OFF(msr));
  REV(d, d);
  FinishGuest(inst.RD, d);
  return true;
}

// OSDisableInterrupts and OSRestoreInterrupts, called all the time, change nothing but EE.
void JitArm11::EmitInterruptSwitch(UGeckoInstruction inst)
{
  const u32 next_pc = js.op->address + 4;
  const u32 cycles = js.downcountAmount;
  const Reg value = ReadGuest(inst.RS, R0);
  REV(R3, value);
  STR(R3, PPC_REG, PPCSTATE_OFF(msr));
  if (js.op->turnsInterruptsOff)
    return;

  // With interrupts on, pending exceptions are taken here.
  TST(value, Operand2::Imm(MSR_EE));
  LDR(R2, PPC_REG, PPCSTATE_OFF(Exceptions), CC_NE);
  CMP(R2, Operand2::Imm(0), CC_NE);
  const SlowBranch pending = BranchToSlow(CC_NE);
  AddFarCode(pending.branch, [this, regs = pending.regs, compares = m_compares, next_pc, cycles] {
    EmitPendingCompares(compares, regs);
    EmitExceptionExit(regs, next_pc, cycles);
  });
}

bool JitArm11::CompileMtmsr(UGeckoInstruction inst)
{
  if (!js.op->canEndBlock)
  {
    EmitInterruptSwitch(inst);
    return true;
  }
  if (!IsSupervisorMode() || js.op->branchAction != PPCAnalyst::BranchAction::Normal)
    return false;

  const u32 next_pc = js.op->address + 4;
  const u32 cycles = js.downcountAmount;
  FlushRegs();
  const Reg value = ReadGuest(inst.RS, R0);
  LDR(R1, PPC_REG, PPCSTATE_OFF(msr));
  REV(R1, R1);
  EOR(R2, value, Op(R1));
  BIC(R2, R2, Operand2::Imm(MSR_EE | MSR_FP));
  BICS(R2, R2, Operand2::Imm(MSR_RI));
  AddInterpreterExit(BranchToSlow(CC_NE), AfterInterpreter::Dispatch);
  // With interrupts on, pending exceptions are taken here.
  LDR(R2, PPC_REG, PPCSTATE_OFF(Exceptions));
  TST(value, Operand2::Imm(MSR_EE));
  MOV(R2, Operand2::Imm(0), CC_EQ);
  CMP(R2, Operand2::Imm(0));
  AddInterpreterExit(BranchToSlow(CC_NE), AfterInterpreter::Dispatch);
  REV(R3, value);
  STR(R3, PPC_REG, PPCSTATE_OFF(msr));

  // The first floating point instruction of a thread turns the FPU on. The blocks after that are
  // compiled for other feature flags.
  TST(value, Operand2::Imm(MSR_FP));
  const SlowBranch switches_fpu = BranchToSlow(IsFPUOn() ? CC_EQ : CC_NE);
  AddFarCode(switches_fpu.branch, [this, regs = switches_fpu.regs, next_pc, cycles,
                                   flags = m_guest.feature_flags ^ FEATURE_FLAG_MSR_FP] {
    EmitExitStores(regs, LIVE_ALL);
    MOV(R0, Operand2::Imm(static_cast<u32>(flags)));
    STRB(R0, PPC_REG, PPCSTATE_OFF(feature_flags));
    EmitSubtractCycles(cycles);
    EmitDispatch(next_pc);
  });
  EmitExit(m_regs, next_pc, cycles, LIVE_ALL);
  m_block_ended = true;
  return true;
}

// --- Returns from exceptions ---

bool JitArm11::CompileRfi()
{
  if (!IsSupervisorMode())
    return false;
  EmitExitStores(m_regs, LIVE_ALL);
  EmitSubtractCycles(js.downcountAmount);
  MOVI2R(R0, js.op->address);
  BL(m_return_from_exception);
  m_block_ended = true;
  return true;
}

// Called with BL: R0 = the address of the rfi. All registers are in PowerPCState.
void JitArm11::GenerateReturnFromException()
{
  m_return_from_exception = GetCodePtr();

  // As in ExceptionHistory::Add. (What isn't BigEndian there isn't in PowerPCState either.)
  using PowerPC::ExceptionHistory;
  using Entry = ExceptionHistory::Entry;
  constexpr Reg HISTORY_REG = R12;
  LDR(HISTORY_REG, PPC_REG, CTX_OFF(exceptions));
  LDR(R3, HISTORY_REG, offsetof(ExceptionHistory, m_count));
  ADD(R1, R3, Operand2::Imm(1));
  STR(R1, HISTORY_REG, offsetof(ExceptionHistory, m_count));
  static_assert(offsetof(ExceptionHistory, m_entries) == 0 && sizeof(Entry) == 9 * sizeof(u32));
  AND(R3, R3, Operand2::Imm(ExceptionHistory::SIZE - 1));
  ADD(R3, R3, Operand2::Reg(R3, ST_LSL, 3));
  ADD(HISTORY_REG, HISTORY_REG, Operand2::Reg(R3, ST_LSL, 2));
  ORR(R0, R0, Operand2::Imm(ExceptionHistory::IS_RETURN));
  STR(R0, HISTORY_REG, offsetof(Entry, pc_and_kind));
  LDR(R0, PPC_REG, SPROffset(SPR_SRR0));
  LDR(R1, PPC_REG, SPROffset(SPR_SRR1));
  LDR(R2, PPC_REG, PPCSTATE_OFF(lr));
  STR(R0, HISTORY_REG, offsetof(Entry, srr0));
  STR(R1, HISTORY_REG, offsetof(Entry, srr1));
  STR(R2, HISTORY_REG, offsetof(Entry, lr));
  for (u32 i = 0; i < std::tuple_size_v<decltype(Entry::gprs)>; ++i)
  {
    LDR(R2, PPC_REG, GuestOffset(i));
    STR(R2, HISTORY_REG, static_cast<s32>(offsetof(Entry, gprs) + i * sizeof(u32)));
  }

  // The new MSR: the old one where SRR1 doesn't count.
  LDR(R0, PPC_REG, PPCSTATE_OFF(msr));
  MOVI2R(R2, Common::swap32(~MSR_SAVED_BITS));
  EOR(R0, R0, Op(R1));
  AND(R0, R0, Op(R2));
  EOR(R0, R0, Op(R1));
  BIC(R0, R0, SwappedImm(MSR_POW));
  STR(R0, PPC_REG, PPCSTATE_OFF(msr));

  // PowerPCManager::MSRUpdated. DR and IR are next to each other in both.
  static_assert(FEATURE_FLAG_MSR_DR == 1 && FEATURE_FLAG_MSR_IR == 2);
  constexpr u32 SWAPPED_DR_BIT = 28;
  LSR(R1, R0, SWAPPED_DR_BIT);
  AND(R1, R1, Operand2::Imm(FEATURE_FLAG_MSR_DR | FEATURE_FLAG_MSR_IR));
  TST(R0, SwappedImm(MSR_FP));
  ORR(R1, R1, Operand2::Imm(FEATURE_FLAG_MSR_FP), CC_NE);
  LDRB(R2, PPC_REG, PPCSTATE_OFF(feature_flags));
  LDRB(R3, PPC_REG, PPCSTATE_OFF(pagetable_update_pending));
  AND(R2, R2, Operand2::Imm(FEATURE_FLAG_PERFMON));
  ORR(R1, R1, Op(R2));
  STRB(R1, PPC_REG, PPCSTATE_OFF(feature_flags));
  // The page table changes once the address translation is on again.
  TST(R1, Operand2::Imm(FEATURE_FLAG_MSR_DR));
  CMP(R3, Operand2::Imm(0), CC_NE);
  const FixupBranch has_new_page_table = B(CC_NE);

  const u8* const go_on = GetCodePtr();
  LDR(R0, PPC_REG, SPROffset(SPR_SRR0));
  REV(R0, R0);
  B(m_dispatch_r0);

  SetJumpTarget(has_new_page_table);
  PUSH((1U << R3) | (1U << LR));
  LDR(R0, PPC_REG, CTX_OFF(power_pc));
  EmitTimedCall(reinterpret_cast<const void*>(&MSRUpdatedHelper));
  POP((1U << R3) | (1U << LR));
  B(go_on);
}

// --- System calls ---
//
// Games use these to wait for the data cache: the handler that all of them have, as it comes with
// the SDK, sets a bit of HID0 for a moment and returns. With that one, the block does what a call
// of it leaves behind, and goes on.

namespace
{
constexpr u32 SYSTEM_CALL_VECTOR = 0x00000C00;
constexpr std::array<u32, 7> SYSTEM_CALL_HANDLER = {
    0x7D30FAA6,  // mfspr r9, HID0
    0x612A0008,  // ori r10, r9, 8
    0x7D50FBA6,  // mtspr HID0, r10
    0x4C00012C,  // isync
    0x7C0004AC,  // sync
    0x7D30FBA6,  // mtspr HID0, r9
    0x4C000064,  // rfi
};
constexpr u32 HANDLER_REG = 9;
constexpr u32 HANDLER_REG_2 = 10;
constexpr u32 HANDLER_BIT = 8;
}  // namespace

bool JitArm11::HasUsualSystemCallHandler() const
{
  const u8* const code = m_system.GetMemory().GetRAM() + SYSTEM_CALL_VECTOR;
  for (size_t i = 0; i < SYSTEM_CALL_HANDLER.size(); ++i)
  {
    if (Common::swap32(code + i * sizeof(u32)) != SYSTEM_CALL_HANDLER[i])
      return false;
  }
  return HLE::GetHookByAddress(SYSTEM_CALL_VECTOR) == 0;
}

// Whether the block goes on after it or not: it has to be compiled again when the handler changes.
JitArm11::Effects JitArm11::GetSystemCallEffects(bool is_passed)
{
  m_looked_at.push_back(
      {SYSTEM_CALL_VECTOR, SYSTEM_CALL_VECTOR + static_cast<u32>(sizeof(SYSTEM_CALL_HANDLER))});
  Effects effects;
  if (is_passed)
    effects.out.regs = LiveGuest(HANDLER_REG) | LiveGuest(HANDLER_REG_2);
  return effects;
}

bool JitArm11::CompileSystemCall()
{
  if (js.op->canEndBlock)
    return false;
  for (const u32 instruction : SYSTEM_CALL_HANDLER)
    js.downcountAmount += PPCTables::GetOpInfo(instruction, SYSTEM_CALL_VECTOR)->num_cycles;

  // The MSR is as before then, but without POW.
  LDR(R1, PPC_REG, PPCSTATE_OFF(msr));
  MOVI2R(R2, Common::swap32(~MSR_SAVED_BITS));
  BIC(R3, R1, SwappedImm(MSR_POW));
  BIC(R1, R1, Op(R2));
  STR(R3, PPC_REG, PPCSTATE_OFF(msr));
  STR(R1, PPC_REG, SPROffset(SPR_SRR1));
  MOVI2R(R1, Common::swap32(js.op->address + 4));
  STR(R1, PPC_REG, SPROffset(SPR_SRR0));

  for (const u32 guest : {HANDLER_REG, HANDLER_REG_2})
  {
    if ((m_info->live_after.regs & LiveGuest(guest)) == 0)
      continue;
    const Reg d = DestGuest(guest, R0);
    EmitLoadSPR(d, SPR_HID0);
    REV(d, d);
    if (guest == HANDLER_REG_2)
      ORR(d, d, Operand2::Imm(HANDLER_BIT));
    FinishGuest(guest, d);
  }
  return true;
}

void JitArm11::LogSystemCallHandler() const
{
  if (HasUsualSystemCallHandler())
    return;
  std::string text;
  for (size_t i = 0; i < SYSTEM_CALL_HANDLER.size() + 1; ++i)
  {
    fmt::format_to(std::back_inserter(text), " {:08x}",
                   m_system.GetMemory().Read_U32(SYSTEM_CALL_VECTOR + i * sizeof(u32)));
  }
  NOTICE_LOG_FMT(DYNA_REC, "Profile: the handler for system calls isn't the usual one:{}", text);
}

// --- The time base ---
//
// It goes up by 1 every TIMER_RATIO ticks. PrepareToRun remembers what it is at some time that's
// not too long ago. The code adds the ticks since then, divided by multiplying with a rounded
// reciprocal.

namespace
{
constexpr u32 TIME_SHIFT = 35;
}

void JitArm11::InitTimeBase()
{
  const CoreTiming::Globals& timing = m_system.GetCoreTiming().GetGlobals();
  m_context.timing = &timing;
  // (This is exact for all 32-bit numbers.)
  constexpr u64 ONE = u64{1} << TIME_SHIFT;
  m_context.time_scale =
      static_cast<u32>((ONE + SystemTimers::TIMER_RATIO - 1) / SystemTimers::TIMER_RATIO);
  m_clock_factor = timing.last_OC_factor_inverted;
  SetTimeBase();
}

// As in SystemTimersManager::GetFakeTimeBase, for the start of the current slice.
void JitArm11::SetTimeBase()
{
  const CoreTiming::Globals& timing = m_system.GetCoreTiming().GetGlobals();
  m_time_base_start = {timing.fake_TB_start_ticks, timing.fake_TB_start_value};
  // If it was set in this slice, that's later than the slice's start.
  const u64 now = std::max(static_cast<u64>(timing.global_timer), timing.fake_TB_start_ticks);
  const u64 steps = (now - timing.fake_TB_start_ticks) / SystemTimers::TIMER_RATIO;
  const u64 value = timing.fake_TB_start_value + steps;
  m_known_ticks = timing.fake_TB_start_ticks + steps * SystemTimers::TIMER_RATIO;
  m_context.known_ticks = static_cast<u32>(m_known_ticks);
  m_context.known_time = {PowerPC::BigEndian<u32>(static_cast<u32>(value)),
                          PowerPC::BigEndian<u32>(static_cast<u32>(value >> 32))};
}

void JitArm11::UpdateTimeBase()
{
  const CoreTiming::Globals& timing = m_system.GetCoreTiming().GetGlobals();
  if (timing.last_OC_factor_inverted != m_clock_factor)
  {
    DropJob();
    m_clock_factor = timing.last_OC_factor_inverted;
    m_clear_requested = true;
  }
  // The code counts the ticks with 32 bits. This leaves more than enough for those until the next
  // time.
  constexpr u64 MAX_TICKS = u64{1} << 31;
  if (static_cast<u64>(timing.global_timer) - m_known_ticks >= MAX_TICKS ||
      m_time_base_start != std::pair(timing.fake_TB_start_ticks, timing.fake_TB_start_value))
  {
    SetTimeBase();
  }
}

// R2 and R3 = the time base (the low and the high word). TL and TU get it too, as in the
// interpreter. Changes R0 and R1.
void JitArm11::EmitReadTimeBase()
{
  using CoreTiming::Globals;
  LDR(R0, PPC_REG, CTX_OFF(timing));
  LDR(R1, PPC_REG, CTX_OFF(known_ticks));
  LDR(R2, R0, offsetof(Globals, global_timer));  // its low word
  LDR(R3, R0, offsetof(Globals, slice_length));
  ADD(R1, R1, Op(DOWNCOUNT_REG));
  REV(R2, R2);
  REV(R3, R3);
  SUB(R1, R2, Op(R1));
  LDR(R2, PPC_REG, CTX_OFF(time_scale));
  ADD(R1, R1, Op(R3));
  UMULL(R0, R1, R2, R1);
  LDR(R2, PPC_REG, CTX_OFF(known_time));
  LDR(R3, PPC_REG, CTX_OFF(known_time) + static_cast<s32>(sizeof(u32)));
  ADDS(R2, R2, Operand2::Reg(R1, ST_LSR, TIME_SHIFT - 32));
  ADC(R3, R3, Operand2::Imm(0));
  REV(R0, R2);
  REV(R1, R3);
  STR(R0, PPC_REG, SPROffset(SPR_TL));
  STR(R1, PPC_REG, SPROffset(SPR_TU));
}

bool JitArm11::CompileReadTimeBase(UGeckoInstruction inst)
{
  if (m_clock_factor != 1.0f)
    return false;
  const Reg d = DestGuest(inst.RD, R0);
  // Programs read TU, TL and TU again. That's all the same time: the cycles of a block are only
  // counted where it's left.
  if (GetCodePtr() != m_time_base_end || GetCodePtr() == m_return_point)
    EmitReadTimeBase();
  MOV(d, Op(GetSPR(inst) == SPR_TL ? R2 : R3));
  m_time_base_end = GetCodePtr();
  FinishGuest(inst.RD, d);
  return true;
}

// --- The condition register as a whole ---

// Called with BL: R0 = the CR as the program sees it. Changes R1 to R3 and R12.
void JitArm11::GenerateReadCR()
{
  m_read_cr = GetCodePtr();
  static_assert(CROffset(0) == 0);
  constexpr Reg FIELD_REG = R1;
  constexpr Reg END_REG = R12;
  MOV(FIELD_REG, Op(PPC_REG));
  ADD(END_REG, PPC_REG, Operand2::Imm(CROffset(8)));
  // For what the bits of a field mean, see ConditionRegister.h.
  const u8* const loop = GetCodePtr();
  LDRD(R2, FIELD_REG);
  ADD(FIELD_REG, FIELD_REG, Operand2::Imm(8));
  RSBS(R2, R2, Operand2::Imm(0));
  LSL(R0, R0, 4);
  ORR(R0, R0, Operand2::Imm(PowerPC::CR_EQ), CC_EQ);
  RSCS(R2, R3, Operand2::Imm(0));  // (0 - the whole value)
  ORR(R0, R0, Operand2::Imm(PowerPC::CR_GT), CC_LT);
  static_assert(PowerPC::CR_EMU_LT_BIT == PowerPC::CR_EMU_SO_BIT + 3);
  constexpr u32 SO_BIT = PowerPC::CR_EMU_SO_BIT - 32;
  AND(R3, R3, Operand2::Imm((PowerPC::CR_LT | PowerPC::CR_SO) << SO_BIT));
  ORR(R0, R0, Operand2::Reg(R3, ST_LSR, SO_BIT));
  CMP(FIELD_REG, Op(END_REG));
  B(loop, CC_NE);
  BX(LR);
}

bool JitArm11::CompileMfcr(UGeckoInstruction inst)
{
  const Reg d = DestGuest(inst.RD, R0);
  ForgetUnusedBases();
  KeptRegs kept = GetKeptRegs();
  kept.fpr_count = 0;  // (it's no C++)
  BeginCall(kept);
  BL(m_read_cr);
  EndCall(kept);
  if (d != R0)
    MOV(d, Op(R0));
  FinishGuest(inst.RD, d);
  return true;
}

bool JitArm11::CompileMtcrf(UGeckoInstruction inst)
{
  constexpr u32 MAX_FIELDS = 3;
  std::array<u32, MAX_FIELDS> fields;
  u32 count = 0;
  for (u32 field = 0; field < 8; ++field)
  {
    if ((inst.CRM & (0x80 >> field)) == 0 || (m_info->live_after.regs & LiveCR(field)) == 0)
      continue;
    if (count == MAX_FIELDS)
      return false;
    fields[count++] = field;
  }
  const Reg value = count != 0 ? ReadGuest(inst.RS, R0) : R0;
  for (u32 i = 0; i < count; ++i)
  {
    // R3 and R2 = what ConditionRegister::PPCToInternal makes of the four bits.
    MOVS(R1, Operand2::Reg(value, ST_LSL, fields[i] * 4 + 1));  // carry: LT, negative: GT
    MOV(R3, Operand2::Imm(CR_HIGH_NOT_ZERO));
    ORR(R3, R3, Operand2::Imm(CR_HIGH_LT), CC_HS);
    ORR(R3, R3, Operand2::Imm(CR_HIGH_NOT_GT), CC_PL);
    MOVS(R1, Operand2::Reg(R1, ST_LSL, 2));  // carry: EQ, negative: SO
    MOV(R2, Operand2::Imm(1));
    MOV(R2, Operand2::Imm(0), CC_HS);
    ORR(R3, R3, Operand2::Imm(CR_HIGH_SO), CC_MI);
    STRD(R2, PPC_REG, CROffset(fields[i]));
  }
  return true;
}

// A rlwinm that takes a single bit of what the mfcr before it would have read (see FindCRBitRead).
bool JitArm11::CompileReadCRBit(UGeckoInstruction inst)
{
  const Reg d = DestGuest(inst.RA, R0);
  EmitReadCRBit(static_cast<u32>(m_info->cr_bit), d);
  FinishResult(inst.RA, d, inst.Rc != 0);
  return true;
}
