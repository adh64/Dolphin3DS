// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// JitArm11: finds loops that have code of their own (see KnownLoops.h), and runs that.

#include "Core/PowerPC/JitArm11/JitArm11.h"

#include <algorithm>
#include <array>
#include <bit>
#include <optional>
#include <span>
#include <vector>

#include "Common/CommonTypes.h"
#include "Common/Hash.h"
#include "Common/SmallVector.h"
#include "Core/PowerPC/Gekko.h"
#include "Core/PowerPC/JitArm11/JitArm11Context.h"
#include "Core/PowerPC/JitArm11/JitArm11Offsets.h"
#include "Core/PowerPC/JitArm11/KnownLoops.h"
#include "Core/PowerPC/JitArm11/LoopJobs.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PowerPC.h"

using namespace Arm11Gen;

namespace
{
// Small data is at fixed distances from these.
constexpr u32 CONSTANTS_GUEST = 2;
constexpr u32 VARIABLES_GUEST = 13;

// Loads the upper half of an address in RAM.
bool IsUpperHalf(UGeckoInstruction inst)
{
  const u32 area = inst.UIMM >> 12;
  return inst.OPCD == 15 && inst.RA == 0 && inst.RD != 0 && (area == 8 || area == 9);
}

// Adds a constant to a register, or loads or stores something at such an address.
bool HasDisplacement(UGeckoInstruction inst)
{
  return inst.OPCD == 14 || (inst.OPCD >= 32 && inst.OPCD <= 55);
}
}  // namespace

// The base of the address that an instruction uses, if a linker has put that together: small data,
// or an address whose upper half the instruction before has loaded.
std::optional<u32> JitArm11::GetLinkedBase(UGeckoInstruction before, UGeckoInstruction inst) const
{
  if (!HasDisplacement(inst))
    return std::nullopt;
  if (inst.RA == CONSTANTS_GUEST || inst.RA == VARIABLES_GUEST)
    return m_ppc_state.gpr[inst.RA];
  if (IsUpperHalf(before) && before.RD == inst.RA)
    return before.UIMM << 16;
  return std::nullopt;
}

// Of these instructions, but it's the same wherever a linker has put the functions and the data
// that they use.
std::optional<u32> JitArm11::GetLoopChecksum(u32 address, u32 num_instructions) const
{
  std::vector<u32> words(num_instructions);
  UGeckoInstruction before{0};
  for (u32 i = 0; i < num_instructions; ++i)
  {
    const auto result = analyzer.ReadInstruction(address + i * sizeof(u32));
    if (!result.valid)
      return std::nullopt;
    const UGeckoInstruction inst = result.hex;
    UGeckoInstruction unlinked = inst;
    if (inst.OPCD == 18 && inst.LK)
      unlinked.LI = 0;
    else if (IsUpperHalf(inst))
      unlinked.UIMM = 0;
    else if (GetLinkedBase(before, inst))
      unlinked.SIMM_16 = 0;
    words[i] = unlinked.hex;
    before = inst;
  }
  return Common::ComputeCRC32(reinterpret_cast<const u8*>(words.data()),
                              words.size() * sizeof(u32));
}

// Whether the instruction at this address loads this constant.
bool JitArm11::LoadsConstant(u32 address, double value) const
{
  const UGeckoInstruction before = analyzer.ReadInstruction(address - sizeof(u32)).hex;
  const UGeckoInstruction inst = analyzer.ReadInstruction(address).hex;
  const std::optional<u32> base = GetLinkedBase(before, inst);
  if (!base)
    return false;
  const auto read = [this, constant = *base + inst.SIMM_16](u32 offset) -> u32 {
    const auto* const word =
        reinterpret_cast<const PowerPC::BigEndian<u32>*>(uintptr_t{HostAddress(constant + offset)});
    return word ? static_cast<u32>(*word) : 0;
  };
  if (inst.OPCD == 48)  // lfs
    return read(0) == std::bit_cast<u32>(static_cast<float>(value));
  return ((u64{read(0)} << 32) | read(sizeof(u32))) == std::bit_cast<u64>(value);
}

// The index of the loop whose rounds start at this address, if it's a known one.
std::optional<u32> JitArm11::FindKnownLoop(u32 address, UGeckoInstruction first) const
{
  const std::span<const KnownLoop> loops = GetKnownLoops();
  for (u32 i = 0; i < loops.size(); ++i)
  {
    const KnownLoop& loop = loops[i];
    if (loop.first_instruction != first.hex) [[likely]]
      continue;
    const u32 function = address - loop.first_index * sizeof(u32);
    if (GetLoopChecksum(function, loop.num_instructions) == loop.checksum &&
        std::ranges::all_of(loop.constants, [&](const KnownLoop::Constant& constant) {
          return constant.index == 0 ||
                 LoadsConstant(function + constant.index * sizeof(u32), constant.value);
        }))
    {
      return i;
    }
  }
  return std::nullopt;
}

// Tells the analyzer about them, so that no other block goes on into one.
void JitArm11::LookForKnownLoops()
{
  Common::SmallVector<u32, 16> first_instructions;
  if (!m_is_compatible)
  {
    for (const KnownLoop& loop : GetKnownLoops())
      first_instructions.push_back(loop.first_instruction);
  }
  analyzer.SetOwnLoops(first_instructions, [this](u32 address, UGeckoInstruction first) {
    return FindKnownLoop(address, first).has_value();
  });
}

// At the start of a round of a known loop. C++ says whether its own code can do this round and
// maybe more of them. If not, the block's code goes on as usual.
void JitArm11::CompileKnownLoop()
{
  if (m_is_compatible || !CanUseFastMemory() || !IsFPUOn() || IsDebuggingEnabled())
    return;
  const std::optional<u32> index = FindKnownLoop(js.blockStart, m_code_buffer[0].inst);
  if (!index)
    return;
  const KnownLoop& loop = GetKnownLoops()[*index];
  // (This one has some, and its own code rounds twice.)
  if (loop.kind == KnownLoop::Kind::GameCubeReverb && m_accurate_fmadds)
    return;
  // If something else comes to the place of the loop, the block has to go.
  const u32 size = loop.num_instructions * sizeof(u32);
  const u32 function = js.blockStart - loop.first_index * sizeof(u32);
  const auto begin = m_mmu.JitCache_TranslateAddress(function);
  const auto last = m_mmu.JitCache_TranslateAddress(function + size - sizeof(u32));
  if (!begin.valid || !last.valid || last.address - begin.address != size - sizeof(u32))
    return;
  code_block.m_physical_addresses.insert(begin.address, begin.address + size);

  LDR(R0, PPC_REG, CTX_OFF(jit));
  MOV(R1, Operand2::Imm(*index));
  SETEND(false);
  STR(DOWNCOUNT_REG, PPC_REG, PPCSTATE_OFF(downcount));
  QuickCall(reinterpret_cast<const void*>(&JitArm11::PrepareKnownLoop));
  LDR(DOWNCOUNT_REG, PPC_REG, PPCSTATE_OFF(downcount));
  CMP(R0, Operand2::Imm(0));
  AddFarCode(B(CC_NE), [this, regs = m_regs, address = js.blockStart] {
    BL(m_loop_runner.GetCode());
    VLDR_S(ONE_REG, PPC_REG, CTX_OFF(one));
    SETEND(true);
    EmitExit(regs, address, 0, LIVE_ALL);
  });
  SETEND(true);
}

const LoopJobs::Job* JitArm11::PrepareKnownLoop(JitArm11* jit, u32 index)
{
  LoopJobs::MemoryAreas memory{};
  for (u32 i = 0; i < RAM_AREAS; ++i)
  {
    if (const RamArea& area = jit->m_ram_areas[i]; area.usable)
      memory[i] = {area.address, area.size, area.host_offset};
  }
  const KnownLoop& loop = GetKnownLoops()[index];
  LoopJobs::Work work;
  switch (loop.kind)
  {
  case KnownLoop::Kind::WiiReverb:
    work = jit->m_wii_reverb.Prepare(jit->m_ppc_state, memory, loop.cycles);
    break;
  case KnownLoop::Kind::GameCubeReverb:
    work = jit->m_gamecube_reverb.PrepareReverb(jit->m_ppc_state, memory, loop.cycles);
    break;
  case KnownLoop::Kind::GameCubeCrosstalk:
    work = jit->m_gamecube_reverb.PrepareCrosstalk(jit->m_ppc_state, memory, loop.cycles);
    break;
  case KnownLoop::Kind::TableSearch:
    work = jit->m_table_search.Prepare(jit->m_ppc_state, memory, loop.cycles);
    break;
  }
  ++jit->m_num_known_loops;
  jit->m_num_own_rounds += work.rounds;
  return work.jobs;
}
