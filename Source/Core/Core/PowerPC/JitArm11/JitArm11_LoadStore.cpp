// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Integer loads and stores, and dcbz. Everything here must give exactly the results of
// Interpreter_LoadStore.cpp; what isn't handled returns false and runs through the interpreter
// instead.
//
// RAM is accessed directly. The host address is a constant away from the guest address, for code
// that's compiled for one part of the RAM; a base register that already has it (the base cache)
// saves that addition, too. Code that isn't looks at the host page table. Stores to the gather
// pipe, the CPU's way to send commands to the GPU, go right into its buffer. Everything else is a
// call to the MMU.

#include <array>
#include <bit>
#include <cstdlib>

#include "Common/CTR/CpuProfile.h"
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
using namespace JitArm11Offsets;

namespace
{
// For the profile.
class MemoryScope : public Common::CTR::CpuProfile::Scope
{
public:
  explicit MemoryScope(u32 address) : Scope(Common::CTR::CpuProfile::Activity::Memory, address) {}
};
}  // namespace

// The way through the MMU (named, so that tests can recognize calls to them).
namespace JitArm11Helpers
{
u32 ReadU8Helper(PowerPC::MMU* mmu, u32 address)
{
  const MemoryScope scope(address);
  return mmu->Read<u8>(address);
}
u32 ReadU16Helper(PowerPC::MMU* mmu, u32 address)
{
  const MemoryScope scope(address);
  return mmu->Read<u16>(address);
}
u32 ReadU32Helper(PowerPC::MMU* mmu, u32 address)
{
  const MemoryScope scope(address);
  return mmu->Read<u32>(address);
}
void WriteU8Helper(PowerPC::MMU* mmu, u32 value, u32 address)
{
  const MemoryScope scope(address);
  mmu->Write<u8>(value, address);
}
void WriteU16Helper(PowerPC::MMU* mmu, u32 value, u32 address)
{
  const MemoryScope scope(address);
  mmu->Write<u16>(value, address);
}
void WriteU32Helper(PowerPC::MMU* mmu, u32 value, u32 address)
{
  const MemoryScope scope(address);
  mmu->Write<u32>(value, address);
}
u64 ReadU64Helper(PowerPC::MMU* mmu, u32 address)
{
  const MemoryScope scope(address);
  return mmu->Read<u64>(address);
}
void WriteU64Helper(PowerPC::MMU* mmu, u32 address, u32 low, u32 high)
{
  const MemoryScope scope(address);
  mmu->Write<u64>((u64{high} << 32) | low, address);
}
}  // namespace JitArm11Helpers

using namespace JitArm11Helpers;

namespace
{
// The offsets that loads and stores can have: 12 bits for words and bytes, 8 for halfwords.
constexpr s32 OffsetLimit(u32 size)
{
  return size == 16 ? 0xFF : 0xFFF;
}
constexpr s32 MAX_VFP_OFFSET = 1020;

u32 SignExt16(u32 value)
{
  return static_cast<u32>(static_cast<s32>(static_cast<s16>(value)));
}

// The buffer of the gather pipe has room for many times 32 bytes, so its fill level doesn't have
// to be checked after every write.
constexpr u32 MAX_UNCHECKED_BYTES = GPFifo::GATHER_PIPE_EXTRA_SIZE / 4;

// The cached addresses of the RAM.
constexpr u32 MEM1_ADDRESS = 0x80000000;
constexpr u32 MEM2_ADDRESS = 0x90000000;
}  // namespace

// --- Addresses ---

bool JitArm11::CanUseFastMemory() const
{
  // The host page table follows the data BATs, which only apply with data translation on.
  return m_ppc_state.msr.DR && !m_ppc_state.m_enable_dcache && !jo.memcheck;
}

JitArm11::Target JitArm11::GetAccessArea(u32 guest)
{
  if (!CanUseFastMemory())
    return Target::Anywhere;
  if (const Target known = GetFacts(guest).area; IsRamArea(known))
    return known;
  // The host address may be there, but still wait for an access to find out if it's right.
  if (const int base = FindBase(guest); base >= 0 && IsRamArea(m_bases[base].area))
    return m_bases[base].area;
  return IsRamArea(m_info->target) ? m_info->target : Target::Anywhere;
}

bool JitArm11::EnsureAlignment(u32 guest, Address* address, bool trap)
{
  Facts facts = GetFacts(guest);
  if (!facts.aligned && !IsConstant(guest) && NeedsAlignment(js.op->inst))
  {
    if (trap)
    {
      address->trap = true;
    }
    else
    {
      TST(address->reg, Operand2::Imm(3));
      AddSpeculationExit(BranchToSlow(CC_NE), Speculation::Address, js.compilerPC);
    }
    facts.aligned = true;
    SetFacts(guest, facts);
  }
  return facts.aligned;
}

// (rA|0) + offset
JitArm11::Address JitArm11::GetAddress(u32 ra, s32 offset, bool update, bool may_trap)
{
  Address address;
  address.offset = offset;

  int base = -1;
  bool trap = false;
  const bool known = ra == 0 || IsConstant(ra);
  if (known)
  {
    address.kind = Address::Kind::Constant;
    address.value = (ra == 0 ? 0 : ConstantValue(ra)) + static_cast<u32>(offset);
    if (ra != 0 && CanUseFastMemory() && (FindBase(ra) >= 0 || m_info->base_uses > 2))
    {
      // Worth a register only for several accesses.
      const u32 host = HostAddress(ConstantValue(ra));
      if (host != 0 && HostAddress(address.value) == host + static_cast<u32>(offset))
        base = UseBase(ra, Target::Anywhere, false);
    }
  }
  else if (const Target area = GetAccessArea(ra); IsRamArea(area))
  {
    address.kind = Address::Kind::Base;
    address.reg = R1;
    trap = may_trap && CanTrap(area);
    const bool aligned = m_base_regions[m_info->base_region].aligned;
    base = FindBase(ra);
    if (base < 0)
    {
      base = UseBase(ra, area, trap);
      if (base < 0)
        EmitBaseLookup(R1, ra, area, aligned, js.compilerPC, trap);
    }
    else if (!trap && GetFacts(ra).area != area)
    {
      EmitRamCheck(ReadGuest(ra, R0), area, aligned, js.compilerPC);
      SetFacts(ra, {area, aligned || GetFacts(ra).aligned});
    }
    if (const Facts facts = GetFacts(ra); facts.area != area)
    {
      address.trap = true;
      SetFacts(ra, {area, facts.aligned});
    }
  }
  if (base >= 0)
  {
    address.kind = Address::Kind::Base;
    address.reg = BASE_REGS[base];
    address.writeback = update && (m_bases[base].pinned || NextBaseUse(ra) != NEVER);
  }
  if (address.kind == Address::Kind::Base)
    address.aligned = (offset & 3) == 0 && EnsureAlignment(ra, &address, trap);

  if (address.kind == Address::Kind::General)
  {
    address.reg = ReadGuest(ra, R0);
    if (update)
    {
      const Reg d = DestGuest(ra, R0);
      ADDI2R(d, address.reg, static_cast<u32>(offset), R3);
      FinishGuest(ra, d);
      address.reg = d;
      address.offset = 0;
    }
  }
  return address;
}

void JitArm11::FinishUpdate(u32 ra, const Address& address)
{
  if (address.kind == Address::Kind::General)
    return;
  if (IsConstant(ra))
  {
    FinishConstant(ra, address.value, address.writeback);
    return;
  }
  const u32 offset = static_cast<u32>(address.offset);
  const Facts facts = MoveFacts(GetFacts(ra), offset);
  const Reg a = ReadGuest(ra, R0);
  const Reg d = DestGuest(ra, R0);
  ADDI2R(d, a, offset, R3);
  FinishGuest(ra, d, address.writeback);
  SetFacts(ra, facts);
}

JitArm11::Address JitArm11::GetGuestAddress(u32 ra, u32 rb)
{
  Address address;
  const bool a_known = ra == 0 || IsConstant(ra);
  const u32 a_value = ra != 0 && a_known ? ConstantValue(ra) : 0;
  if (a_known && IsConstant(rb))
  {
    address.kind = Address::Kind::Constant;
    address.value = a_value + ConstantValue(rb);
    return address;
  }
  address.reg = ReadGuest(a_known ? rb : ra, R0);
  if (!a_known || a_value != 0)
  {
    ADD(R0, address.reg, ReadOperand(a_known ? ra : rb, R1));
    address.reg = R0;
  }
  return address;
}

// (rA|0) + rB, for an access that finds out itself whether that's in RAM. Neither is known to be 0,
// and at most one is known.
JitArm11::Address JitArm11::GetTrappingIndexedAddress(u32 ra, u32 rb)
{
  const Target area = m_info->target;
  Address address;
  address.kind = Address::Kind::Base;
  address.trap = true;
  address.aligned = NeedsAlignment(js.op->inst) || (GetFacts(ra).aligned && GetFacts(rb).aligned);

  // The host address for one of them, plus the other one.
  const auto has_base = [this, area](u32 guest) {
    const int base = FindBase(guest);
    return base >= 0 && m_bases[base].area == area;
  };
  u32 guest = rb;
  u32 index = ra;
  if (has_base(ra) || (IsConstant(rb) && !has_base(rb)))
    std::swap(guest, index);
  const bool is_host = has_base(guest);
  const Reg reg = is_host ? BASE_REGS[FindBase(guest)] : ReadGuest(guest, R1);
  const u32 distance = is_host ? 0 : GetRamArea(area).host_offset;
  if (IsConstant(index) && (m_regs.loaded & LiveGuest(index)) == 0 && NextRead(index) == NEVER)
  {
    address.reg = R1;
    ADDI2R(R1, reg, distance + ConstantValue(index), R3);
    return address;
  }
  address.reg = reg;
  if (!is_host)
  {
    address.reg = R1;
    ADDI2R(R1, reg, distance, R3);
  }
  address.indexed = true;
  address.index = ReadGuest(index, R0);
  return address;
}

// (rA|0) + rB
JitArm11::Address JitArm11::GetIndexedAddress(u32 ra, u32 rb, bool update)
{
  if (!update && !IsConstant(rb))
  {
    // One register alone may have a host address, or be known to point somewhere.
    if (ra == 0 || (IsConstant(ra) && ConstantValue(ra) == 0))
      return GetAddress(rb, 0, false);
  }
  Address address;
  const bool known = IsConstant(rb) && (ra == 0 || IsConstant(ra));
  if (!update && !known && ra != 0 && CanUseFastMemory() && CanTrap(m_info->target))
    return GetTrappingIndexedAddress(ra, rb);

  const bool is_aligned = (ra == 0 || GetFacts(ra).aligned) && GetFacts(rb).aligned;
  address = GetGuestAddress(ra, rb);
  if (address.kind == Address::Kind::Constant)
  {
    if (update)
      FinishConstant(ra, address.value);
    return address;
  }

  if (CanUseFastMemory() && IsRamArea(m_info->target))
  {
    const bool needs_check = !is_aligned && NeedsAlignment(js.op->inst);
    EmitRamCheck(address.reg, m_info->target, needs_check, js.compilerPC);
    EmitCheckedHostAddress(R1, address.reg, m_info->target);
    if (update)
    {
      DestGuest(ra, R0);
      FinishGuest(ra, address.reg);
      SetFacts(ra, {m_info->target, is_aligned || needs_check});
    }
    address.kind = Address::Kind::Base;
    address.reg = R1;
    address.aligned = is_aligned || needs_check;
  }
  else if (update)
  {
    const Reg d = DestGuest(ra, R0);
    FinishGuest(ra, address.reg);
    address.reg = d;
  }
  return address;
}

// Splits an offset that's too big for a load or store: returns the register to use with what's left
// of it.
Reg JitArm11::FoldOffset(Reg base, s32* offset, s32 limit, Reg scratch)
{
  const u32 magnitude = static_cast<u32>(std::abs(*offset));
  const u32 high = magnitude & ~static_cast<u32>(limit);
  if (high == 0)
    return base;
  if (*offset < 0)
    SUB(scratch, base, Operand2::Imm(high));
  else
    ADD(scratch, base, Operand2::Imm(high));
  const s32 low = static_cast<s32>(magnitude - high);
  *offset = *offset < 0 ? -low : low;
  return scratch;
}

// For an access through the base cache: moves the base register if the instruction does. Returns
// whether the access should do that itself (pre-indexed).
bool JitArm11::PrepareBaseAccess(Reg* base, s32* offset, u32 size, bool writeback)
{
  const s32 limit = OffsetLimit(size);
  if (!writeback)
  {
    *base = FoldOffset(*base, offset, limit, R1);
    return false;
  }
  if (*offset != 0 && std::abs(*offset) <= limit)
    return true;
  if (*offset != 0)
    ADDI2R(*base, *base, static_cast<u32>(*offset), R1);
  *offset = 0;
  return false;
}

// First part of an access to an address that isn't known to be in RAM: R1 = (host address) - (guest
// address), or 0. Returns the register with the guest address: reg, or R0. Uses R3.
Reg JitArm11::EmitPageLookup(Reg reg, s32 offset)
{
  LDR(R3, PPC_REG, CTX_OFF(host_page_table));
  LSR(R1, reg, PowerPC::BAT_INDEX_SHIFT);
  LDR(R1, R3, R1, 2);
  if (offset == 0)
    return reg;
  ADDI2R(R0, reg, static_cast<u32>(offset), R3);
  return R0;
}

// --- Loads ---

// Calls the MMU for the address in R1.
void JitArm11::EmitReadCall(u32 size, bool sign_extend, bool byte_reverse, Reg dest,
                            const KeptRegs& kept, std::optional<u32> pc)
{
  BeginCall(kept);
  if (pc)
    EmitPCForMessages(*pc);
  LDR(R0, PPC_REG, CTX_OFF(mmu));
  EmitTimedCall(size == 8  ? reinterpret_cast<const void*>(&ReadU8Helper) :
                size == 16 ? reinterpret_cast<const void*>(&ReadU16Helper) :
                             reinterpret_cast<const void*>(&ReadU32Helper));
  EndCall(kept);
  if (size == 32 && byte_reverse)
    REV(dest, R0);
  else if (size == 16 && byte_reverse)
    REV16(dest, R0);
  else if (size == 16 && sign_extend)
    SXTH(dest, R0);
  else if (dest != R0)
    MOV(dest, Op(R0));
}

void JitArm11::EmitLoad(const Address& address, u32 size, bool sign_extend, bool byte_reverse,
                        Reg dest)
{
  // offset: a constant or a register
  const auto load = [&](Reg base, auto offset) {
    if (size == 32)
      LDR(dest, base, offset);
    else if (size == 16 && sign_extend)
      LDRSH(dest, base, offset);
    else if (size == 16)
      LDRH(dest, base, offset);
    else
      LDRB(dest, base, offset);
  };
  const auto finish = [&] {
    if (byte_reverse && size == 32)
      REV(dest, dest);
    else if (byte_reverse)
      REV16(dest, dest);
  };

  if (address.kind == Address::Kind::Base)
  {
    Reg base = address.reg;
    s32 offset = address.offset;
    const bool moves = PrepareBaseAccess(&base, &offset, size, address.writeback);
    BeginAccess(address);
    if (address.indexed)
      load(base, address.index);
    else if (!moves)
      load(base, offset);
    else if (size == 32)
      LDR_Pre(dest, base, offset);
    else if (size == 16 && sign_extend)
      LDRSH_Pre(dest, base, offset);
    else if (size == 16)
      LDRH_Pre(dest, base, offset);
    else
      LDRB_Pre(dest, base, offset);
    if (dest != base && !address.indexed)
      EmitPrefetch(base, moves ? 0 : offset);
    finish();
    return;
  }

  if (address.kind == Address::Kind::Constant)
  {
    if (const u32 host = CanUseFastMemory() ? HostAddress(address.value) : 0; host != 0)
    {
      const u32 low = host & static_cast<u32>(OffsetLimit(size));
      MOVI2R(R1, host - low);
      load(R1, static_cast<s32>(low));
      finish();
      return;
    }
    // A hardware register.
    MOVI2R(R1, address.value);
    ForgetUnusedBases();
    ForgetUnusedFPRs();
    EmitReadCall(size, sign_extend, byte_reverse, dest, GetKeptRegs());
    return;
  }

  if (!CanUseFastMemory())
  {
    ADDI2R(R1, address.reg, static_cast<u32>(address.offset), R1);
    ForgetUnusedBases();
    ForgetUnusedFPRs();
    EmitReadCall(size, sign_extend, byte_reverse, dest, GetKeptRegs());
    return;
  }

  const Reg guest_address = EmitPageLookup(address.reg, address.offset);
  CMP(R1, Operand2::Imm(0));
  const FixupBranch not_ram = B(CC_EQ);
  load(R1, guest_address);
  finish();
  AddFarCode(not_ram, [this, guest_address, size, sign_extend, byte_reverse, dest,
                       kept = GetKeptRegs(), pc = js.compilerPC, done = MarkReturnPoint()] {
    MOV(R1, Op(guest_address));
    EmitReadCall(size, sign_extend, byte_reverse, dest, kept, pc);
    B(done);
  });
}

// --- Stores ---

// The value of the guest register, for a store. If it's not in a cache register, that takes R2.
JitArm11::StoreValue JitArm11::ReadStoreValue(u32 guest, u32 size, bool byte_reverse)
{
  StoreValue value;
  value.byte_reverse = byte_reverse;
  if (IsConstant(guest) && (m_regs.loaded & LiveGuest(guest)) == 0)
  {
    const u32 known = ConstantValue(guest);
    value.is_known = true;
    value.known = !byte_reverse ? known :
                  size == 32    ? Common::swap32(known) :
                                  (known & 0xFFFF0000) | Common::swap16(static_cast<u16>(known));
    return value;
  }
  value.reg = ReadGuest(guest, R2);
  return value;
}

// The register to store. Constants and what has to be reversed take R3.
Reg JitArm11::EmitStoreOperand(const StoreValue& value, u32 size)
{
  if (!value.is_known)
  {
    if (!value.byte_reverse)
      return value.reg;
    if (size == 32)
      REV(R3, value.reg);
    else
      REV16(R3, value.reg);
    return R3;
  }

  // Only the lowest bits matter. Small negative numbers are easier to get with the rest set.
  u32 known = value.known;
  if (size == 16)
    known = IsOneInstruction(known & 0xFFFF) ? known & 0xFFFF : SignExt16(known);
  else if (size == 8)
    known &= 0xFF;
  // The store before this one may have left the same in R3.
  if (m_stored_constant_end != GetCodePtr() || m_return_point == GetCodePtr() ||
      m_stored_constant != known)
  {
    MOVI2R(R3, known);
  }
  m_stored_constant = known;
  return R3;
}

// Calls the MMU for the address in R3.
void JitArm11::EmitWriteCall(const StoreValue& value, u32 size, const KeptRegs& kept,
                             std::optional<u32> pc)
{
  // For halfwords and bytes the MMU gets the whole register too: writes to uncached memory leave
  // more of it there.
  if (value.is_known)
  {
    MOVI2R(R1, value.known);
  }
  else if (!value.byte_reverse)
  {
    MOV(R1, Op(value.reg));
  }
  else if (size == 32)
  {
    REV(R1, value.reg);
  }
  else
  {
    REV16(R1, value.reg);
    PKHBT(R1, R1, value.reg, 0);
  }
  MOV(R2, Op(R3));
  BeginCall(kept);
  if (pc)
    EmitPCForMessages(*pc);
  LDR(R0, PPC_REG, CTX_OFF(mmu));
  EmitTimedCall(size == 8  ? reinterpret_cast<const void*>(&WriteU8Helper) :
                size == 16 ? reinterpret_cast<const void*>(&WriteU16Helper) :
                             reinterpret_cast<const void*>(&WriteU32Helper));
  EndCall(kept);
}

void JitArm11::EmitStore(const Address& address, u32 size, const StoreValue& value)
{
  // offset: a constant or a register
  const auto store = [&](Reg reg, Reg base, auto offset) {
    if (size == 32)
      STR(reg, base, offset);
    else if (size == 16)
      STRH(reg, base, offset);
    else
      STRB(reg, base, offset);
  };

  if (address.kind == Address::Kind::Base)
  {
    const Reg reg = EmitStoreOperand(value, size);
    Reg base = address.reg;
    s32 offset = address.offset;
    const bool moves = PrepareBaseAccess(&base, &offset, size, address.writeback);
    BeginAccess(address);
    if (address.indexed)
      store(reg, base, address.index);
    else if (!moves)
      store(reg, base, offset);
    else if (size == 32)
      STR_Pre(reg, base, offset);
    else if (size == 16)
      STRH_Pre(reg, base, offset);
    else
      STRB_Pre(reg, base, offset);
    m_stored_constant_end = value.is_known ? GetCodePtr() : nullptr;
    return;
  }

  if (address.kind == Address::Kind::Constant)
  {
    if (const u32 host = CanUseFastMemory() ? HostAddress(address.value) : 0; host != 0)
    {
      const Reg reg = EmitStoreOperand(value, size);
      const u32 low = host & static_cast<u32>(OffsetLimit(size));
      MOVI2R(R1, host - low);
      store(reg, R1, static_cast<s32>(low));
      m_stored_constant_end = value.is_known ? GetCodePtr() : nullptr;
      return;
    }
    if (IsGatherPipe(address.value))
    {
      const Reg pointer = PrepareGatherPipeWrite();
      EmitAppend(pointer, value, size);
      FinishGatherPipeWrite(pointer, size / 8);
      return;
    }
    // A hardware register.
    ForgetUnusedBases();
    ForgetUnusedFPRs();
    MOVI2R(R3, address.value);
    EmitWriteCall(value, size, GetKeptRegs());
    return;
  }

  if (!CanUseFastMemory())
  {
    ForgetUnusedBases();
    ForgetUnusedFPRs();
    ADDI2R(R3, address.reg, static_cast<u32>(address.offset), R3);
    EmitWriteCall(value, size, GetKeptRegs());
    return;
  }

  const Reg guest_address = EmitPageLookup(address.reg, address.offset);
  const Reg reg = EmitStoreOperand(value, size);
  CMP(R1, Operand2::Imm(0));
  const FixupBranch not_ram = B(CC_EQ);
  store(reg, R1, guest_address);
  AddFarCode(not_ram, [this, guest_address, size, value, kept = GetKeptRegs(), pc = js.compilerPC,
                       done = MarkReturnPoint()] {
    if (IsGatherPipe(GATHER_PIPE_ADDRESS))
    {
      SUB(R1, guest_address, Operand2::Imm(GATHER_PIPE_ADDRESS & 0xFFFF0000));
      CMP(R1, Operand2::Imm(GATHER_PIPE_ADDRESS & 0x0000FFFF));
      const FixupBranch other = B(CC_NE);
      const Reg pointer = EmitReadGatherPipePointer(kept.pipe_base, R1);
      EmitAppend(pointer, value, size);
      FinishFarGatherPipeWrite(pointer, kept, done);
      SetJumpTarget(other);
    }
    MOV(R3, Op(guest_address));
    EmitWriteCall(value, size, kept, pc);
    B(done);
  });
}

// --- The gather pipe ---

bool JitArm11::IsGatherPipe(u32 address) const
{
  return address == GATHER_PIPE_ADDRESS && CanUseFastMemory() && !IsDebuggingEnabled() &&
         m_mmu.IsOptimizableGatherPipeWrite(address);
}

// The index of the base register with the write pointer, or -1 if it isn't worth one.
int JitArm11::UseGatherPipeBase()
{
  if (m_regs.pipe_base >= 0)
    return m_regs.pipe_base;
  if (m_info->target != Target::GatherPipe || m_info->base_uses < 2)
    return -1;
  const int index = AllocateBase(GATHER_PIPE_BASE);
  if (index < 0)
    return -1;
  LDR(BASE_REGS[index], PPC_REG, PPCSTATE_OFF(gather_pipe_ptr));
  m_bases[index].guest = GATHER_PIPE_BASE;
  m_regs.pipe_base = static_cast<s8>(index);
  return index;
}

Reg JitArm11::EmitReadGatherPipePointer(int pipe_base, Reg scratch)
{
  if (pipe_base >= 0)
    return BASE_REGS[pipe_base];
  LDR(scratch, PPC_REG, PPCSTATE_OFF(gather_pipe_ptr));
  return scratch;
}

Reg JitArm11::PrepareGatherPipeWrite()
{
  return EmitReadGatherPipePointer(UseGatherPipeBase(), R1);
}

// Whole batches leave the buffer when the block is left, at the end of each round of a loop, and
// here if the block writes much.
void JitArm11::FinishGatherPipeWrite(Reg pointer, u32 bytes)
{
  if (m_regs.pipe_base >= 0)
    m_regs.pipe_dirty = true;
  else
    STR(pointer, PPC_REG, PPCSTATE_OFF(gather_pipe_ptr));
  m_regs.pipe_unchecked += static_cast<u16>(bytes);
  if (m_regs.pipe_unchecked < MAX_UNCHECKED_BYTES)
    return;
  EmitGatherPipeCheck();
  m_regs.pipe_unchecked = 0;
}

void JitArm11::FinishFarGatherPipeWrite(Reg pointer, const KeptRegs& kept, const u8* done)
{
  // The main path doesn't know about this: the pointer has to be right in both places.
  STR(pointer, PPC_REG, PPCSTATE_OFF(gather_pipe_ptr));
  TST(pointer, Operand2::Imm(GPFifo::GATHER_PIPE_BATCH_SIZE));
  B(done, CC_EQ);
  EmitGatherPipeCall(kept);
  B(done);
}

void JitArm11::EmitAppend(Reg pointer, const StoreValue& value, u32 size)
{
  const Reg reg = EmitStoreOperand(value, size);
  if (size == 32)
    STR_Post(reg, pointer, 4);
  else if (size == 16)
    STRH_Post(reg, pointer, 2);
  else
    STRB_Post(reg, pointer, 1);
}

// In the main path: sends what's in the buffer if there's a batch. Uses R0-R3.
void JitArm11::EmitGatherPipeCheck()
{
  static_assert(GPFifo::GATHER_PIPE_BATCH_SIZE + MAX_UNCHECKED_BYTES + sizeof(u64) <=
                GPFifo::GATHER_PIPE_EXTRA_SIZE);
  TST(EmitReadGatherPipePointer(m_regs.pipe_base, R1),
      Operand2::Imm(GPFifo::GATHER_PIPE_BATCH_SIZE));
  const FixupBranch send = B(CC_NE);
  AddFarCode(send, [this, kept = GetKeptRegs(), done = MarkReturnPoint()] {
    EmitGatherPipeCall(kept);
    B(done);
  });
}

void JitArm11::EmitGatherPipeCall(const KeptRegs& kept)
{
  BeginCall(kept);
  LDR(R0, PPC_REG, CTX_OFF(gpfifo));
  EmitTimedCall(reinterpret_cast<const void*>(&GPFifo::FastCheckGatherPipe));
  EndCall(kept);
}

// --- Instructions ---

bool JitArm11::CompileLoadStore(UGeckoInstruction inst)
{
  u32 size = 32;
  bool store = false;
  bool update = false;
  bool sign_extend = false;
  bool byte_reverse = false;
  const bool indexed = inst.OPCD == 31;
  switch (indexed ? inst.SUBOP10 : inst.OPCD)
  {
  case 55:  // lwzux
  case 33:  // lwzu
    update = true;
    [[fallthrough]];
  case 23:  // lwzx
  case 32:  // lwz
    break;
  case 119:  // lbzux
  case 35:   // lbzu
    update = true;
    [[fallthrough]];
  case 87:  // lbzx
  case 34:  // lbz
    size = 8;
    break;
  case 375:  // lhaux
  case 43:   // lhau
    update = true;
    [[fallthrough]];
  case 343:  // lhax
  case 42:   // lha
    size = 16;
    sign_extend = true;
    break;
  case 311:  // lhzux
  case 41:   // lhzu
    update = true;
    [[fallthrough]];
  case 279:  // lhzx
  case 40:   // lhz
    size = 16;
    break;
  case 534:  // lwbrx
    byte_reverse = true;
    break;
  case 790:  // lhbrx
    size = 16;
    byte_reverse = true;
    break;
  case 183:  // stwux
  case 37:   // stwu
    update = true;
    [[fallthrough]];
  case 151:  // stwx
  case 36:   // stw
    store = true;
    break;
  case 247:  // stbux
  case 39:   // stbu
    update = true;
    [[fallthrough]];
  case 215:  // stbx
  case 38:   // stb
    size = 8;
    store = true;
    break;
  case 439:  // sthux
  case 45:   // sthu
    update = true;
    [[fallthrough]];
  case 407:  // sthx
  case 44:   // sth
    size = 16;
    store = true;
    break;
  case 662:  // stwbrx
    store = true;
    byte_reverse = true;
    break;
  case 918:  // sthbrx
    size = 16;
    store = true;
    byte_reverse = true;
    break;
  default:
    return false;
  }

  // Invalid forms are left to the interpreter.
  if (update && (inst.RA == 0 || (!store && inst.RA == inst.RD)))
    return false;

  // Nobody needs a return address that the block knows already.
  if (!store && !update && !indexed && IsSteady(inst.RA) &&
      ((m_info->live_after | m_info->live_exit).regs & LiveGuest(inst.RD)) == 0)
  {
    return true;
  }

  if (m_info->target == Target::GatherPipe && !IsConstant(inst.RA))
    EmitGatherPipeGuard(inst, js.compilerPC);

  if (!store)
  {
    const Address address = indexed ? GetIndexedAddress(inst.RA, inst.RB, update) :
                                      GetAddress(inst.RA, inst.SIMM_16, update);
    const Reg d = DestGuest(inst.RD, R0);
    EmitLoad(address, size, sign_extend, byte_reverse, d);
    FinishGuest(inst.RD, d);
    if (update && !indexed)
      FinishUpdate(inst.RA, address);
    return true;
  }

  StoreValue value = ReadStoreValue(inst.RS, size, byte_reverse);
  if (update && inst.RS == inst.RA && !value.is_known && (indexed || IsUpdatedFirst(inst.RA)))
  {
    // stwu r1, -32(r1) stores the old value.
    if (value.reg != R2)
      MOV(R2, Op(value.reg));
    value.reg = R2;
  }
  const Address address = indexed ? GetIndexedAddress(inst.RA, inst.RB, update) :
                                    GetAddress(inst.RA, inst.SIMM_16, update);
  EmitStore(address, size, value);
  if (update && !indexed)
    FinishUpdate(inst.RA, address);
  return true;
}

bool JitArm11::CompileLoadStoreMultiple(UGeckoInstruction inst)
{
  // The interpreter raises an alignment exception for addresses that aren't aligned.
  if (inst.RA == 0 || IsConstant(inst.RA) || (inst.SIMM_16 & 3) != 0 ||
      !IsRamArea(GetAccessArea(inst.RA)))
  {
    return false;
  }

  const bool store = inst.OPCD == 47;  // stmw, else lmw
  constexpr bool MAY_TRAP = false;     // loads and stores of one register don't need the alignment
  const Address address = GetAddress(inst.RA, inst.SIMM_16, false, MAY_TRAP);
  Reg base = address.reg;
  s32 offset = address.offset;
  if (std::abs(offset) + 128 > MAX_VFP_OFFSET)
  {
    ADDI2R(R1, base, static_cast<u32>(offset), R3);
    base = R1;
    offset = 0;
  }
  const auto guest_offset = [&](u32 guest) {
    return offset + static_cast<s32>((guest - inst.RD) * 4);
  };

  // What's in registers goes there and back directly.
  u32 others = 0;
  for (u32 guest = inst.RD; guest < 32; ++guest)
  {
    if (store && ((m_regs.loaded & LiveGuest(guest)) != 0 || IsConstant(guest)))
    {
      STR(ReadStateGuest(m_regs, guest, R0), base, guest_offset(guest));
      continue;
    }
    if (const Reg d = store ? R0 : DestGuest(guest, R0); d != R0)
    {
      LDR(d, base, guest_offset(guest));
      FinishGuest(guest, d);
      continue;
    }
    others |= 1U << guest;
  }

  // The others are copied from or to PowerPCState, in pairs where possible.
  const Reg from = store ? PPC_REG : base;
  const Reg to = store ? base : PPC_REG;
  while (others != 0)
  {
    constexpr u32 MAX_COPIES = 3;  // loaded before they are stored, as loads take a while
    std::array<u32, MAX_COPIES> guests{};
    std::array<bool, MAX_COPIES> is_pair{};
    u32 count = 0;
    for (; count < MAX_COPIES && others != 0; ++count)
    {
      const u32 guest = static_cast<u32>(std::countr_zero(others));
      guests[count] = guest;
      is_pair[count] = ((others >> guest) & 3) == 3;
      others &= ~((is_pair[count] ? 3U : 1U) << guest);
    }
    const auto copy = [&](bool load) {
      const Reg reg = load ? from : to;
      for (u32 n = 0; n < count; ++n)
      {
        const s32 at = reg == PPC_REG ? GuestOffset(guests[n]) : guest_offset(guests[n]);
        if (is_pair[n])
          load ? VLDR_D(n, reg, at) : VSTR_D(n, reg, at);
        else
          load ? VLDR_S(n * 2, reg, at) : VSTR_S(n * 2, reg, at);
      }
    };
    copy(true);
    copy(false);
    for (u32 n = 0; n < count && !store; ++n)
    {
      FinishGuestInState(guests[n]);
      if (is_pair[n])
        FinishGuestInState(guests[n] + 1);
    }
  }
  return true;
}

bool JitArm11::CompileDcbz(UGeckoInstruction inst)
{
  // With the data cache off, the interpreter raises an alignment exception. (PrepareToRun notices
  // when a program changes that.)
  if (!CanUseFastMemory() || m_low_dcbz_hack || !m_dce_snapshot)
    return false;

  const Address address = GetIndexedAddress(inst.RA, inst.RB, false);
  const auto clear_line = [this, &address] {
    MOV(R2, Operand2::Imm(0));
    MOV(R3, Operand2::Imm(0));
    BeginAccess(address);
    for (s32 offset = 0; offset < 32; offset += 8)
      STRD(R2, R1, offset);
  };
  switch (address.kind)
  {
  case Address::Kind::Base:
    if (address.indexed)
      ADD(R1, address.reg, Op(address.index));
    BIC(R1, address.indexed ? R1 : address.reg, Operand2::Imm(31));
    clear_line();
    return true;

  case Address::Kind::Constant:
  {
    const u32 host = HostAddress(address.value & ~31U);
    if (host == 0)
      return false;
    MOVI2R(R1, host);
    clear_line();
    return true;
  }

  default:
  {
    BIC(R0, address.reg, Operand2::Imm(31));
    EmitPageLookup(R0, 0);
    CMP(R1, Operand2::Imm(0));
    const SlowBranch slow = BranchToSlow(CC_EQ);
    ADD(R1, R1, Op(R0));
    clear_line();
    AddInterpreterFallback(slow, inst);
    return true;
  }
  }
}

// Without an emulated data cache, there is one thing left to do: the interpreter takes dcbf as a
// hint that the game has written new code. Nearly always it's data, though, and then the cache line
// has no blocks.
bool JitArm11::CompileDcbf(UGeckoInstruction inst)
{
  constexpr u32 MEM1_SIZE = JitArm11BlockCache::VALID_BLOCK_MEM1_SIZE;
  constexpr u32 MEM2_SIZE = JitArm11BlockCache::VALID_BLOCK_MEM2_SIZE;
  constexpr u32 LINE_SHIFT = 5;

  const u32* const lines_with_blocks = m_block_cache.GetBlockBitSet();
  if (!CanUseFastMemory() || !HasUsualCodeAddresses() || !lines_with_blocks)
    return false;

  // R0 = where the line is in the bit set, times 32.
  const Address address = GetGuestAddress(inst.RA, inst.RB);
  if (address.kind == Address::Kind::Constant)
    MOVI2R(R0, address.value - MEM1_ADDRESS);
  else
    SUB(R0, address.reg, Operand2::Imm(MEM1_ADDRESS));
  CMP(R0, Operand2::Imm(MEM2_ADDRESS - MEM1_ADDRESS));
  SUB(R0, R0, Operand2::Imm(MEM2_ADDRESS - MEM1_ADDRESS - MEM1_SIZE), CC_HS);

  // Whatever isn't in MEM1 or MEM2 is left to the interpreter, too.
  CMP(R0, Operand2::Imm(MEM1_SIZE + MEM2_SIZE));
  MOVI2R(R1, reinterpret_cast<u32>(lines_with_blocks));
  ADD(R1, R1, Operand2::Reg(R0, ST_LSR, LINE_SHIFT + 3), CC_LO);
  LDRB(R1, R1, 0, CC_LO);
  MOV(R1, Operand2::Imm(0xFF), CC_HS);
  LSR(R0, R0, LINE_SHIFT);
  AND(R0, R0, Operand2::Imm(7));
  MOV(R1, Operand2::RegShiftReg(R1, ST_LSR, R0));
  TST(R1, Operand2::Imm(1));
  AddInterpreterFallback(BranchToSlow(CC_NE), inst);
  return true;
}

// Whether the instruction BATs map the RAM's cached addresses as they do in every game. The JIT
// starts over when they change.
bool JitArm11::HasUsualCodeAddresses() const
{
  const PowerPC::BatTable& ibat = m_mmu.GetIBATTable();
  const auto is_usual = [&ibat](u32 address, u32 physical, u32 size) {
    for (u32 offset = 0; offset < size; offset += PowerPC::BAT_PAGE_SIZE)
    {
      const u32 entry = ibat[(address + offset) >> PowerPC::BAT_INDEX_SHIFT];
      if ((entry & PowerPC::BAT_MAPPED_BIT) != 0 &&
          (entry & PowerPC::BAT_RESULT_MASK) != physical + offset)
      {
        return false;
      }
    }
    return true;
  };
  return m_ppc_state.msr.IR &&
         is_usual(MEM1_ADDRESS, 0x00000000, JitArm11BlockCache::VALID_BLOCK_MEM1_SIZE) &&
         is_usual(MEM2_ADDRESS, 0x10000000, JitArm11BlockCache::VALID_BLOCK_MEM2_SIZE);
}
