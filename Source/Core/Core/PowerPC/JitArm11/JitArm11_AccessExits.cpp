// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Loads and stores that find out themselves whether they go where the block was compiled for.
//
// The host address of something in MEM1 or MEM2 is a constant away from its guest address. Take an
// address that's somewhere else, and there's nothing at that distance from it: the load or store
// raises a data abort. So does one of the VFP with an address that isn't a multiple of 4. The
// system then calls the handler in JitArm11Memory, which asks FindAccessExit for the way out of the
// block: the instruction's access exit. That's far code, with the registers just as they were at
// the instruction, which is run again by new code (see AddSpeculationExit).
//
// Behind each block's code is a table with all its access exits:
//   TABLE_MAGIC, which isn't in any code
//   the address of the block's entry
//   the number of access exits, and for each of them
//   (where the load or store is) << 16 | (where its exit is), as distances from the entry in words

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <utility>

#include "Common/CommonTypes.h"
#include "Common/Logging/Log.h"
#include "Common/Swap.h"
#include "Core/HW/Memmap.h"
#include "Core/PowerPC/JitArm11/JitArm11.h"
#include "Core/PowerPC/JitArm11/JitArm11Memory.h"
#include "Core/System.h"

using namespace Arm11Gen;

namespace
{
constexpr u32 TABLE_MAGIC = 0xFF4A4954;  // as an instruction, it wouldn't be a valid one
constexpr u32 UNKNOWN_OFFSET = 0xFFFFFFFF;

u32 ReadWord(const u8* address)
{
  u32 value;
  std::memcpy(&value, address, sizeof(value));
  return value;
}
}  // namespace

bool JitArm11::HasOnlyItsOwnMemory(Target target, const RamArea& area) const
{
  struct Range
  {
    u32 address;
    u32 size;
  };
  // Physical addresses, and what programs find at null pointers. If programs' addresses are ours,
  // too, our own program starts after the first 1 MiB.
  const u32 null_size = area.host_offset == 0 ? 0x00100000 : 0x01800000;
  const std::array<Range, 9> ranges = {{
      {0x00000000, null_size},
      {0x80000000, 0x01800000},  // MEM1
      {0x90000000, 0x04000000},  // MEM2
      {0xC0000000, 0x01800000},  // MEM1 without the cache
      {0xC8000000, 0x00400000},  // the EFB
      {0xCC000000, 0x00010000},  // hardware registers
      {0xCD000000, 0x00010000},
      {0xD0000000, 0x04000000},  // MEM2 without the cache
      {0xE0000000, 0x00010000},  // the locked cache
  }};
  for (const Range& range : ranges)
  {
    // (Accesses to the other part of the RAM may have gone to the right place, too.)
    const Target other = FindRamArea(range.address);
    if (range.address == area.address ||
        (IsRamArea(other) && GetRamArea(other).host_offset == area.host_offset) ||
        JitArm11Memory::IsUnmapped(range.address + area.host_offset, range.size))
    {
      continue;
    }
    WARN_LOG_FMT(DYNA_REC, "JitArm11: MEM{} accesses are checked, as {:08x} leads to other memory",
                 target == Target::MEM1 ? 1 : 2, range.address);
    return false;
  }
  return true;
}

void JitArm11::AddAccessExit()
{
  // The instruction runs again, so what it overwrites isn't needed anymore, except by an interrupt
  // that comes first. (A load that only changes ps0 has stored ps1 already.)
  RegState regs = m_regs;
  const Effects& effects = m_info->effects;
  regs.dirty &= ~(effects.out.regs & ~effects.in.regs) | STEADY_GUEST_MASK;
  for (u32 n = 0; n < m_info->fpr_count; ++n)
  {
    const u32 fpr = m_info->fprs[n];
    if ((effects.out.fprs & ~effects.in.fprs & LivePS0(fpr)) != 0)
      regs.fpr_dirty &= ~(1U << fpr);
  }

  const size_t index = m_access_exits.size();
  m_access_exits.push_back({GetCodePtr(), nullptr});
  AddFarCode({}, [this, index, regs = std::move(regs), compares = m_compares, pc = js.compilerPC,
                  resume = m_resume] {
    m_access_exits[index].exit = GetCodePtr();
    EmitSpeculationExit(regs, compares, Speculation::Address, pc, resume);
  });
}

void JitArm11::EmitAccessExitTable(const u8* entry)
{
  static_assert(MAX_ROOM_WITH_ACCESS_EXITS / sizeof(u32) <= 0x10000);
  const auto distance = [entry](const u8* code) {
    return static_cast<u32>(code - entry) / static_cast<u32>(sizeof(u32));
  };
  Write32(TABLE_MAGIC);
  Write32(static_cast<u32>(reinterpret_cast<uintptr_t>(entry)));
  Write32(static_cast<u32>(m_access_exits.size()));
  for (const AccessExit& access_exit : m_access_exits)
    Write32((distance(access_exit.access) << 16) | distance(access_exit.exit));
}

// This runs in the middle of generated code, which may be of a block that's been erased already.
const u8* JitArm11::FindAccessExit(void* context, const u8* abort_pc)
{
  JitArm11& jit = *static_cast<JitArm11*>(context);
  if (jit.m_abort_pc_offset == UNKNOWN_OFFSET)
  {
    // The first one of the test.
    const uintptr_t offset = reinterpret_cast<uintptr_t>(abort_pc) -
                             reinterpret_cast<uintptr_t>(jit.m_access_exits.front().access);
    if (offset > 2 * sizeof(u32))
      return nullptr;
    jit.m_abort_pc_offset = static_cast<u32>(offset);
  }

  const u8* const access = abort_pc - jit.m_abort_pc_offset;
  const u8* const region_end = jit.m_full_region + jit.m_full_region_size;
  if (access < jit.m_full_region || access >= region_end)
    return nullptr;
  constexpr size_t HEADER_SIZE = 3 * sizeof(u32);
  const u8* table = access;
  while (ReadWord(table) != TABLE_MAGIC)
  {
    table += sizeof(u32);
    if (static_cast<size_t>(region_end - table) < HEADER_SIZE)
      return nullptr;
  }
  const u8* const entry = reinterpret_cast<const u8*>(static_cast<uintptr_t>(ReadWord(table + 4)));
  const u32 count = ReadWord(table + 8);
  if (entry > access)
    return nullptr;
  const u32 distance = static_cast<u32>(access - entry) / static_cast<u32>(sizeof(u32));
  for (u32 i = 0; i < count; ++i)
  {
    const u32 access_exit = ReadWord(table + HEADER_SIZE + i * sizeof(u32));
    if (access_exit >> 16 == distance)
      return entry + (access_exit & 0xFFFF) * sizeof(u32);
  }
  return nullptr;
}

JitArm11::AbortCatcher::AbortCatcher(JitArm11& jit) : m_active(jit.m_catches_aborts)
{
  if (m_active)
    JitArm11Memory::StartCatchingAborts(&JitArm11::FindAccessExit, &jit);
}

JitArm11::AbortCatcher::~AbortCatcher()
{
  if (m_active)
    JitArm11Memory::StopCatchingAborts();
}

// --- The test ---

bool JitArm11::TestAccessExits()
{
  // If the system doesn't let the app handle its data aborts, this ends it.
  if (!JitArm11Memory::BeginRiskyTest())
  {
    WARN_LOG_FMT(DYNA_REC,
                 "JitArm11: data aborts aren't caught, as the test of that didn't end the "
                 "last time");
    return false;
  }
  JitArm11Memory::StartCatchingAborts(&JitArm11::FindAccessExit, this);
  const bool passed = RunAccessExitTest();
  m_has_pairs = passed && RunPairTest();
  JitArm11Memory::StopCatchingAborts();
  JitArm11Memory::EndRiskyTest();
  m_access_exits.clear();
  return passed;
}

bool JitArm11::RunAccessExitTest()
{
  static constexpr std::array<Reg, 10> TEST_REGS = {R4, R5, R6, R7, R8, R9, R10, R11, R12, LR};
  constexpr Reg ADDRESS_REG = R7;
  struct alignas(8) Registers
  {
    std::array<u64, 16> d{};
    std::array<u32, TEST_REGS.size()> r{};
    u32 sp = 0;
    u32 big_endian = 0;  // r4 in the byte order at the exit
  };
  Registers before;
  Registers after;
  for (u32 i = 0; i < before.d.size(); ++i)
    before.d[i] = 0x4011223344556600ULL + i;
  for (u32 i = 0; i < before.r.size(); ++i)
    before.r[i] = 0x12345600 + i;

  const auto to_u32 = [](const void* address) {
    return static_cast<u32>(reinterpret_cast<uintptr_t>(address));
  };
  enum class Access
  {
    Load,
    Store,
    MovingLoad,  // These two also change ADDRESS_REG, but not if they raise a data abort.
    MovingStore,
    LoadDouble,
    StoreDouble,
  };
  // Returns whether the access led to its exit, and nothing else happened.
  const auto test = [&](Access access, u32 address) {
    before.r[ADDRESS_REG - TEST_REGS.front()] = address;
    SetCodePtr(region, region + region_size);
    m_enter_code = GetCodePtr();
    PUSH(SAVED_REGS);
    VPUSH(8, 8);
    MOVI2R(R0, to_u32(&before));
    MOV(R1, Op(SP));
    STR(R1, R0, offsetof(Registers, sp));
    for (u32 i = 0; i < before.d.size(); ++i)
      VLDR_D(i, R0, static_cast<s32>(offsetof(Registers, d) + i * sizeof(u64)));
    for (u32 i = 0; i < TEST_REGS.size(); ++i)
      LDR(TEST_REGS[i], R0, static_cast<s32>(offsetof(Registers, r) + i * sizeof(u32)));
    SETEND(true);
    m_access_exits = {{GetCodePtr(), nullptr}};
    if (access == Access::Load)
      LDR(R6, ADDRESS_REG);
    else if (access == Access::Store)
      STR(R6, ADDRESS_REG);
    else if (access == Access::MovingLoad)
      LDR(R6, ADDRESS_REG, 4, Indexing::Pre);
    else if (access == Access::MovingStore)
      STR(R6, ADDRESS_REG, 4, Indexing::Post);
    else if (access == Access::LoadDouble)
      VLDR_D(0, ADDRESS_REG, 0);
    else
      VSTR_D(0, ADDRESS_REG, 0);
    NOP();
    const FixupBranch no_abort = B();
    m_access_exits.front().exit = GetCodePtr();
    MOVI2R(R0, to_u32(&after));
    STR(R4, R0, offsetof(Registers, big_endian));
    SETEND(false);
    for (u32 i = 0; i < TEST_REGS.size(); ++i)
      STR(TEST_REGS[i], R0, static_cast<s32>(offsetof(Registers, r) + i * sizeof(u32)));
    for (u32 i = 0; i < after.d.size(); ++i)
      VSTR_D(i, R0, static_cast<s32>(offsetof(Registers, d) + i * sizeof(u64)));
    MOV(R1, Op(SP));
    STR(R1, R0, offsetof(Registers, sp));
    SetJumpTarget(no_abort);
    SETEND(false);
    VPOP(8, 8);
    POP(RESTORED_REGS);
    EmitAccessExitTable(m_enter_code);
    JitArm11Memory::FlushCode(m_enter_code, GetCodePtr());

    after = {};
    EnterCode(nullptr);
    // d0-d2 don't have to survive.
    return std::equal(before.d.begin() + FPR_CACHE_FIRST, before.d.end(),
                      after.d.begin() + FPR_CACHE_FIRST) &&
           after.r == before.r && after.sp == before.sp &&
           after.big_endian == Common::swap32(before.r[0]);
  };

  const u8* const ram = m_system.GetMemory().GetRAMForCode();
  if (!ram)
    return false;
  m_abort_pc_offset = UNKNOWN_OFFSET;
  alignas(8) const std::array<u32, 4> memory = {1, 2, 3, 4};
  const std::array<u32, 4> old_memory = memory;
  const u32 misaligned = to_u32(memory.data()) + 2;
  const u32 null_pointer = to_u32(ram) - 0x80000000 + 0x20;
  const u32 hardware_register = to_u32(ram) - 0x80000000 + 0xCC008000;
  if (!JitArm11Memory::IsUnmapped(null_pointer, 8) ||
      !JitArm11Memory::IsUnmapped(hardware_register, 4))
  {
    WARN_LOG_FMT(DYNA_REC, "JitArm11: no room to test data aborts");
    return false;
  }
  const std::array<std::pair<Access, u32>, 8> accesses = {{
      {Access::Load, null_pointer},
      {Access::Store, null_pointer},
      {Access::Load, hardware_register},
      {Access::Store, hardware_register},
      {Access::MovingLoad, null_pointer},
      {Access::MovingStore, null_pointer},
      {Access::LoadDouble, misaligned},
      {Access::StoreDouble, misaligned},
  }};
  for (u32 i = 0; i < accesses.size(); ++i)
  {
    if (test(accesses[i].first, accesses[i].second))
      continue;
    WARN_LOG_FMT(DYNA_REC, "JitArm11: data aborts can't be caught (test {}, offset {:x})", i,
                 m_abort_pc_offset);
    return false;
  }
  if (memory != old_memory)
  {
    WARN_LOG_FMT(DYNA_REC, "JitArm11: a store that raised a data abort changed the memory");
    return false;
  }
  NOTICE_LOG_FMT(DYNA_REC, "JitArm11: data aborts lead to the access exits (offset {})",
                 m_abort_pc_offset);
  return true;
}

bool JitArm11::RunPairTest()
{
  const auto to_u32 = [](const u32* address) {
    return static_cast<u32>(reinterpret_cast<uintptr_t>(address));
  };
  alignas(8) const std::array<u32, 4> from = {1, 2, 3, 4};
  alignas(8) std::array<u32, 4> to{};

  SetCodePtr(region, region + region_size);
  m_enter_code = GetCodePtr();
  PUSH(SAVED_REGS);
  MOVI2R(R0, to_u32(&from[1]));
  MOVI2R(R1, to_u32(&to[1]));
  SETEND(true);
  m_access_exits = {{GetCodePtr(), nullptr}, {GetCodePtr() + sizeof(u32), nullptr}};
  LDRD(R2, R0);
  STRD(R2, R1);
  for (AccessExit& access_exit : m_access_exits)
    access_exit.exit = GetCodePtr();
  SETEND(false);
  POP(RESTORED_REGS);
  EmitAccessExitTable(m_enter_code);
  JitArm11Memory::FlushCode(m_enter_code, GetCodePtr());

  EnterCode(nullptr);
  if (to == std::array<u32, 4>{0, 2, 3, 0})
    return true;
  WARN_LOG_FMT(DYNA_REC, "JitArm11: LDRD and STRD need addresses that are a multiple of 8");
  return false;
}
