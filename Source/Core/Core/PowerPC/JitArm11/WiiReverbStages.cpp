// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// The generated code of the reverb's stages.

#include "Core/PowerPC/JitArm11/WiiReverb.h"

#include <array>
#include <cstddef>

#include "Common/CommonTypes.h"
#include "Core/PowerPC/JitArm11/Arm11Emitter.h"
#include "Core/PowerPC/JitArm11/LoopStages.h"

using namespace Arm11Gen;
using namespace LoopJobs;

void WiiReverb::GenerateCode(Arm11Emitter* emitter, const Runner& runner)
{
  m_next_job = runner.GetNextJob();
  m_end = runner.GetEnd();
  GenerateSum(emitter);
  GenerateFirstStages(emitter, false);
  GenerateFirstStages(emitter, true);
  GenerateAllPasses(emitter);
  GenerateLowPass(emitter);
  GenerateLastAllPass(emitter);
  GenerateMix(emitter);
}

// The sum of two buffers with a channel's samples.
void WiiReverb::GenerateSum(Arm11Emitter* emitter)
{
  constexpr Reg FIRST = R0;
  constexpr Reg SECOND = R1;
  constexpr Reg SUM = R2;
  m_sum = BeginStage(emitter);
  const u8* const loop = emitter->GetCodePtr();
  emitter->LDR(R3, FIRST, sizeof(u32), Indexing::Post);
  emitter->LDR(R6, SECOND, sizeof(u32), Indexing::Post);
  emitter->SUBS(COUNT, COUNT, Operand2::Imm(1));
  emitter->ADD(R3, R3, Operand2::Reg(R6));
  emitter->STR(R3, SUM, sizeof(u32), Indexing::Post);
  emitter->B(loop, CC_NE);
  emitter->B(m_next_job);
}

// The early echoes, a delay for the rest, and three comb filters side by side:
//   early = k0 * line[tap0] + k1 * line[tap1] + k2 * line[tap2]; line[tap2] = x
//   y = delayed(x)
//   for each comb: d = line[i]; line[i] = y + d * c; reverb += d
void WiiReverb::GenerateFirstStages(Arm11Emitter* emitter, bool has_pre_delay)
{
  constexpr Reg INPUT = R0;
  constexpr std::array<Reg, TAPS> EARLY{R1, R2, R3};
  constexpr Reg PRE_DELAY = R6;
  constexpr std::array<Reg, COMBS> COMB{R7, R8, R9};
  constexpr Reg BUFFERS = R10;

  constexpr std::array<u32, TAPS> EARLY_FACTOR{0, 1, 2};
  constexpr std::array<u32, COMBS> COMB_FACTOR{3, 4, 5};
  constexpr u32 ZERO = 6;
  constexpr u32 SAMPLE = 8;
  constexpr u32 EARLY_SUM = 12;
  constexpr u32 REVERB_SUM = 20;
  constexpr u32 DELAYED = 24;
  constexpr u32 NEW = 28;
  // What goes to the combs, and registers that nothing else is in by then.
  const u32 comb_input = has_pre_delay ? 16 : SAMPLE;
  const u32 other_delayed = has_pre_delay ? SAMPLE : 16;
  constexpr u32 OTHER_NEW = EARLY_SUM;

  m_first_stages[has_pre_delay] = BeginStage(emitter);
  for (u32 i = 0; i < TAPS; ++i)
    emitter->VLDR_S(EARLY_FACTOR[i], FACTORS, offsetof(Factors, early) + i * sizeof(u32));
  for (u32 i = 0; i < COMBS; ++i)
    emitter->VLDR_S(COMB_FACTOR[i], FACTORS, offsetof(Factors, combs) + i * sizeof(u32));
  emitter->VLDR_S(ZERO, FACTORS, offsetof(Factors, zero));

  EmitLoops(emitter, {4, 1}, [&](const Samples& samples) {
    samples.Load(SAMPLE, INPUT);
    samples.Load(DELAYED, EARLY[0]);
    samples.FromInteger(SAMPLE);
    samples.Multiply(EARLY_SUM, DELAYED, EARLY_FACTOR[0]);
    samples.Load(DELAYED, EARLY[1]);
    samples.Load(NEW, EARLY[2]);
    samples.MultiplyAdd(EARLY_SUM, DELAYED, EARLY_FACTOR[1]);
    samples.Store(SAMPLE, EARLY[2]);
    if (has_pre_delay)
      samples.Load(comb_input, PRE_DELAY);
    else
      samples.Load(DELAYED, COMB[0]);
    samples.MultiplyAdd(EARLY_SUM, NEW, EARLY_FACTOR[2]);
    if (has_pre_delay)
    {
      samples.Store(SAMPLE, PRE_DELAY);
      samples.Load(DELAYED, COMB[0]);
      samples.AdvanceLine(PRE_DELAY);
    }
    samples.AdvanceLine(INPUT);
    for (const Reg tap : EARLY)
      samples.AdvanceLine(tap);

    samples.Multiply(NEW, DELAYED, COMB_FACTOR[0]);
    samples.Load(other_delayed, COMB[1]);
    // (0 + -0 isn't -0.)
    samples.AddSame(REVERB_SUM, DELAYED, ZERO);
    samples.Store(EARLY_SUM, BUFFERS, TO_EARLY);
    samples.Add(NEW, comb_input, NEW);
    samples.Multiply(OTHER_NEW, other_delayed, COMB_FACTOR[1]);
    samples.Load(DELAYED, COMB[2]);
    samples.Add(REVERB_SUM, REVERB_SUM, other_delayed);
    samples.Add(OTHER_NEW, comb_input, OTHER_NEW);
    samples.Store(NEW, COMB[0]);
    samples.Multiply(NEW, DELAYED, COMB_FACTOR[2]);
    samples.Add(REVERB_SUM, REVERB_SUM, DELAYED);
    samples.Store(OTHER_NEW, COMB[1]);
    samples.Add(NEW, comb_input, NEW);
    samples.AdvanceLine(COMB[0]);
    samples.AdvanceLine(COMB[1]);
    samples.Store(REVERB_SUM, BUFFERS, TO_REVERB);
    samples.Advance(BUFFERS);
    samples.Store(NEW, COMB[2]);
    samples.AdvanceLine(COMB[2]);
  });
  emitter->B(m_next_job);
}

// Two all-pass filters, one after the other. Each of them:
//   d = line[i]; line[i] = x + d * g; result = d - line[i] * g
void WiiReverb::GenerateAllPasses(Arm11Emitter* emitter)
{
  constexpr Reg BUFFER = R0;
  constexpr std::array<Reg, ALL_PASSES> LINE{R1, R2};
  constexpr u32 FACTOR = 0;
  constexpr u32 VALUE = 8;
  constexpr u32 DELAYED = 16;
  constexpr u32 OTHER_DELAYED = 24;

  m_all_passes = BeginStage(emitter);
  emitter->VLDR_S(FACTOR, FACTORS, offsetof(Factors, all_pass));
  EmitLoops(emitter, {8, 4, 1}, [&](const Samples& samples) {
    samples.Load(VALUE, BUFFER);
    samples.Load(DELAYED, LINE[0]);
    samples.MultiplyAdd(VALUE, DELAYED, FACTOR);
    samples.Load(OTHER_DELAYED, LINE[1]);
    samples.MultiplySubtract(DELAYED, VALUE, FACTOR);
    samples.Store(VALUE, LINE[0]);
    samples.MultiplyAdd(DELAYED, OTHER_DELAYED, FACTOR);
    samples.AdvanceLine(LINE[0]);
    samples.MultiplySubtract(OTHER_DELAYED, DELAYED, FACTOR);
    samples.Store(DELAYED, LINE[1]);
    samples.AdvanceLine(LINE[1]);
    samples.Store(OTHER_DELAYED, BUFFER);
    samples.Advance(BUFFER);
  });
  emitter->B(m_next_job);
}

void WiiReverb::GenerateLowPass(Arm11Emitter* emitter)
{
  constexpr LowPass LOW_PASS{
      .channels = CHANNELS,
      .buffer_bytes = BUFFER_BYTES,
      .is_negative = false,
      .input_factor = offsetof(Factors, low_pass_input),
      .feedback_factor = offsetof(Factors, low_pass_feedback),
  };
  m_low_pass = BeginStage(emitter);
  LOW_PASS.Emit(emitter);
  emitter->B(m_next_job);
}

// Another all-pass filter. Then the early echoes join the reverb.
void WiiReverb::GenerateLastAllPass(Arm11Emitter* emitter)
{
  constexpr Reg BUFFERS = R0;
  constexpr Reg LINE = R1;
  constexpr u32 FACTOR = 0;
  constexpr u32 REVERB_FACTOR = 1;
  constexpr u32 VALUE = 8;
  constexpr u32 DELAYED = 12;
  constexpr u32 SUM = 16;

  m_last_all_pass = BeginStage(emitter);
  emitter->VLDR_S(FACTOR, FACTORS, offsetof(Factors, all_pass));
  emitter->VLDR_S(REVERB_FACTOR, FACTORS, offsetof(Factors, reverb));
  EmitLoops(emitter, {4, 1}, [&](const Samples& samples) {
    samples.Load(VALUE, BUFFERS, TO_REVERB);
    samples.Load(DELAYED, LINE);
    samples.MultiplyAdd(VALUE, DELAYED, FACTOR);
    samples.Load(SUM, BUFFERS, TO_EARLY);
    samples.MultiplySubtract(DELAYED, VALUE, FACTOR);
    samples.Store(VALUE, LINE);
    samples.AdvanceLine(LINE);
    samples.MultiplyAdd(SUM, DELAYED, REVERB_FACTOR);
    samples.Store(SUM, BUFFERS, TO_REVERB);
    samples.Advance(BUFFERS);
  });
  emitter->B(m_next_job);
}

// Each channel gets something of the others, and a volume. Then they're integers again.
void WiiReverb::GenerateMix(Arm11Emitter* emitter)
{
  constexpr Reg BUFFERS = R0;  // of the second channel
  constexpr std::array<Reg, CHANNELS> OUTPUT{R1, R2, R3};
  constexpr Reg VOLUME_BITS = R6;
  constexpr u32 CROSSTALK = 0;
  constexpr u32 VOLUME = 1;
  constexpr std::array<u32, CHANNELS> VALUE{4, 8, 12};
  constexpr std::array<u32, CHANNELS> OTHERS{16, 20, 24};

  m_mix = BeginStage(emitter);
  emitter->VLDR_S(CROSSTALK, FACTORS, offsetof(Factors, crosstalk));
  emitter->VMOV_R_to_S(VOLUME, VOLUME_BITS);
  EmitLoops(emitter, {4, 1}, [&](const Samples& samples) {
    for (u32 i = 0; i < CHANNELS; ++i)
      samples.Load(VALUE[i], BUFFERS, (static_cast<s32>(i) - 1) * BUFFER_BYTES);
    samples.Advance(BUFFERS);
    samples.Add(OTHERS[0], VALUE[1], VALUE[2]);
    samples.Add(OTHERS[1], VALUE[0], VALUE[2]);
    samples.Add(OTHERS[2], VALUE[0], VALUE[1]);
    for (u32 i = 0; i < CHANNELS; ++i)
      samples.MultiplyAdd(VALUE[i], OTHERS[i], CROSSTALK);
    for (const u32 value : VALUE)
      samples.Multiply(value, value, VOLUME);
    for (const u32 value : VALUE)
      samples.ToInteger(value);
    // The game's buffers may be the same ones, so this order counts.
    for (u32 i = 0; i < CHANNELS; ++i)
      samples.Store(VALUE[i], OUTPUT[i]);
    for (const Reg output : OUTPUT)
      samples.Advance(output);
  });
  emitter->B(m_next_job);
}
