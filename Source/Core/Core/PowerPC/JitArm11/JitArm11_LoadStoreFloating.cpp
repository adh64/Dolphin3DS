// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Floating point and quantized loads and stores. Everything here must give the results of
// Interpreter_LoadStore.cpp and Interpreter_LoadStorePaired.cpp; what isn't handled returns false
// and runs through the interpreter instead.
//
// The VFP reads and writes memory itself where the address is known to be in RAM and a multiple
// of 4. Everything else goes by way of the ARM registers, like the integer loads and stores.

#include <algorithm>
#include <array>
#include <cstdlib>
#include <limits>
#include <utility>

#include "Common/CommonTypes.h"
#include "Common/Swap.h"
#include "Core/HW/GPFifo.h"
#include "Core/PowerPC/Gekko.h"
#include "Core/PowerPC/JitArm11/JitArm11.h"
#include "Core/PowerPC/JitArm11/JitArm11Offsets.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PPCAnalyst.h"
#include "Core/PowerPC/PowerPC.h"

using namespace Arm11Gen;
using namespace JitArm11Helpers;
using namespace JitArm11Offsets;

namespace
{
// After so many failed guesses at a GQR's value, an instruction goes through the interpreter.
constexpr u32 MAX_GQR_FAILURES = 4;
}  // namespace

// --- Addresses ---

// Uses R1.
JitArm11::HostAccess JitArm11::PrepareFloatAccess(const Address& address, FPSize size)
{
  // VLDR and VSTR reach 1020 bytes, which has to include the second one of two words.
  const s32 limit = size == FPSize::TwoWords ? 0x1FF : 0x3FF;
  HostAccess access;
  if (address.kind == Address::Kind::Base)
  {
    access.in_ram = true;
    access.aligned = address.aligned;
    access.base = address.reg;
    access.offset = address.offset;
    if (address.indexed)
    {
      access.base = R1;
      ADD(R1, address.reg, Op(address.index));
      return access;
    }
    LimitPlaceOffset(address, limit, &access.offset);
    if (access.aligned && (access.offset & 3) != 0)
    {
      access.base = R1;
      ADDI2R(R1, address.reg, static_cast<u32>(std::exchange(access.offset, 0)));
    }
    access.base = FoldOffset(access.base, &access.offset, limit, R1);
  }
  else if (address.kind == Address::Kind::Constant && CanUseFastMemory())
  {
    if (const u32 host = HostAddress(address.value); host != 0)
    {
      access.in_ram = true;
      access.aligned = (host & 3) == 0;
      access.offset = static_cast<s32>(host & static_cast<u32>(limit));
      MOVI2R(access.base, host - static_cast<u32>(access.offset));
    }
  }
  return access;
}

// --- Loads ---
//
// The first word in memory is the high half of a double, and the ps0 of a pair, which is in the
// high half of its D register, too.

// Calls the MMU for the address in R1.
void JitArm11::EmitFloatReadCall(FPSize size, u32 dreg, const KeptRegs& kept, std::optional<u32> pc)
{
  BeginCall(kept);
  if (pc)
    EmitPCForMessages(*pc);
  LDR(R0, PPC_REG, CTX_OFF(mmu));
  EmitTimedCall(size == FPSize::Word ? reinterpret_cast<const void*>(&ReadU32Helper) :
                                       reinterpret_cast<const void*>(&ReadU64Helper));
  EndCall(kept);
  if (size == FPSize::Word)
    VMOV_R_to_S(HalfReg(dreg, 0), R0);
  else
    VMOV_RR_to_D(dreg, R0, R1);
}

void JitArm11::EmitFloatLoad(const Address& address, FPSize size, u32 dreg)
{
  const HostAccess access = PrepareFloatAccess(address, size);
  if (access.in_ram)
    BeginAccess(address);
  if (access.in_ram && access.aligned)
  {
    if (size == FPSize::Word)
      VLDR_S(HalfReg(dreg, 0), access.base, access.offset);
    else
      VLDR_D(dreg, access.base, access.offset);
    EmitPrefetch(access.base, access.offset);
    return;
  }

  const auto load = [&](Reg base, s32 offset) {
    LDR(R2, base, offset);
    if (size == FPSize::Word)
    {
      VMOV_R_to_S(HalfReg(dreg, 0), R2);
      return;
    }
    LDR(R3, base, offset + 4);
    VMOV_RR_to_D(dreg, R3, R2);
  };
  if (access.in_ram)
  {
    load(access.base, access.offset);
    EmitPrefetch(access.base, access.offset);
    return;
  }

  if (address.kind == Address::Kind::Constant || !CanUseFastMemory())
  {
    if (address.kind == Address::Kind::Constant)
      MOVI2R(R1, address.value);
    else
      ADDI2R(R1, address.reg, static_cast<u32>(address.offset), R1);
    ForgetUnusedBases();
    ForgetUnusedFPRs();
    EmitFloatReadCall(size, dreg, GetKeptRegs());
    return;
  }

  const Reg guest_address = EmitPageLookup(address.reg, address.offset);
  CMP(R1, Operand2::Imm(NO_HOST_PAGE));
  const FixupBranch not_ram = B(CC_EQ);
  ADD(R1, R1, Op(guest_address));
  load(R1, 0);
  AddFarCode(not_ram, [this, guest_address, size, dreg, kept = GetKeptRegs(), pc = js.compilerPC,
                       done = MarkReturnPoint()] {
    MOV(R1, Op(guest_address));
    EmitFloatReadCall(size, dreg, kept, pc);
    B(done);
  });
}

// --- Stores ---

void JitArm11::EmitToSingle(u32 sreg, ToSingle conversion, bool bases)
{
  if (conversion == ToSingle::Round)
  {
    VMOV_RR_to_D(2, R0, R1);
    VCVT_S_from_D(sreg, 2);
    return;
  }
  // This keeps all VFP registers: the scratch ones may be in use.
  const KeptRegs all = {bases, 0, FIRST_KEPT_FPR};
  BeginCall(all);
  EmitCall(conversion == ToSingle::Truncate ?
               reinterpret_cast<const void*>(&ConvertToSingleHelper) :
               reinterpret_cast<const void*>(&ConvertToSingleFTZHelper));
  EndCall(all);
  VMOV_R_to_S(sreg, R0);
}

// Uses R0-R3 and d2.
u32 JitArm11::ReadSingleToStore(u32 fpr, u32 half, u32 scratch, ToSingle conversion)
{
  const FPForm form = GetForm(fpr);
  if (IsSingleForm(form) && (half == 0 || HasPS1(form)))
    return SingleReg(fpr, half);
  if (half == 1 || !IsDoubleOperand(fpr))
  {
    VLDR_S(scratch, PPC_REG, SingleOffset(fpr, half));
    return scratch;
  }
  if (form == FPForm::Double)
  {
    const u32 d = static_cast<u32>(m_regs.fpr_host[fpr]);
    if (conversion == ToSingle::Round)
    {
      VCVT_S_from_D(scratch, d);
      return scratch;
    }
    VMOV_D_to_RR(R0, R1, d);
    EmitToSingle(scratch, conversion, HaveBases(false));
    return scratch;
  }

  // From PowerPCState, whatever it is.
  const auto convert = [this, fpr, scratch, conversion, bases = HaveBases(false)] {
    LDR(R1, PPC_REG, PS0DoubleOffset(fpr));
    LDR(R0, PPC_REG, PS0DoubleOffset(fpr) + 4);
    EmitToSingle(scratch, conversion, bases);
  };
  if (UseFormat(m_regs, fpr) == FPFormat::Double)
  {
    convert();
    return scratch;
  }
  LDR(R3, PPC_REG, PPCSTATE_OFF(ps.doubles));
  VLDR_S(scratch, PPC_REG, SingleOffset(fpr, 0));
  TST(R3, Operand2::Imm(1U << fpr));
  const FixupBranch is_double = B(CC_NE);
  AddFarCode(is_double, [this, convert, done = MarkReturnPoint()] {
    convert();
    B(done);
  });
  return scratch;
}

JitArm11::FloatValue JitArm11::ReadPairToStore(u32 fpr, ToSingle conversion)
{
  const FPForm form = GetForm(fpr);
  if (form == FPForm::Duplicate)
    return {SingleReg(fpr), SingleReg(fpr)};
  constexpr u32 SCRATCH = 0;
  if (IsDoubleOperand(fpr))
  {
    // (Neither uses the other's register.)
    return {ReadSingleToStore(fpr, 0, HalfReg(SCRATCH, 0), conversion),
            ReadSingleToStore(fpr, 1, HalfReg(SCRATCH, 1), conversion)};
  }
  if (IsSingleForm(form) || NextFPRRead(fpr) != NEVER)
  {
    LoadPair(fpr);
    return {SingleReg(fpr, 0), SingleReg(fpr, 1)};
  }
  VLDR_D(SCRATCH, PPC_REG, SingleOffset(fpr, 0));
  return {HalfReg(SCRATCH, 0), HalfReg(SCRATCH, 1)};
}

// How a store writes a pair: at once if it's in one register.
JitArm11::FPSize JitArm11::SizeOfPair(const FloatValue& value)
{
  const u32 dreg = value.first / 2;
  return value.first == HalfReg(dreg, 0) && value.second == HalfReg(dreg, 1) ? FPSize::DoubleWord :
                                                                               FPSize::TwoWords;
}

// Uses R3.
u32 JitArm11::ReadDoubleToStore(u32 fpr)
{
  const FPForm form = GetForm(fpr);
  if (form == FPForm::Double)
    return static_cast<u32>(m_regs.fpr_host[fpr]);
  if (IsSingleForm(form))
    VCVT_D_from_S(0, SingleReg(fpr));
  else
    EmitLoadAnyAsDouble(m_regs, fpr, 0, 0);
  return 0;
}

// R2 = the first word that goes to memory, R3 = the second.
void JitArm11::EmitFloatToRegs(FPSize size, const FloatValue& value)
{
  if (size == FPSize::DoubleWord)
  {
    VMOV_D_to_RR(R3, R2, value.first / 2);
    return;
  }
  VMOV_S_to_R(R2, value.first);
  if (size == FPSize::TwoWords)
    VMOV_S_to_R(R3, value.second);
}

// Calls the MMU for the address in R1.
void JitArm11::EmitFloatWriteCall(FPSize size, const FloatValue& value, const KeptRegs& kept,
                                  std::optional<u32> pc)
{
  if (size == FPSize::Word)
  {
    MOV(R2, Op(R1));
    VMOV_S_to_R(R1, value.first);
  }
  else if (size == FPSize::TwoWords)
  {
    // The first word is the high one of the 64 bits.
    VMOV_S_to_R(R3, value.first);
    VMOV_S_to_R(R2, value.second);
  }
  else
  {
    VMOV_D_to_RR(R2, R3, value.first / 2);
  }
  BeginCall(kept);
  if (pc)
    EmitPCForMessages(*pc);
  LDR(R0, PPC_REG, CTX_OFF(mmu));
  EmitTimedCall(size == FPSize::Word ? reinterpret_cast<const void*>(&WriteU32Helper) :
                                       reinterpret_cast<const void*>(&WriteU64Helper));
  EndCall(kept);
}

// To the gather pipe. (The address may not be a multiple of 4, as the VFP needs it.)
void JitArm11::EmitFloatAppend(Reg pointer, FPSize size, const FloatValue& value)
{
  EmitFloatToRegs(size, value);
  STR(R2, pointer, 4, Indexing::Post);
  if (size != FPSize::Word)
    STR(R3, pointer, 4, Indexing::Post);
}

void JitArm11::EmitFloatStore(const Address& address, FPSize size, const FloatValue& value)
{
  const HostAccess access = PrepareFloatAccess(address, size);
  if (access.in_ram && access.aligned)
  {
    BeginAccess(address);
    if (size == FPSize::DoubleWord)
    {
      VSTR_D(value.first / 2, access.base, access.offset);
      return;
    }
    VSTR_S(value.first, access.base, access.offset);
    if (size == FPSize::TwoWords)
      VSTR_S(value.second, access.base, access.offset + 4);
    return;
  }

  // What EmitFloatToRegs left in R2 and R3.
  const auto store_words = [&](Reg base, s32 offset) {
    STR(R2, base, offset);
    if (size != FPSize::Word)
      STR(R3, base, offset + 4);
  };
  if (access.in_ram)
  {
    EmitFloatToRegs(size, value);
    BeginAccess(address);
    store_words(access.base, access.offset);
    return;
  }

  if (address.kind == Address::Kind::Constant && IsGatherPipe(address.value))
  {
    const Reg pointer = PrepareGatherPipeWrite();
    EmitFloatAppend(pointer, size, value);
    FinishGatherPipeWrite(pointer, size == FPSize::Word ? 4 : 8);
    return;
  }
  if (address.kind == Address::Kind::Constant || !CanUseFastMemory())
  {
    if (address.kind == Address::Kind::Constant)
      MOVI2R(R1, address.value);
    else
      ADDI2R(R1, address.reg, static_cast<u32>(address.offset), R1);
    ForgetUnusedBases();
    ForgetUnusedFPRs();
    EmitFloatWriteCall(size, value, GetKeptRegs());
    return;
  }

  const Reg guest_address = EmitPageLookup(address.reg, address.offset);
  CMP(R1, Operand2::Imm(NO_HOST_PAGE));
  const FixupBranch not_ram = B(CC_EQ);
  ADD(R1, R1, Op(guest_address));
  EmitFloatToRegs(size, value);
  store_words(R1, 0);
  AddFarCode(not_ram, [this, guest_address, size, value, kept = GetKeptRegs(), pc = js.compilerPC,
                       done = MarkReturnPoint()] {
    if (IsGatherPipe(GATHER_PIPE_ADDRESS))
    {
      SUB(R1, guest_address, Operand2::Imm(GATHER_PIPE_ADDRESS & 0xFFFF0000));
      CMP(R1, Operand2::Imm(GATHER_PIPE_ADDRESS & 0x0000FFFF));
      const FixupBranch other = B(CC_NE);
      const Reg pointer = EmitReadGatherPipePointer(kept.pipe_base, R1);
      EmitFloatAppend(pointer, size, value);
      FinishFarGatherPipeWrite(pointer, kept, done);
      SetJumpTarget(other);
    }
    MOV(R1, Op(guest_address));
    EmitFloatWriteCall(size, value, kept, pc);
    B(done);
  });
}

// --- Floating point instructions ---

bool JitArm11::CompileFloatLoadStore(UGeckoInstruction inst)
{
  if (bJITLoadStoreFloatingOff)
    return false;

  FPSize size = FPSize::Word;
  bool store = false;
  bool update = false;
  const bool indexed = inst.OPCD == 31;
  switch (indexed ? inst.SUBOP10 : inst.OPCD)
  {
  case 567:  // lfsux
  case 49:   // lfsu
    update = true;
    [[fallthrough]];
  case 535:  // lfsx
  case 48:   // lfs
    break;
  case 631:  // lfdux
  case 51:   // lfdu
    update = true;
    [[fallthrough]];
  case 599:  // lfdx
  case 50:   // lfd
    size = FPSize::DoubleWord;
    break;
  case 695:  // stfsux
  case 53:   // stfsu
    update = true;
    [[fallthrough]];
  case 663:  // stfsx
  case 52:   // stfs
  case 983:  // stfiwx
    store = true;
    break;
  case 759:  // stfdux
  case 55:   // stfdu
    update = true;
    [[fallthrough]];
  case 727:  // stfdx
  case 54:   // stfd
    size = FPSize::DoubleWord;
    store = true;
    break;
  default:
    return false;
  }
  if (update && inst.RA == 0)
    return false;

  if (m_info->target == Target::GatherPipe && !IsConstant(inst.RA))
    EmitGatherPipeGuard(inst, js.compilerPC);

  const auto get_address = [&] {
    return indexed ? GetIndexedAddress(inst.RA, inst.RB, update) :
                     GetAddress(inst.RA, inst.SIMM_16, update);
  };
  if (!store)
  {
    const u32 fd = inst.FD;
    if (size == FPSize::DoubleWord)
      KeepPS1(fd);
    const Address address = get_address();
    // A double that another block reads is most likely one that's restored here. That one expects
    // it to come back like it was: usually as a single.
    const bool to_memory = size == FPSize::DoubleWord && NextFPRRead(fd) == NEVER &&
                           IsFPRLive(LivePS0(fd)) && !m_info->loads_double;
    const u32 d = to_memory ? 0 : DestFPR(fd);
    EmitFloatLoad(address, size, d);
    if (!to_memory)
      FinishFPR(fd, d, size == FPSize::DoubleWord ? FPForm::Double : FormOfSingleResult(fd));
    if (update && !indexed)
      FinishUpdate(inst.RA, address);
    if (to_memory)
      FinishLoadedDouble(fd, d);
    return true;
  }

  FloatValue value;
  if (size == FPSize::DoubleWord || (indexed && inst.SUBOP10 == 983))
    value.first = ReadDoubleToStore(inst.FS) * 2;  // stfiwx stores the low word of the double
  else
    value.first = ReadSingleToStore(inst.FS, 0, 0, ToSingle::Truncate);
  const Address address = get_address();
  EmitFloatStore(address, size, value);
  if (update && !indexed)
    FinishUpdate(inst.RA, address);
  return true;
}

// --- Quantized loads and stores ---

int JitArm11::UsedGQR(UGeckoInstruction inst)
{
  switch (inst.OPCD)
  {
  case 56:  // psq_l
  case 57:  // psq_lu
  case 60:  // psq_st
  case 61:  // psq_stu
    return static_cast<int>(inst.I);
  case 4:
    switch (inst.SUBOP6)
    {
    case 6:   // psq_lx
    case 7:   // psq_stx
    case 38:  // psq_lux
    case 39:  // psq_stux
      return static_cast<int>(inst.Ix);
    }
    return -1;
  default:
    return -1;
  }
}

u32 JitArm11::WrittenGQRs(UGeckoInstruction inst)
{
  if (inst.OPCD != 31 || inst.SUBOP10 != 467)  // mtspr
    return 0;
  const u32 spr = GetSPR(inst);
  return spr >= SPR_GQR0 && spr < SPR_GQR0 + 8 ? 1U << (spr - SPR_GQR0) : 0;
}

bool JitArm11::PrepareGQR(u32 index, u32 pc)
{
  if (((m_gqr_checked >> index) & 1) != 0)
    return true;
  if (const auto it = m_gqr_failures.find(pc);
      it != m_gqr_failures.end() && it->second >= MAX_GQR_FAILURES)
  {
    return false;
  }
  // Programs set most GQRs up once, and the others to the same values over and over.
  const u32 value = m_ppc_state.spr[SPR_GQR0 + index];
  LDR(R2, PPC_REG, SPROffset(SPR_GQR0 + index));
  CMPI2R(R2, Common::swap32(value), R3);
  AddSpeculationExit(BranchToSlow(CC_NE), Speculation::GQR, pc);
  m_gqr_checked |= 1U << index;
  m_gqr_value[index] = value;
  return true;
}

// Integers of 8 or 16 bits, scaled by a power of 2.
void JitArm11::CompileQuantizedLoad(UGeckoInstruction inst, const Address& address, bool with_ps1,
                                    u32 type, u32 scale)
{
  const u32 bits = type == QUANTIZE_U8 || type == QUANTIZE_S8 ? 8 : 16;
  const bool is_signed = type == QUANTIZE_S8 || type == QUANTIZE_S16;
  const u32 fd = inst.FD;
  const bool wants_ps1 = IsFPRLive(LivePS1(fd));
  const u32 d = DestFPR(fd);

  if (!with_ps1)
  {
    EmitLoad(address, bits, is_signed, false, R2);
    if (bits == 8 && is_signed)
      SXTB(R2, R2);
  }
  else
  {
    // Both at once: the first one is in the high half.
    EmitLoad(address, bits * 2, false, false, R2);
    if (bits == 16)
    {
      if (is_signed)
        ASR(R3, R2, 16);
      else
        LSR(R3, R2, 16);
      if (is_signed)
        SXTH(R2, R2);
      else
        UXTH(R2, R2);
    }
    else if (is_signed)
    {
      SXTB_ROR(R3, R2, 8);
      SXTB(R2, R2);
    }
    else
    {
      LSR(R3, R2, 8);
      UXTB(R2, R2);
    }
  }

  const u32 count = with_ps1 && wants_ps1 ? 2 : 1;
  if (scale != 0)
    VLDR_S(0, PPC_REG, CTX_OFF(dequantize) + static_cast<s32>(scale * 4));
  if (count == 2)
    VMOV_RR_to_D(d, R2, R3);
  else
    VMOV_R_to_S(HalfReg(d, 0), with_ps1 ? R3 : R2);
  for (u32 half = 0; half < count; ++half)
    VCVT_S_from_S32(HalfReg(d, half), HalfReg(d, half));
  if (scale != 0)
  {
    for (u32 half = 0; half < count; ++half)
      VMUL_S(HalfReg(d, half), HalfReg(d, half), 0);
  }
  if (wants_ps1 && !with_ps1)
    VMOV_S(HalfReg(d, 1), ONE_REG);
  FinishFPR(fd, d, wants_ps1 ? FPForm::Pair : FPForm::Single);
}

bool JitArm11::CompilePairedLoadStore(UGeckoInstruction inst)
{
  // Without LSQE these raise a program exception: that's left to the interpreter. (Games set it
  // once, when they start.)
  if (bJITLoadStorePairedOff || !HID2(m_ppc_state).LSQE)
    return false;

  bool store = false;
  bool update = false;
  const bool indexed = inst.OPCD == 4;
  switch (indexed ? inst.SUBOP6 : inst.OPCD)
  {
  case 38:  // psq_lux
  case 57:  // psq_lu
    update = true;
    [[fallthrough]];
  case 6:   // psq_lx
  case 56:  // psq_l
    break;
  case 39:  // psq_stux
  case 61:  // psq_stu
    update = true;
    [[fallthrough]];
  case 7:   // psq_stx
  case 60:  // psq_st
    store = true;
    break;
  default:
    return false;
  }
  if (update && inst.RA == 0)
    return false;

  const u32 gqr_index = static_cast<u32>(UsedGQR(inst));
  if (!PrepareGQR(gqr_index, js.compilerPC))
    return false;
  const UGQR gqr(m_gqr_value[gqr_index]);
  const u32 type =
      store ? static_cast<u32>(gqr.st_type.Value()) : static_cast<u32>(gqr.ld_type.Value());
  const u32 scale = store ? gqr.st_scale : gqr.ld_scale;
  if (type != QUANTIZE_FLOAT && type < QUANTIZE_U8)
    return false;
  // 2^-32, which no program needs, isn't in the table.
  if (store && type != QUANTIZE_FLOAT && scale == 32)
    return false;

  if (m_info->target == Target::GatherPipe && !IsConstant(inst.RA))
    EmitGatherPipeGuard(inst, js.compilerPC);

  const bool with_ps1 = (indexed ? inst.Wx : inst.W) == 0;
  const auto get_address = [&] {
    return indexed ? GetIndexedAddress(inst.RA, inst.RB, update) :
                     GetAddress(inst.RA, inst.SIMM_12, update);
  };

  const auto finish_update = [&](const Address& address) {
    if (update && !indexed)
      FinishUpdate(inst.RA, address);
  };

  if (!store)
  {
    const Address address = get_address();
    if (type != QUANTIZE_FLOAT)
    {
      CompileQuantizedLoad(inst, address, with_ps1, type, scale);
      finish_update(address);
      return true;
    }
    const u32 fd = inst.FD;
    const bool wants_ps1 = IsFPRLive(LivePS1(fd));
    const u32 d = DestFPR(fd);
    EmitFloatLoad(address, with_ps1 && wants_ps1 ? FPSize::DoubleWord : FPSize::Word, d);
    if (wants_ps1 && !with_ps1)
      VMOV_S(HalfReg(d, 1), ONE_REG);
    FinishFPR(fd, d, wants_ps1 ? FPForm::Pair : FPForm::Single);
    finish_update(address);
    return true;
  }

  // (Integers are computed in here, too: this is the only register that one half of a pair may
  // already be in.)
  constexpr u32 SCRATCH = 0;
  const ToSingle conversion = type == QUANTIZE_FLOAT ? ToSingle::FlushToZero : ToSingle::Round;
  FloatValue value;
  if (with_ps1)
    value = ReadPairToStore(inst.FS, conversion);
  else
    value.first = ReadSingleToStore(inst.FS, 0, HalfReg(SCRATCH, 0), conversion);
  if (type == QUANTIZE_FLOAT)
  {
    const Address address = get_address();
    EmitFloatStore(address, with_ps1 ? SizeOfPair(value) : FPSize::Word, value);
    finish_update(address);
    return true;
  }

  // Integers: scaled, truncated and limited to their range.
  const u32 count = with_ps1 ? 2 : 1;
  const std::array<u32, 2> sources = {value.first, value.second};
  if (scale != 0)
    VLDR_S(4, PPC_REG, CTX_OFF(dequantize) + static_cast<s32>(((64 - scale) & 63) * 4));
  if (scale != 0)
  {
    for (u32 half = 0; half < count; ++half)
      VMUL_S(HalfReg(SCRATCH, half), sources[half], 4);
  }
  for (u32 half = 0; half < count; ++half)
  {
    const u32 result = HalfReg(SCRATCH, half);
    VCVTZ_S32_from_S(result, scale != 0 ? result : sources[half]);
  }
  const Address address = get_address();
  // R2 = the first one, R3 = the second.
  if (with_ps1)
    VMOV_D_to_RR(R3, R2, SCRATCH);
  else
    VMOV_S_to_R(R2, HalfReg(SCRATCH, 0));
  const u32 bits = type == QUANTIZE_U8 || type == QUANTIZE_S8 ? 8 : 16;
  const bool is_signed = type == QUANTIZE_S8 || type == QUANTIZE_S16;
  static constexpr std::array<Reg, 2> INTEGERS = {R2, R3};
  for (u32 half = 0; half < count; ++half)
  {
    if (is_signed)
      SSAT(INTEGERS[half], bits, INTEGERS[half]);
    else
      USAT(INTEGERS[half], bits, INTEGERS[half]);
  }
  if (with_ps1 && bits == 16)
  {
    PKHBT(R2, R3, R2, 16);
  }
  else if (with_ps1)
  {
    if (is_signed)
      UXTB(R3, R3);
    ORR(R2, R3, Operand2::Reg(R2, ST_LSL, 8));
  }
  StoreValue integer;
  integer.reg = R2;
  EmitStore(address, bits * count, integer);
  finish_update(address);
  return true;
}
