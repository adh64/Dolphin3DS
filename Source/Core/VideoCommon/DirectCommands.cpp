// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Reads the game's graphics commands for backends that take vertices straight from the FIFO.
//
// OpcodeDecoder keeps all of VideoCommon up to date with them: shader constants, pipelines, TMEM
// and more. A backend that looks at bpmem and xfmem itself needs none of that. So here a register
// write is just a comparison and a store, and nearly all that a frame needs is one loop, short
// enough to stay in a small instruction cache.

#include "VideoCommon/DirectDraw.h"

#include <array>
#include <atomic>
#include <cstring>
#include <memory>

#include "Common/Inline.h"
#include "Common/Swap.h"
#include "Core/HW/Memmap.h"
#include "Core/HW/MemoryChanges.h"
#include "Core/System.h"
#include "VideoCommon/BPMemory.h"
#include "VideoCommon/BPStructs.h"
#include "VideoCommon/CPMemory.h"
#include "VideoCommon/CommandProcessor.h"
#include "VideoCommon/Fifo.h"
#include "VideoCommon/FrameSkip.h"
#include "VideoCommon/OpcodeDecoding.h"
#include "VideoCommon/VertexLoaderBase.h"
#include "VideoCommon/VertexLoaderManager.h"
#include "VideoCommon/XFMemory.h"

namespace DirectDraw
{
namespace
{
using OpcodeDecoder::Opcode;

// What a write to a BP register does besides changing it, in the bits that StateDirty leaves free.
enum BPAction : u32
{
  BP_ALWAYS = 1u << 31,      // something happens each time: BPStructs.cpp takes care of it
  BP_IF_CHANGED = 1u << 30,  // the same, but only if the value is another one
  BP_TOUCH = 1u << 29,       // counts as changed each time
};

constexpr std::array<u32, 256> MakeBPActions()
{
  std::array<u32, 256> table = detail::BP_TABLE;
  for (const int address :
       {BPMEM_SETDRAWDONE, BPMEM_PE_TOKEN_ID, BPMEM_PE_TOKEN_INT_ID, BPMEM_TRIGGER_EFB_COPY,
        BPMEM_CLEARBBOX1, BPMEM_CLEARBBOX2, BPMEM_CLEAR_PIXEL_PERF, BPMEM_PRELOAD_MODE,
        BPMEM_LOADTLUT1, BPMEM_BP_MASK})
  {
    table[address] |= BP_ALWAYS;
  }
  // The TEV's registers and constants share their addresses, so bpmem has only half of them:
  // PixelShaderManager has all.
  for (int address = BPMEM_TEV_COLOR_RA; address < BPMEM_TEV_COLOR_RA + 8; ++address)
    table[address] |= BP_IF_CHANGED;
  // Another pixel format means converting the EFB.
  table[BPMEM_ZCOMPARE] |= BP_IF_CHANGED;
  table[BPMEM_TEXINVALIDATE] |= BP_TOUCH;
  return table;
}

constexpr std::array<u32, 256> BP_ACTIONS = MakeBPActions();

DOLPHIN_FORCE_INLINE u32 ReadU32(const u8* data)
{
  u32 value;
  std::memcpy(&value, data, sizeof(value));
  return Common::swap32(value);
}

// Copies big-endian words, and returns whether that changed anything.
DOLPHIN_FORCE_INLINE bool LoadWords(u32* registers, const u8* data, u32 count)
{
  u32 changed = 0;
  for (u32 i = 0; i < count; ++i)
  {
    const u32 value = ReadU32(data + i * 4);
    changed |= registers[i] ^ value;
    registers[i] = value;
  }
  return changed != 0;
}

void LoadXF(u32 address, u32 count, const u8* data)
{
  u32* const memory = reinterpret_cast<u32*>(&xfmem);
  if (address + count > XFMEM_REGISTERS_START) [[unlikely]]
  {
    if (address < XFMEM_REGISTERS_START)
    {
      const u32 below = XFMEM_REGISTERS_START - address;
      LoadXF(address, below, data);
      data += below * 4;
      count -= below;
      address = XFMEM_REGISTERS_START;
    }
    for (; count != 0 && address < XFMEM_REGISTERS_END; --count, ++address, data += 4)
    {
      if (LoadWords(&memory[address], data, 1))
        OnXFRegisterWrite(address);
    }
    return;
  }
  if (LoadWords(&memory[address], data, count))
    OnXFMemoryWrite(address, count);
}

void LoadIndexedXF(Opcode opcode, u32 value)
{
  // GX_LOAD_INDX_A to D use the arrays XF_A to XF_D.
  const auto array = static_cast<CPArray>((static_cast<u8>(opcode) >> 3) + 8);
  const u32 index = value >> 16;
  const u32 address = value & 0xFFF;
  const u32 count = ((value >> 12) & 0xF) + 1;
  const u8* const data = Core::System::GetInstance().GetMemory().GetPointerForRange(
      g_main_cp_state.array_bases[array] + g_main_cp_state.array_strides[array] * index, count * 4);
  if (!data)
    return;
  Core::System::GetInstance().GetFifo().OnRamRead(data, count * 4,
                                                  Fifo::LateReadCheck::Kind::Matrices);
  if (LoadWords(reinterpret_cast<u32*>(&xfmem) + address, data, count))
    OnXFMemoryWrite(address, count);
}

void LoadCP(u32 command, u32 value)
{
  CPState& state = g_main_cp_state;
  const u32 index = command & CP_VAT_MASK;
  switch (command & CP_COMMAND_MASK)
  {
  case VCD_LO:
    if (state.vtx_desc.low.Hex == value)
      return;
    VertexLoaderManager::g_main_vat_dirty = BitSet8::AllTrue(CP_NUM_VAT_REG);
    VertexLoaderManager::g_bases_dirty = true;
    break;
  case VCD_HI:
    if (state.vtx_desc.high.Hex == value)
      return;
    VertexLoaderManager::g_main_vat_dirty = BitSet8::AllTrue(CP_NUM_VAT_REG);
    VertexLoaderManager::g_bases_dirty = true;
    break;
  case CP_VAT_REG_A:
    if (state.vtx_attr[index].g0.Hex == value)
      return;
    VertexLoaderManager::g_main_vat_dirty[index] = true;
    break;
  case CP_VAT_REG_B:
    if (state.vtx_attr[index].g1.Hex == value)
      return;
    VertexLoaderManager::g_main_vat_dirty[index] = true;
    break;
  case CP_VAT_REG_C:
    if (state.vtx_attr[index].g2.Hex == value)
      return;
    VertexLoaderManager::g_main_vat_dirty[index] = true;
    break;
  case ARRAY_BASE:
    VertexLoaderManager::g_bases_dirty = true;
    break;
  case ARRAY_STRIDE:
    OnArrayStrideWrite(state, command, value);
    break;
  default:
    break;
  }
  state.LoadCPReg(static_cast<u8>(command), value);
}

// Finds the draw commands from data on that can be drawn together. The last one is followed by
// another command, or by one that isn't there completely.
DOLPHIN_FORCE_INLINE Draws FindDraws(const u8* data, const u8* const end, u32 vertex_size)
{
  // All but the bits for what to draw: draw commands are 0x80 to 0xBF.
  constexpr u32 OTHER_BITS = 0xC0 | OpcodeDecoder::GX_VAT_MASK;
  const u32 other_bits = *data & OTHER_BITS;
  const bool is_for_lines = IsForLines(data);

  Draws draws{.begin = data, .end = data};
  do
  {
    const u32 available = static_cast<u32>(end - draws.end);
    if (available < DRAW_HEADER_SIZE)
      break;
    const u32 count = GetVertexCount(draws.end);
    const u32 size = DRAW_HEADER_SIZE + count * vertex_size;
    if (available < size)
      break;
    draws.end += size;
    ++draws.num_draws;
    draws.num_vertices += count;
  } while (draws.end != end && (*draws.end & OTHER_BITS) == other_bits &&
           IsForLines(draws.end) == is_for_lines);
  return draws;
}

struct Run
{
  u32 cycles = 0;
  u32 commands = 0;
  bool in_display_list = false;
  // Where the display list is, on the host and as MemoryChanges counts.
  const u8* list = nullptr;
  u32 list_offset = 0;
};

// The draws of models are tiny, and a frame can have twenty thousand of them. Their display lists
// hardly ever change, so there's no need to walk over all of them each time, only to find out where
// they end. That would even take time in frames that aren't shown.
struct alignas(32) KnownDraws
{
  Draws draws;
  const u8* list_end = nullptr;
  u32 vertex_size = 0;
  u32 time = 0;  // when they were last known to be there (see MemoryChanges.h)
};
constexpr u32 NUM_SETS_LOG2 = 10;
std::array<std::array<KnownDraws, 2>, 1u << NUM_SETS_LOG2> s_known_draws;
u32 s_last_id = 0;

// The same as FindDraws(), in the display list of `run`.
Draws FindKnownDraws(const u8* data, const u8* const end, u32 vertex_size, const Run& run)
{
  // With less than this, looking them up isn't worth it.
  constexpr ptrdiff_t MIN_SIZE = 0x80;
  constexpr u32 MIN_VERTICES = 24;
  // Now and then they are walked over nevertheless.
  static MemoryChanges::SpotCheck<64> s_check;

  if (end - data < MIN_SIZE || run.list_offset >= MemoryChanges::SIZE ||
      !MemoryChanges::IsReliable())
  {
    return FindDraws(data, end, vertex_size);
  }

  const auto are_these = [&](const KnownDraws& draws) {
    return draws.draws.begin == data && draws.vertex_size == vertex_size && draws.list_end == end;
  };
  const u32 now = MemoryChanges::GetTime();
  const u32 hash = static_cast<u32>(reinterpret_cast<uintptr_t>(data)) * 0x9E3779B1u;
  auto& set = s_known_draws[hash >> (32 - NUM_SETS_LOG2)];
  // Either these, or the ones that weren't needed for the longest time.
  KnownDraws* known = &set[0];
  for (KnownDraws& other : set)
  {
    if (are_these(other))
    {
      known = &other;
      break;
    }
    if (now - other.time > now - known->time)
      known = &other;
  }

  bool is_known = false;
  if (are_these(*known))
  {
    const auto pages = MemoryChanges::GetPages(run.list_offset + static_cast<u32>(data - run.list),
                                               static_cast<u32>(known->draws.end - data));
    is_known = !MemoryChanges::HaveChanged(pages, known->time);
    if (is_known && s_check.IsNext()) [[unlikely]]
    {
      const Draws draws = FindDraws(data, end, vertex_size);
      is_known = draws.end == known->draws.end && draws.num_draws == known->draws.num_draws &&
                 draws.num_vertices == known->draws.num_vertices;
      if (!is_known)
      {
        MemoryChanges::OnUnexpectedChange({&pages, 1}, known->time);
        known->draws = {};
      }
    }
  }
  if (!is_known)
  {
    Draws draws = FindDraws(data, end, vertex_size);
    if (draws.num_vertices < MIN_VERTICES)
      return draws;
    draws.id = ++s_last_id;
    known->draws = draws;
    known->list_end = end;
    known->vertex_size = vertex_size;
  }
  known->time = now;
  return known->draws;
}

u32 RunCommands(const u8* const start, const u32 size, Run& run);

void RunDisplayList(u32 address, u32 size, Run& run)
{
  if (run.in_display_list)
    return;
  size &= ~31u;
  auto& system = Core::System::GetInstance();
  const u8* const data = system.GetMemory().GetPointerForRange(address & ~31u, size);
  if (!data)
    return;

  auto& fifo = system.GetFifo();
  fifo.OnRamRead(data, size, Fifo::LateReadCheck::Kind::DisplayList);
  run.in_display_list = true;
  run.list = data;
  run.list_offset = MemoryChanges::GetOffset(address & ~31u);
  if (!fifo.IsGameAhead())
  {
    RunCommands(data, size, run);
  }
  else
  {
    // If the game is changing the list right now, then anything can be in it. What comes after it
    // still has to make sense, and that takes the right vertex formats.
    const CPState state = g_main_cp_state;
    if (RunCommands(data, size, run) != size)
    {
      fifo.OnBrokenDisplayList();
      std::construct_at(&g_main_cp_state, state);
      VertexLoaderManager::g_main_vat_dirty = BitSet8::AllTrue(CP_NUM_VAT_REG);
      VertexLoaderManager::g_bases_dirty = true;
    }
  }
  run.in_display_list = false;
}

// Returns the number of bytes used. The rest is the start of a command whose end isn't there yet.
u32 RunCommands(const u8* const start, const u32 size, Run& run)
{
  const u8* data = start;
  const u8* const end = start + size;
  u32* const bp = reinterpret_cast<u32*>(&bpmem);
  // An XFB copy can change this.
  bool skipping = FrameSkip::IsSkipping();

  while (data != end)
  {
    const u32 available = static_cast<u32>(end - data);
    const auto opcode = static_cast<Opcode>(*data);

    if (opcode == Opcode::GX_LOAD_BP_REG)
    {
      if (available < 5)
        break;
      const u32 command = ReadU32(data + 1);
      const u32 address = command >> 24;
      const u32 value = command & 0xFFFFFF;
      const u32 actions = BP_ACTIONS[address];
      const bool changed = bp[address] != value;
      data += 5;
      run.cycles += 12;
      ++run.commands;
      if ((actions & BP_ALWAYS) != 0 || bpmem.bpMask != 0xFFFFFF ||
          (changed && (actions & BP_IF_CHANGED) != 0)) [[unlikely]]
      {
        s_bp_command = run.in_display_list ? nullptr : data - 5;
        LoadBPReg(static_cast<u8>(address), value, static_cast<int>(run.cycles));
        s_bp_command = nullptr;
        skipping = FrameSkip::IsSkipping();
        continue;
      }
      if (changed || (actions & BP_TOUCH) != 0)
      {
        bp[address] = value;
        s_dirty |= actions & ~BP_TOUCH;
      }
    }
    else if (opcode >= Opcode::GX_PRIMITIVE_START && opcode <= Opcode::GX_PRIMITIVE_END)
    {
      const u32 vat = static_cast<u8>(opcode) & OpcodeDecoder::GX_VAT_MASK;
      const VertexLoaderBase* const loader = VertexLoaderManager::RefreshLoader(vat);
      const u32 vertex_size = loader->m_vertex_size;
      const Draws draws = run.in_display_list ? FindKnownDraws(data, end, vertex_size, run) :
                                                FindDraws(data, end, vertex_size);
      if (draws.num_draws == 0)
        break;
      run.cycles += draws.num_vertices * 4 * 3 + draws.num_draws * 6;
      run.commands += draws.num_draws;
      if (!skipping && draws.num_vertices != 0)
        s_draw(*loader, g_main_cp_state.vtx_desc, g_main_cp_state.vtx_attr[vat], draws);
      data = draws.end;
    }
    else if (opcode == Opcode::GX_NOP)
    {
      const u8* const first = data;
      do
      {
        ++data;
      } while (data != end && *data == 0);
      run.cycles += static_cast<u32>(data - first) * 6;
      ++run.commands;
    }
    else if (opcode == Opcode::GX_LOAD_XF_REG)
    {
      if (available < 5)
        break;
      const u32 command = ReadU32(data + 1);
      const u32 count = ((command >> 16) & 0xF) + 1;
      if (available < 5 + count * 4)
        break;
      run.cycles += 18 + 6 * count;
      ++run.commands;
      LoadXF(command & 0xFFFF, count, data + 5);
      data += 5 + count * 4;
    }
    else if (opcode == Opcode::GX_LOAD_CP_REG)
    {
      if (available < 6)
        break;
      run.cycles += 12;
      ++run.commands;
      LoadCP(data[1], ReadU32(data + 2));
      data += 6;
    }
    else if (opcode == Opcode::GX_CMD_CALL_DL)
    {
      if (available < 9)
        break;
      run.cycles += 6;
      ++run.commands;
      RunDisplayList(ReadU32(data + 1), ReadU32(data + 5), run);
      skipping = FrameSkip::IsSkipping();
      data += 9;
    }
    else if (opcode == Opcode::GX_LOAD_INDX_A || opcode == Opcode::GX_LOAD_INDX_B ||
             opcode == Opcode::GX_LOAD_INDX_C || opcode == Opcode::GX_LOAD_INDX_D)
    {
      if (available < 5)
        break;
      run.cycles += 6;
      ++run.commands;
      LoadIndexedXF(opcode, ReadU32(data + 1));
      data += 5;
    }
    else
    {
      if (opcode == Opcode::GX_CMD_UNKNOWN_METRICS || opcode == Opcode::GX_CMD_INVL_VC)
      {
        run.cycles += 6;
      }
      else
      {
        auto& system = Core::System::GetInstance();
        // Some games send one of these by mistake, and nothing happens. Otherwise, the game may be
        // changing this display list right now, and then the rest of it makes no sense either.
        const bool harmless = static_cast<u8>(opcode) <= 0x07 || static_cast<u8>(opcode) == 0x3F;
        if (run.in_display_list && !harmless && system.GetFifo().IsGameAhead())
          break;
        system.GetCommandProcessor().HandleUnknownOpcode(static_cast<u8>(opcode), data, false);
        run.cycles += 1;
      }
      ++run.commands;
      ++data;
    }
  }
  return static_cast<u32>(data - start);
}
}  // namespace

u32 RunCommands(const u8* data, u32 size, u32* cycles)
{
  Run run{.cycles = *cycles};
  const u32 used = RunCommands(data, size, run);
  *cycles = run.cycles;
  FrameSkip::Count(FrameSkip::s_commands, run.commands);
  return used;
}
}  // namespace DirectDraw
