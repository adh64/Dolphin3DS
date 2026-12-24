// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Lets a video backend take the game's vertices straight from the FIFO, instead of having them
// converted, collected and flushed by VertexManagerBase first. Such a backend works out its state
// from bpmem and xfmem itself. So that it needn't look at all of it before every draw, the code
// that changes them notes here which parts changed. EFB copies can be taken over in the same way.
//
// While such a backend is there, commands are read by RunCommands(), which leaves out what only
// VideoCommon's own rendering needs.
//
// Only used on the GPU thread.

#pragma once

#include <array>

#include "Common/CommonTypes.h"
#include "Common/Swap.h"
#include "VideoCommon/BPMemory.h"
#include "VideoCommon/CPMemory.h"
#include "VideoCommon/OpcodeDecoding.h"
#include "VideoCommon/XFMemory.h"

class VertexLoaderBase;
struct FramebufferCopyResolvedData;

namespace DirectDraw
{
enum StateDirty : u32
{
  DIRTY_FORMAT = 1u << 0,             // vertex format
  DIRTY_POSITION_MATRICES = 1u << 1,  // XF 0x000 (positions and texture coordinates)
  DIRTY_NORMAL_MATRICES = 1u << 2,
  DIRTY_POST_MATRICES = 1u << 3,
  DIRTY_LIGHTS = 1u << 4,
  DIRTY_MATRIX_INDEX = 1u << 5,
  DIRTY_VIEWPORT = 1u << 6,     // viewport or projection
  DIRTY_CHANNELS = 1u << 7,     // colour channel setup, material and ambient colours
  DIRTY_TEXGENS = 1u << 8,      // XF texture coordinate setup
  DIRTY_COORD_SCALE = 1u << 9,  // BP texture coordinate scale
  DIRTY_SCISSOR = 1u << 10,
  DIRTY_TEV = 1u << 11,       // combiners, their textures, colours and constants, Z textures
  DIRTY_BLEND = 1u << 12,     // blending, depth and alpha tests, culling
  DIRTY_TEXTURES = 1u << 13,  // texture registers and palettes
  DIRTY_LINE_WIDTH = 1u << 14,
  DIRTY_ALL = 0xFFFFFFFFu,
};

// Draw commands that follow each other. They have the same vertex format, and either all of them
// are for lines and points or none is.
struct Draws
{
  const u8* begin = nullptr;
  const u8* end = nullptr;
  u32 num_draws = 0;
  u32 num_vertices = 0;  // of all of them
  // Always the same number for the same commands at the same place, or 0 if that isn't known. If
  // the game changes them, they get another one.
  u32 id = 0;
};

// A draw command is a byte that says what to draw, the number of vertices in the next two, and then
// the vertices.
constexpr u32 DRAW_HEADER_SIZE = 3;

inline OpcodeDecoder::Primitive GetPrimitive(const u8* command)
{
  return static_cast<OpcodeDecoder::Primitive>((*command & OpcodeDecoder::GX_PRIMITIVE_MASK) >>
                                               OpcodeDecoder::GX_PRIMITIVE_SHIFT);
}

inline bool IsForLines(const u8* command)
{
  return GetPrimitive(command) >= OpcodeDecoder::Primitive::GX_DRAW_LINES;
}

inline u32 GetVertexCount(const u8* command)
{
  return Common::swap16(command + 1);
}

inline const u8* GetVertices(const u8* command)
{
  return command + DRAW_HEADER_SIZE;
}

using DrawFunction = void (*)(const VertexLoaderBase& loader, const TVtxDesc& desc, const VAT& vat,
                              const Draws& draws);

// Set while a backend wants the draws.
inline DrawFunction s_draw = nullptr;

// Set while a backend wants the EFB copies (not those to the XFB). It returns false to leave a copy
// to TextureCacheBase, which writes it to emulated RAM.
using CopyFunction = bool (*)(const FramebufferCopyResolvedData& copy);
inline CopyFunction s_copy_efb = nullptr;
// Set at the same time. It's for after such a copy to emulated RAM, and decides whether the game
// has to wait for the video thread because of that (FifoManager::OnRamWrite).
using CopiedFunction = void (*)(const FramebufferCopyResolvedData& copy);
inline CopiedFunction s_on_copied_to_ram = nullptr;

// The command that writes to the BP register that BPStructs.cpp is taking care of. Null if it's in
// a display list, or if RunCommands() isn't what reads it.
inline const u8* s_bp_command = nullptr;

// StateDirty bits that the backend hasn't handled yet.
inline u32 s_dirty = DIRTY_ALL;
// The rows of xfmem.posMatrices (four numbers each) that have changed since the backend has looked
// at them, for one that needs to know which: a bit for each of them.
inline u64 s_changed_matrix_rows = ~u64(0);

// For when anything may have changed.
inline void MarkAllDirty()
{
  s_dirty = DIRTY_ALL;
  s_changed_matrix_rows = ~u64(0);
}

// Runs the game's commands for a backend that takes the draws. Returns how many bytes were used:
// what is left is the start of a command that goes on after the end of the data. Adds the time that
// the console would take, in the CPU's cycles.
u32 RunCommands(const u8* data, u32 size, u32* cycles);

// Whether commands are for RunCommands(), rather than for OpcodeDecoder.
inline bool TakesCommands()
{
  return s_draw != nullptr && !OpcodeDecoder::g_record_fifo_data;
}

namespace detail
{
constexpr std::array<u32, 256> MakeBPTable()
{
  std::array<u32, 256> table{};
  const auto set = [&table](int first, int count, u32 bits) {
    for (int i = first; i < first + count; ++i)
      table[i] = bits;
  };
  set(BPMEM_GENMODE, 1, DIRTY_TEV | DIRTY_BLEND);
  set(BPMEM_SCISSORTL, 2, DIRTY_SCISSOR);
  set(BPMEM_LINEPTWIDTH, 1, DIRTY_LINE_WIDTH);
  set(BPMEM_TREF, 8, DIRTY_TEV);
  set(BPMEM_SU_SSIZE, 16, DIRTY_COORD_SCALE);
  set(BPMEM_ZMODE, 4, DIRTY_BLEND);
  set(BPMEM_SCISSOROFFSET, 1, DIRTY_SCISSOR);
  set(BPMEM_PRELOAD_MODE, 1, DIRTY_TEXTURES);
  set(BPMEM_LOADTLUT1, 1, DIRTY_TEXTURES);
  set(BPMEM_TEXINVALIDATE, 1, DIRTY_TEXTURES);
  set(BPMEM_TX_SETMODE0, 64, DIRTY_TEXTURES);
  set(BPMEM_TEV_COLOR_ENV, 32, DIRTY_TEV);
  set(BPMEM_TEV_COLOR_RA, 8, DIRTY_TEV);
  set(BPMEM_ALPHACOMPARE, 1, DIRTY_BLEND);
  set(BPMEM_BIAS, 2, DIRTY_TEV);
  set(BPMEM_TEV_KSEL, 8, DIRTY_TEV);
  return table;
}

constexpr std::array<u32, XFMEM_REGISTERS_END - XFMEM_REGISTERS_START> MakeXFTable()
{
  std::array<u32, XFMEM_REGISTERS_END - XFMEM_REGISTERS_START> table{};
  const auto set = [&table](int first, int count, u32 bits) {
    for (int i = first; i < first + count; ++i)
      table[i - XFMEM_REGISTERS_START] = bits;
  };
  set(XFMEM_CLIPDISABLE, 1, DIRTY_SCISSOR);
  set(XFMEM_SETNUMCHAN, 1, DIRTY_CHANNELS);
  set(XFMEM_SETCHAN0_AMBCOLOR, 2, DIRTY_CHANNELS);
  set(XFMEM_SETCHAN0_MATCOLOR, 2, DIRTY_CHANNELS);
  set(XFMEM_SETCHAN0_COLOR, 4, DIRTY_CHANNELS);
  set(XFMEM_DUALTEX, 1, DIRTY_TEXGENS);
  set(XFMEM_SETMATRIXINDA, 2, DIRTY_MATRIX_INDEX);
  set(XFMEM_SETVIEWPORT, 6, DIRTY_VIEWPORT);
  set(XFMEM_SETPROJECTION, 7, DIRTY_VIEWPORT);
  set(XFMEM_SETNUMTEXGENS, 1, DIRTY_TEXGENS);
  set(XFMEM_SETTEXMTXINFO, 8, DIRTY_TEXGENS);
  set(XFMEM_SETPOSTMTXINFO, 8, DIRTY_TEXGENS);
  return table;
}

inline constexpr auto BP_TABLE = MakeBPTable();
inline constexpr auto XF_TABLE = MakeXFTable();
}  // namespace detail

inline void OnBPWrite(u32 address)
{
  s_dirty |= detail::BP_TABLE[address & 0xFF];
}

// To be called before the stride of a vertex array is set.
inline void OnArrayStrideWrite(const CPState& state, u32 command, u32 value)
{
  if (state.array_strides[static_cast<CPArray>(command & CP_ARRAY_MASK)] != (value & 0xFF))
    s_dirty |= DIRTY_FORMAT;
}

// `address` is in the XF register space (XFMEM_REGISTERS_START and up).
inline void OnXFRegisterWrite(u32 address)
{
  s_dirty |= detail::XF_TABLE[address - XFMEM_REGISTERS_START];
}

// `address` is in XF memory; `size` in words, 16 at the most. Games load a matrix or a light at a
// time.
inline void OnXFMemoryWrite(u32 address, u32 size)
{
  if (address < XFMEM_POSMATRICES_END)
  {
    s_dirty |= DIRTY_POSITION_MATRICES;
    const u32 first_row = address / 4;
    const u32 num_rows = (address + size + 3) / 4 - first_row;
    s_changed_matrix_rows |= u64((1u << num_rows) - 1) << first_row;
  }
  const u32 end = address + size;
  if (end > XFMEM_NORMALMATRICES && address < XFMEM_NORMALMATRICES_END)
    s_dirty |= DIRTY_NORMAL_MATRICES;
  if (end > XFMEM_POSTMATRICES && address < XFMEM_POSTMATRICES_END)
    s_dirty |= DIRTY_POST_MATRICES;
  if (end > XFMEM_LIGHTS && address < XFMEM_LIGHTS_END)
    s_dirty |= DIRTY_LIGHTS;
}
}  // namespace DirectDraw
