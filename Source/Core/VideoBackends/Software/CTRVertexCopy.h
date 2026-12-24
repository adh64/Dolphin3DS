// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Copies the game's vertices to the 3DS GPU's with ARM code that is made for their format.
//
// With the vertex shader doing the rest, most vertices only need their parts looked up in the
// game's arrays, their bytes swapped and everything put together. Games send thousands of draws per
// frame with just a few vertices each, so code that has to find out what to do, or that starts one
// loop per attribute, spends most of its time on that. This code is a single short loop.

#pragma once

#include <array>
#include <cstddef>
#include <cstring>
#include <type_traits>

#include "Common/CTR/CodeMemory.h"
#include "Common/CommonTypes.h"

namespace SW::CTRGPU
{
// What happens to an attribute's components on the way.
enum class CopyType : u8
{
  Word,         // four bytes stay as they are
  OpaqueWord,   // the same, but the last one becomes 255
  WordWithOne,  // or 1
  S8,           // to s16
  U8,           // to s16
  S16,
  Float,  // has to be a number for the GPU (IsGpuFloat)
};

struct CopiedAttribute
{
  CopyType type = CopyType::Word;
  u8 index_size = 0;    // in bytes, or 0 if the attribute isn't in an array
  u8 array_stride = 0;  // 0 if it isn't in an array
  u8 offset = 0;        // in the game's vertex: the index, or the attribute itself
  u8 out_offset = 0;    // in the GPU's vertex
  u8 elements = 0;
  u8 out_elements = 0;  // those that aren't in the game's vertex are 0

  bool IsIndexed() const { return index_size != 0; }
};

struct VertexCopyFormat
{
  // Position, matrix indices, colour, normal, three texture units.
  static constexpr size_t MAX_ATTRIBUTES = 7;

  u8 stride = 0;
  u8 out_stride = 0;
  u8 num_attributes = 0;
  // The position comes first. An index of 0xFF or 0xFFFF for it means that the vertex isn't there.
  std::array<CopiedAttribute, MAX_ATTRIBUTES> attributes{};

  bool operator==(const VertexCopyFormat& other) const
  {
    return std::memcmp(this, &other, sizeof(other)) == 0;
  }
};
static_assert(std::has_unique_object_representations_v<VertexCopyFormat>);

// Where the arrays of the indexed attributes start, in the order of the attributes.
using CopyArrays = std::array<const u8*, VertexCopyFormat::MAX_ATTRIBUTES>;

struct CopyCode
{
  const void* code = nullptr;  // null if there can't be any
  // Always the same one for the same format, unless the code had to make room for others in
  // between. No other format ever gets it.
  u32 id = 0;
};
// Makes the code for a format, unless it's there already. It's good until the next call.
CopyCode GetCopyCode(const VertexCopyFormat& format);

// Has to be called before another core can run code for the first time.
void ForgetCopyCode();

// Copies the vertices from src to end, which must be at least one. Returns where the next one goes,
// or null if there's something in them that the code can't deal with. Indices aren't checked, so
// there has to be memory up to element 65,535 of each array, and for a few bytes after the
// vertices.
inline u8* CopyVertices(const void* code, const u8* src, const u8* end, u8* out,
                        const CopyArrays& arrays)
{
  return Common::CTR::CallCode<u8*>(code, src, out, end, arrays.data());
}
}  // namespace SW::CTRGPU
