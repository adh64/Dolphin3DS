// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/PowerPC/JitArm11/LoopStages.h"

#include "Common/CommonTypes.h"
#include "Core/PowerPC/JitArm11/Arm11Emitter.h"
#include "Core/PowerPC/JitArm11/LoopJobs.h"

using namespace Arm11Gen;

namespace LoopJobs
{
void Runner::GenerateCode(Arm11Emitter* emitter)
{
  // What jobs have, in the order in which LDM loads it: r0-r3, r6-r12 and PC.
  constexpr u32 JOB_REGISTERS = 0x9FCF;
  constexpr Reg NEXT_JOB = LR;

  m_code = emitter->GetCodePtr();
  emitter->PUSH(1U << LR);
  emitter->MOV(NEXT_JOB, Operand2::Reg(R0));
  // Each stage comes back here.
  m_next_job = emitter->GetCodePtr();
  emitter->SETEND(false);
  static_assert(sizeof(Job::registers) == 11 * sizeof(u32));
  emitter->LDM(NEXT_JOB, JOB_REGISTERS, true);

  m_end = emitter->GetCodePtr();
  emitter->POP(1U << PC);
}

// Each sample needs the one before. So all channels go through this at the same time, and what else
// there is to do for other samples fills the gaps.
void LowPass::Emit(Arm11Emitter* code) const
{
  constexpr u32 INPUT_FACTOR = 24;
  constexpr u32 FEEDBACK_FACTOR = 25;
  constexpr u32 LAST = SAMPLES - 1;
  // There are registers for eight samples of each channel.
  const auto get_value = [this](u32 sample, u32 channel) {
    return sample % SAMPLES * channels + channel;
  };
  const auto get_offset = [this](u32 channel, s32 sample) {
    return static_cast<s32>(channel - channels / 2) * buffer_bytes +
           sample * static_cast<s32>(sizeof(u32));
  };
  const auto load = [&](u32 sample, s32 position) {
    for (u32 channel = 0; channel < channels; ++channel)
      code->VLDR_S(get_value(sample, channel), BUFFERS, get_offset(channel, position));
  };
  const auto store = [&](u32 sample, s32 position) {
    for (u32 channel = 0; channel < channels; ++channel)
      code->VSTR_S(get_value(sample, channel), BUFFERS, get_offset(channel, position));
  };
  const auto multiply = [&](u32 sample) {
    for (u32 channel = 0; channel < channels; ++channel)
    {
      const u32 value = get_value(sample, channel);
      if (is_negative)
        code->VNMUL_S(value, value, INPUT_FACTOR);
      else
        code->VMUL_S(value, value, INPUT_FACTOR);
    }
  };

  code->VLDR_S(INPUT_FACTOR, FACTORS, input_factor);
  code->VLDR_S(FEEDBACK_FACTOR, FACTORS, feedback_factor);
  for (u32 channel = 0; channel < channels; ++channel)
    code->VLDR_S(get_value(LAST, channel), LAST_RESULTS, channel * sizeof(u32));
  for (u32 i = 0; i < SAMPLES_AHEAD; ++i)
    load(i, i);
  for (u32 i = 0; i < SAMPLES_AHEAD - 1; ++i)
    multiply(i);

  const u8* const loop = code->GetCodePtr();
  for (u32 i = 0; i < SAMPLES; ++i)
  {
    const u32 last = i + LAST;
    for (u32 channel = 0; channel < channels; ++channel)
      code->VMLA_S(get_value(i, channel), get_value(last, channel), FEEDBACK_FACTOR);
    // (At first, that's the one from last time, which goes in front of the buffers.)
    store(last, static_cast<s32>(i) - 1);
    load(i + SAMPLES_AHEAD, i + SAMPLES_AHEAD);
    multiply(i + SAMPLES_AHEAD - 1);
  }
  code->ADD(BUFFERS, BUFFERS, Operand2::Imm(SAMPLES * sizeof(u32)));
  code->SUBS(COUNT, COUNT, Operand2::Imm(1));
  code->B(loop, CC_NE);
  store(LAST, -1);

  for (u32 channel = 0; channel < channels; ++channel)
    code->VLDR_S(channel, LAST_SAMPLES, get_offset(channel, 0));
  for (u32 channel = 0; channel < channels; ++channel)
    code->VSTR_S(channel, LAST_RESULTS, channel * sizeof(u32));
}
}  // namespace LoopJobs
