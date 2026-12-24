// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoBackends/Software/CTRVertexCopy.h"

#include <algorithm>
#include <bit>
#include <span>
#include <vector>

#include "Common/Assert.h"
#include "Core/PowerPC/JitArm11/Arm11Emitter.h"
#include "Core/PowerPC/JitArm11/Arm11Scheduler.h"
#include "VideoBackends/Software/CTRVertex.h"

namespace SW::CTRGPU
{
namespace
{
using namespace Arm11Gen;

// Room for about 150 formats. Games use a few dozen.
constexpr size_t CODE_SIZE = 32 * 1024;
constexpr size_t MAX_FUNCTION_SIZE = 1024;
alignas(4096) u8 s_code[CODE_SIZE];
size_t s_code_used = 0;

struct Entry
{
  VertexCopyFormat format;
  CopyCode code;
};
std::vector<Entry> s_entries;
u32 s_last_id = 0;

// The arguments of the generated function.
constexpr Reg SRC = R0;
constexpr Reg OUT = R1;
constexpr Reg END = R2;
constexpr Reg ARRAYS = R3;

class CopyGenerator : private Arm11Emitter
{
public:
  CopyGenerator(const VertexCopyFormat& format, u8* begin, u8* end)
      : Arm11Emitter(begin, end), m_format(format)
  {
    for (const Reg reg : {R3, R4, R5, R6, R7, R8, R9, R10, R11, R12, LR})
      m_free_regs.push_back(reg);
  }

  // Returns the end of the code, or null if it can't be made.
  const u8* Generate();

private:
  // Where an attribute is. With SRC, the offset is the one in the game's vertex.
  struct Place
  {
    Reg base;
    u32 offset;
    bool is_temporary;  // the base register has to be freed
  };

  // A number that the code needs again and again.
  struct Constant
  {
    u32 value;
    Reg reg;
  };

  Reg Allocate();
  void Free(Reg reg) { m_free_regs.push_back(reg); }
  Reg GetConstant(u32 value);
  void FindConstants();

  void EmitBody();
  void EmitIndices();
  void EmitScaledIndex(Reg index, u32 factor);
  Place EmitAddress(const CopiedAttribute& attribute, size_t number);
  Reg EmitLoadWord(const CopiedAttribute& attribute, size_t number);
  void EmitAttribute(const CopiedAttribute& attribute, size_t number);
  void EmitBytes(const CopiedAttribute& attribute, size_t number);
  void EmitShorts(const CopiedAttribute& attribute, size_t number);
  void EmitFloats(const CopiedAttribute& attribute, size_t number);
  void EmitLoad(Reg reg, const Place& place, u32 offset, u32 size);
  void EmitStore(Reg reg, u32 offset);

  const VertexCopyFormat m_format;
  std::vector<Reg> m_free_regs;
  std::vector<Constant> m_constants;
  std::array<Reg, VertexCopyFormat::MAX_ATTRIBUTES> m_arrays{};
  std::array<Reg, VertexCopyFormat::MAX_ATTRIBUTES> m_indices{};  // R0: not loaded
  // The first load from the game's vertex adds the stride to SRC, which is then the address of
  // what's loaded. The first store does the same with OUT.
  u32 m_first_offset = 0;
  bool m_source_moved = false;
  bool m_out_moved = false;
  bool m_failed = false;
};

// An array's stride as factor << shift, with an odd factor.
struct Stride
{
  u32 factor;
  u32 shift;
};

Stride SplitStride(u32 stride)
{
  if (stride == 0)
    return {0, 0};
  const u32 shift = std::countr_zero(stride);
  return {stride >> shift, shift};
}

// Whether a single instruction with a shifted register multiplies by this odd number.
bool IsSimpleFactor(u32 factor)
{
  return std::has_single_bit(factor - 1) || std::has_single_bit(factor + 1);
}

// The register that has been free for the longest time: the more instructions there are between two
// uses, the better they can be reordered.
Reg CopyGenerator::Allocate()
{
  if (m_free_regs.empty())
  {
    m_failed = true;
    return R12;
  }
  const Reg reg = m_free_regs.front();
  m_free_regs.erase(m_free_regs.begin());
  return reg;
}

Reg CopyGenerator::GetConstant(u32 value)
{
  const auto it = std::ranges::find(m_constants, value, &Constant::value);
  if (it != m_constants.end())
    return it->reg;
  const Reg reg = Allocate();
  m_constants.push_back({value, reg});
  return reg;
}

// Adding this to a float's bits, less the sign, gives a carry if it isn't for the GPU (IsGpuFloat).
constexpr u32 FLOAT_CHECK = 0 - (std::bit_cast<u32>(MAX_GPU_FLOAT) << 1);

void CopyGenerator::FindConstants()
{
  for (size_t i = 0; i < m_format.num_attributes; ++i)
  {
    const CopiedAttribute& attribute = m_format.attributes[i];
    if (attribute.IsIndexed())
    {
      const u32 factor = SplitStride(attribute.array_stride).factor;
      if (factor > 1 && !IsSimpleFactor(factor))
        GetConstant(factor);
    }
    if (attribute.type == CopyType::Float)
      GetConstant(FLOAT_CHECK);
    const bool needs_zero = attribute.type == CopyType::Float ?
                                attribute.elements < attribute.out_elements :
                                attribute.elements == 2 && attribute.out_elements == 3;
    if (needs_zero)
      GetConstant(0);
  }
}

void CopyGenerator::EmitLoad(Reg reg, const Place& place, u32 offset, u32 size)
{
  s32 distance = static_cast<s32>(place.offset + offset);
  if (place.base == SRC)
  {
    distance -= static_cast<s32>(m_first_offset);
    if (!m_source_moved)
    {
      ASSERT(distance == 0);
      m_source_moved = true;
      if (size == 4)
        LDR(reg, SRC, m_format.stride, Indexing::Pre);
      else if (size == 2)
        LDRH(reg, SRC, m_format.stride, Indexing::Pre);
      else
        LDRB(reg, SRC, m_format.stride, Indexing::Pre);
      return;
    }
  }
  if (size == 4)
    LDR(reg, place.base, distance);
  else if (size == 2)
    LDRH(reg, place.base, distance);
  else
    LDRB(reg, place.base, distance);
}

void CopyGenerator::EmitStore(Reg reg, u32 offset)
{
  if (!m_out_moved)
  {
    ASSERT(offset == 0);
    m_out_moved = true;
    STR(reg, OUT, m_format.out_stride, Indexing::Pre);
    return;
  }
  STR(reg, OUT, static_cast<s32>(offset));
}

// Loads the indices. If the one for the position means that there's no vertex, the carry flag gets
// set, and from then on it stays that way.
void CopyGenerator::EmitIndices()
{
  for (size_t i = 0; i < m_format.num_attributes; ++i)
  {
    const CopiedAttribute& attribute = m_format.attributes[i];
    if (!attribute.IsIndexed() || m_indices[i] != R0)
      continue;
    const Place place{SRC, attribute.offset, false};
    const Reg index = Allocate();
    m_indices[i] = index;
    if (attribute.index_size == 1)
    {
      EmitLoad(index, place, 0, 1);
      if (i == 0)
      {
        const Reg shifted = Allocate();
        LSL(shifted, index, 24);
        CMN(shifted, Operand2::Imm(1 << 24), CC_LO);
        Free(shifted);
      }
      continue;
    }

    // Two indices next to each other take one load. The first one ends up in the upper half.
    size_t next = i + 1;
    while (next < m_format.num_attributes &&
           (m_format.attributes[next].index_size != 2 ||
            m_format.attributes[next].offset != attribute.offset + 2))
    {
      ++next;
    }
    const bool is_pair = next < m_format.num_attributes;
    if (!is_pair && i != 0)
    {
      EmitLoad(index, place, 0, 2);
      REV16(index, index);
      continue;
    }
    EmitLoad(index, place, 0, 4);
    REV(index, index);
    if (i == 0)
      CMN(index, Operand2::Imm(1 << 16), CC_LO);
    if (is_pair)
    {
      m_indices[next] = Allocate();
      UXTH(m_indices[next], index);
    }
    LSR(index, index, 16);
  }
}

void CopyGenerator::EmitScaledIndex(Reg index, u32 factor)
{
  if (factor == 1)
    return;
  if (std::has_single_bit(factor - 1))
    ADD(index, index, Operand2::Reg(index, ST_LSL, std::countr_zero(factor - 1)));
  else if (std::has_single_bit(factor + 1))
    RSB(index, index, Operand2::Reg(index, ST_LSL, std::countr_zero(factor + 1)));
  else
    MUL(index, index, GetConstant(factor));
}

CopyGenerator::Place CopyGenerator::EmitAddress(const CopiedAttribute& attribute, size_t number)
{
  if (!attribute.IsIndexed())
    return {SRC, attribute.offset, false};
  const Reg index = m_indices[number];
  const Stride stride = SplitStride(attribute.array_stride);
  if (stride.factor == 0)
  {
    Free(index);
    return {m_arrays[number], 0, false};
  }
  EmitScaledIndex(index, stride.factor);
  ADD(index, m_arrays[number], Operand2::Reg(index, ST_LSL, stride.shift));
  return {index, 0, true};
}

// Loads an attribute's first four bytes.
Reg CopyGenerator::EmitLoadWord(const CopiedAttribute& attribute, size_t number)
{
  if (!attribute.IsIndexed())
  {
    const Reg word = Allocate();
    EmitLoad(word, {SRC, attribute.offset, false}, 0, 4);
    return word;
  }
  const Reg index = m_indices[number];
  const Stride stride = SplitStride(attribute.array_stride);
  if (stride.factor == 0)
  {
    LDR(index, m_arrays[number]);
    return index;
  }
  EmitScaledIndex(index, stride.factor);
  LDR(index, m_arrays[number], index, stride.shift);
  return index;
}

void CopyGenerator::EmitBytes(const CopiedAttribute& attribute, size_t number)
{
  const bool is_signed = attribute.type == CopyType::S8;
  // The first and the third byte, as two halves.
  const auto extend = [this, is_signed](Reg to, Reg from, u32 rotation) {
    if (is_signed)
      SXTB16(to, from, rotation);
    else
      UXTB16(to, from, rotation);
  };
  const Reg first = EmitLoadWord(attribute, number);
  if (attribute.elements == 1)
  {
    if (is_signed)
    {
      SXTB(first, first);
      UXTH(first, first);
    }
    else
    {
      UXTB(first, first);
    }
    EmitStore(first, attribute.out_offset);
    Free(first);
    return;
  }

  const Reg second = Allocate();
  extend(second, first, 8);
  extend(first, first, 0);
  PKHBT(second, first, second, 16);
  EmitStore(second, attribute.out_offset);
  Free(second);
  if (attribute.elements == 3)
  {
    LSR(first, first, 16);
    EmitStore(first, attribute.out_offset + 4);
  }
  else if (attribute.out_elements == 3)
  {
    EmitStore(GetConstant(0), attribute.out_offset + 4);
  }
  Free(first);
}

void CopyGenerator::EmitShorts(const CopiedAttribute& attribute, size_t number)
{
  if (attribute.elements == 1)
  {
    const Place place = EmitAddress(attribute, number);
    const Reg value = place.is_temporary ? place.base : Allocate();
    EmitLoad(value, place, 0, 2);
    REV16(value, value);
    EmitStore(value, attribute.out_offset);
    Free(value);
    return;
  }
  if (attribute.elements == 2)
  {
    const Reg value = EmitLoadWord(attribute, number);
    REV16(value, value);
    EmitStore(value, attribute.out_offset);
    Free(value);
    if (attribute.out_elements == 3)
      EmitStore(GetConstant(0), attribute.out_offset + 4);
    return;
  }
  const Place place = EmitAddress(attribute, number);
  const Reg first = Allocate();
  const Reg third = place.is_temporary ? place.base : Allocate();
  EmitLoad(first, place, 0, 4);
  EmitLoad(third, place, 4, 2);
  REV16(first, first);
  REV16(third, third);
  EmitStore(first, attribute.out_offset);
  EmitStore(third, attribute.out_offset + 4);
  Free(first);
  Free(third);
}

void CopyGenerator::EmitFloats(const CopiedAttribute& attribute, size_t number)
{
  const auto convert = [&](Reg value, u32 element) {
    REV(value, value);
    CMN(GetConstant(FLOAT_CHECK), Operand2::Reg(value, ST_LSL, 1), CC_LO);
    EmitStore(value, attribute.out_offset + element * 4);
    Free(value);
  };
  if (attribute.elements == 1)
  {
    convert(EmitLoadWord(attribute, number), 0);
  }
  else
  {
    const Place place = EmitAddress(attribute, number);
    for (u32 i = 0; i < attribute.elements; ++i)
    {
      const bool is_last = i + 1 == attribute.elements;
      const Reg value = is_last && place.is_temporary ? place.base : Allocate();
      EmitLoad(value, place, i * 4, 4);
      convert(value, i);
    }
  }
  for (u32 i = attribute.elements; i < attribute.out_elements; ++i)
    EmitStore(GetConstant(0), attribute.out_offset + i * 4);
}

void CopyGenerator::EmitAttribute(const CopiedAttribute& attribute, size_t number)
{
  switch (attribute.type)
  {
  case CopyType::Word:
  case CopyType::OpaqueWord:
  case CopyType::WordWithOne:
  {
    const Reg value = EmitLoadWord(attribute, number);
    if (attribute.type == CopyType::WordWithOne)
      BIC(value, value, Operand2::Imm(0xFF000000));
    if (attribute.type != CopyType::Word)
      ORR(value, value,
          Operand2::Imm(attribute.type == CopyType::OpaqueWord ? 0xFF000000 : 1 << 24));
    EmitStore(value, attribute.out_offset);
    Free(value);
    break;
  }
  case CopyType::S8:
  case CopyType::U8:
    EmitBytes(attribute, number);
    break;
  case CopyType::S16:
    EmitShorts(attribute, number);
    break;
  case CopyType::Float:
    EmitFloats(attribute, number);
    break;
  }
}

void CopyGenerator::EmitBody()
{
  EmitIndices();
  for (size_t i = 0; i < m_format.num_attributes; ++i)
    EmitAttribute(m_format.attributes[i], i);
}

const u8* CopyGenerator::Generate()
{
  const u32 saved = 0x4FF0;  // r4-r11 and lr
  PUSH(saved);
  u32 array_regs = 0;
  for (size_t i = 0; i < m_format.num_attributes; ++i)
  {
    if (!m_format.attributes[i].IsIndexed())
      continue;
    m_arrays[i] = Allocate();
    array_regs |= 1U << m_arrays[i];
  }
  // (All of them come before the constants, in the order of their numbers.)
  if (array_regs != 0)
    LDM(ARRAYS, array_regs);
  FindConstants();
  for (const Constant& constant : m_constants)
    MOVI2R(constant.reg, constant.value);

  // The indices get loaded first.
  const std::span attributes = std::span(m_format.attributes).first(m_format.num_attributes);
  const auto first = std::ranges::find_if(attributes, &CopiedAttribute::IsIndexed);
  m_first_offset = (first != attributes.end() ? *first : attributes.front()).offset;
  const u32 distance = m_format.stride - m_first_offset;
  SUB(SRC, SRC, Operand2::Imm(distance));
  SUB(END, END, Operand2::Imm(distance));
  SUB(OUT, OUT, Operand2::Imm(m_format.out_stride));
  CMN(SRC, Operand2::Imm(0));  // clears the carry flag

  const u8* const loop = GetCodePtr();
  EmitBody();
  // This leaves the carry flag alone.
  TEQ(SRC, Op(END));
  B(loop, CC_NE);

  ADD(R0, OUT, Operand2::Imm(m_format.out_stride));
  MOV(R0, Operand2::Imm(0), CC_HS);
  POP((saved & ~(1U << LR)) | 1U << PC);
  return m_failed || HasWriteFailed() ? nullptr : GetCodePtr();
}
}  // namespace

CopyCode GetCopyCode(const VertexCopyFormat& format)
{
  const auto it = std::ranges::find(s_entries, format, &Entry::format);
  if (it != s_entries.end())
    return it->code;

  static const bool s_is_executable = Common::CTR::MakeExecutable(s_code, CODE_SIZE);
  if (!s_is_executable)
    return {};
  if (s_code_used + MAX_FUNCTION_SIZE > CODE_SIZE)
    ForgetCopyCode();

  u8* const code = s_code + s_code_used;
  CopyGenerator generator(format, code, code + MAX_FUNCTION_SIZE);
  const u8* const end = generator.Generate();
  if (end)
  {
    const std::span<u32> words(reinterpret_cast<u32*>(code), reinterpret_cast<const u32*>(end));
    // (It has enough registers that none has to be used for something else right away.)
    constexpr u32 NO_REGISTERS = 0;
    Scheduler scheduler(OUT, NO_REGISTERS);
    scheduler.Run(words, words.size(), {});
    Common::CTR::FlushCode(code, end);
    // Functions start where a line of the instruction cache does.
    s_code_used = (end - s_code + 31) & ~size_t(31);
  }
  s_entries.push_back({format, {.code = end ? code : nullptr, .id = ++s_last_id}});
  return s_entries.back().code;
}

void ForgetCopyCode()
{
  s_entries.clear();
  s_code_used = 0;
}
}  // namespace SW::CTRGPU
