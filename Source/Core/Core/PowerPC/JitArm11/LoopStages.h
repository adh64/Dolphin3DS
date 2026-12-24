// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// For the generated code of a loop's stages (see LoopJobs.h).
//
// Results of the VFP can be used eight cycles later, and while nothing waits for one, it begins an
// instruction in every cycle. So as a rule, there are two groups of four instructions between one
// that computes something and the one that needs it. Loading a register from the L1 cache takes a
// few cycles as well, and lines that aren't there yet get fetched ahead of time.

#pragma once

#include <initializer_list>

#include "Common/CommonTypes.h"
#include "Core/PowerPC/JitArm11/Arm11Emitter.h"

namespace LoopJobs
{
// The registers that have the same for all stages.
constexpr Arm11Gen::Reg FACTORS = Arm11Gen::R11;
constexpr Arm11Gen::Reg COUNT = Arm11Gen::R12;  // of samples

// The code that works on a list of jobs.
class Runner
{
public:
  // Always generates the same code for the same place.
  void GenerateCode(Arm11Gen::Arm11Emitter* emitter);

  // Works on the jobs from the one at R0 on. Called with BL, not in big-endian mode. Only keeps r4,
  // r5 and the stack pointer.
  const u8* GetCode() const { return m_code; }
  // Where the code of a job goes when it's done. It may change all registers but r4, r5, the stack
  // pointer and LR.
  const u8* GetNextJob() const { return m_next_job; }
  // The code of the last job.
  const u8* GetEnd() const { return m_end; }

private:
  const u8* m_code = nullptr;
  const u8* m_next_job = nullptr;
  const u8* m_end = nullptr;
};

inline const u8* BeginStage(Arm11Gen::Arm11Emitter* code)
{
  const u8* const begin = code->GetCodePtr();
  code->SETEND(true);
  return begin;
}

// Emits an instruction for each of several samples. Their values are in consecutive registers from
// the given ones on. Factors are the same for all.
class Samples
{
public:
  Samples(Arm11Gen::Arm11Emitter* code, u32 count) : m_code(*code), m_count(count) {}

  void Load(u32 to, Arm11Gen::Reg address, s32 offset = 0) const
  {
    ForEach([&](u32 i) { m_code.VLDR_S(to + i, address, offset + GetSize(i)); });
  }
  void Store(u32 from, Arm11Gen::Reg address, s32 offset = 0) const
  {
    ForEach([&](u32 i) { m_code.VSTR_S(from + i, address, offset + GetSize(i)); });
  }
  void FromInteger(u32 value) const
  {
    ForEach([&](u32 i) { m_code.VCVT_S_from_S32(value + i, value + i); });
  }
  // Rounds toward zero, or like the guest's FPSCR says.
  void ToInteger(u32 value) const
  {
    ForEach([&](u32 i) { m_code.VCVTZ_S32_from_S(value + i, value + i); });
  }
  void RoundToInteger(u32 value) const
  {
    ForEach([&](u32 i) { m_code.VCVT_S32_from_S(value + i, value + i); });
  }
  void Add(u32 to, u32 a, u32 b) const
  {
    ForEach([&](u32 i) { m_code.VADD_S(to + i, a + i, b + i); });
  }
  void AddSame(u32 to, u32 a, u32 same) const
  {
    ForEach([&](u32 i) { m_code.VADD_S(to + i, a + i, same); });
  }
  void Multiply(u32 to, u32 a, u32 factor) const
  {
    ForEach([&](u32 i) { m_code.VMUL_S(to + i, a + i, factor); });
  }
  // to += a * factor, to -= a * factor, and to = a * factor - to. The products get rounded, too.
  void MultiplyAdd(u32 to, u32 a, u32 factor) const
  {
    ForEach([&](u32 i) { m_code.VMLA_S(to + i, a + i, factor); });
  }
  void MultiplySubtract(u32 to, u32 a, u32 factor) const
  {
    ForEach([&](u32 i) { m_code.VMLS_S(to + i, a + i, factor); });
  }
  void MultiplySubtractFrom(u32 to, u32 a, u32 factor) const
  {
    ForEach([&](u32 i) { m_code.VNMLS_S(to + i, a + i, factor); });
  }

  // Moves a pointer on to the next samples.
  void Advance(Arm11Gen::Reg address) const
  {
    m_code.ADD(address, address, Arm11Gen::Operand2::Imm(static_cast<u32>(GetSize(m_count))));
  }
  // The same for the guest's memory, where most lines aren't in the cache.
  void AdvanceLine(Arm11Gen::Reg address) const
  {
    Advance(address);
    if (m_count != 1)
      m_code.PLD(address, PREFETCH_DISTANCE);
  }

private:
  // Eight samples or so go through a stage while a line of the cache comes from memory.
  static constexpr s32 PREFETCH_DISTANCE = 48;

  static s32 GetSize(u32 count) { return static_cast<s32>(count * sizeof(u32)); }

  template <typename Function>
  void ForEach(Function function) const
  {
    for (u32 i = 0; i < m_count; ++i)
      function(i);
  }

  Arm11Gen::Arm11Emitter& m_code;
  const u32 m_count;
};

// Runs what function(Samples) emits until there's none left of COUNT: for as many samples at a time
// as the first of these numbers says, then for the next one. The last one has to be 1.
template <typename Function>
void EmitLoops(Arm11Gen::Arm11Emitter* code, std::initializer_list<u32> numbers, Function function)
{
  using namespace Arm11Gen;
  for (const u32 number : numbers)
  {
    code->SUBS(COUNT, COUNT, Operand2::Imm(number));
    const FixupBranch too_few = code->B(CC_LT);
    const u8* const loop = code->GetCodePtr();
    function(Samples(code, number));
    code->SUBS(COUNT, COUNT, Operand2::Imm(number));
    code->B(loop, CC_GE);
    code->SetJumpTarget(too_few);
    code->ADD(COUNT, COUNT, Operand2::Imm(number));
  }
}

// A low-pass filter for one or more channels: last = x * input_factor + last * feedback_factor,
// which is the result, and replaces x.
struct LowPass
{
  // That many samples go through it at a time. COUNT is how often, which may be a few samples too
  // many. It reads a little more than it changes.
  static constexpr u32 SAMPLES = 8;
  static constexpr u32 SAMPLES_AHEAD = 4;

  // Its registers.
  static constexpr Arm11Gen::Reg BUFFERS = Arm11Gen::R0;       // of the channel in the middle
  static constexpr Arm11Gen::Reg LAST_RESULTS = Arm11Gen::R1;  // in the guest's memory: singles
  static constexpr Arm11Gen::Reg LAST_SAMPLES = Arm11Gen::R2;  // of the channel in the middle

  u32 channels;
  s32 buffer_bytes;  // From one channel's buffer to the next one's. (There's a sample in between.)
  bool is_negative;  // x has the other sign.
  s32 input_factor;  // where these are at FACTORS
  s32 feedback_factor;

  void Emit(Arm11Gen::Arm11Emitter* code) const;
};
}  // namespace LoopJobs
