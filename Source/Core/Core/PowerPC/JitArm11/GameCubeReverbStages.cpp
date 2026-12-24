// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// The generated code of the reverb's stages.

#include "Core/PowerPC/JitArm11/GameCubeReverb.h"

#include <array>
#include <cstddef>

#include "Common/CommonTypes.h"
#include "Core/PowerPC/BigEndianState.h"
#include "Core/PowerPC/JitArm11/Arm11Emitter.h"
#include "Core/PowerPC/JitArm11/LoopStages.h"

using namespace Arm11Gen;
using namespace LoopJobs;

namespace
{
// Where a floating point register is after the one that a register points to.
using Slot = PowerPC::PairedSingles::Slot;
constexpr s32 GetPS0(u32 fpr)
{
  return fpr * sizeof(Slot) + offsetof(Slot, ps0_single);
}
constexpr s32 GetPS1(u32 fpr)
{
  return fpr * sizeof(Slot) + offsetof(Slot, ps1);
}
}  // namespace

void GameCubeReverb::GenerateCode(Arm11Emitter* emitter, const Runner& runner)
{
  m_next_job = runner.GetNextJob();
  m_end = runner.GetEnd();
  GenerateCombs(emitter);
  GenerateCombsEnd(emitter);
  GenerateAllPasses(emitter);
  GenerateLowPass(emitter);
  GenerateLastStage(emitter);
  GenerateAllPassesEnd(emitter);
  GenerateCrosstalk(emitter);
}

// Three comb filters side by side. For each of them:
//   d = line[i]; line[j] = x + d * c; sum += d
void GameCubeReverb::GenerateCombs(Arm11Emitter* emitter)
{
  constexpr Reg INPUT = R0;
  constexpr std::array<Reg, COMBS> READ{R1, R2, R3};
  constexpr std::array<Reg, COMBS> WRITE{R6, R7, R8};
  constexpr Reg SUMS = R9;
  constexpr std::array<u32, COMBS> FACTOR{0, 1, 2};
  constexpr u32 SAMPLE = 4;
  constexpr std::array<u32, COMBS> DELAYED{8, 12, 16};
  constexpr std::array<u32, COMBS> NEW{20, 24, 28};
  constexpr u32 SUM = DELAYED[0];

  m_combs = BeginStage(emitter);
  for (u32 i = 0; i < COMBS; ++i)
    emitter->VLDR_S(FACTOR[i], FACTORS, offsetof(Factors, combs) + i * sizeof(u32));
  EmitLoops(emitter, {4, 1}, [&](const Samples& samples) {
    samples.Load(SAMPLE, INPUT);
    samples.Load(DELAYED[0], READ[0]);
    samples.FromInteger(SAMPLE);
    samples.Multiply(NEW[0], DELAYED[0], FACTOR[0]);
    samples.Load(DELAYED[1], READ[1]);
    samples.Load(DELAYED[2], READ[2]);
    samples.Add(NEW[0], SAMPLE, NEW[0]);
    samples.Multiply(NEW[1], DELAYED[1], FACTOR[1]);
    samples.Multiply(NEW[2], DELAYED[2], FACTOR[2]);
    samples.Add(SUM, DELAYED[0], DELAYED[1]);
    samples.Add(NEW[1], SAMPLE, NEW[1]);
    samples.Add(NEW[2], SAMPLE, NEW[2]);
    samples.Store(NEW[0], WRITE[0]);
    samples.Add(SUM, SUM, DELAYED[2]);
    samples.Store(NEW[1], WRITE[1]);
    samples.AdvanceLine(INPUT);
    for (const Reg line : READ)
      samples.AdvanceLine(line);
    samples.Store(NEW[2], WRITE[2]);
    samples.Store(SUM, SUMS);
    for (const Reg line : WRITE)
      samples.Advance(line);
    samples.Advance(SUMS);
  });
  emitter->B(m_next_job);
}

// The next round gets what comes out of the lines now, and the last one has the sum of that.
void GameCubeReverb::GenerateCombsEnd(Arm11Emitter* emitter)
{
  constexpr std::array<Reg, COMBS> LINE{R0, R1, R2};
  constexpr Reg LAST_SUM = R3;
  constexpr Reg FPRS = R6;
  constexpr u32 SUM = COMBS;

  m_combs_end = BeginStage(emitter);
  for (u32 i = 0; i < COMBS; ++i)
    emitter->VLDR_S(i, LINE[i], 0);
  // (The first one gets there with an instruction that only copies one half.)
  emitter->VSTR_S(0, FPRS, GetPS0(0));
  emitter->VADD_S(SUM, 0, 1);
  for (u32 i = 1; i < COMBS; ++i)
  {
    emitter->VSTR_S(i, FPRS, GetPS0(i));
    emitter->VSTR_S(i, FPRS, GetPS1(i));
  }
  emitter->VADD_S(SUM, SUM, 2);
  emitter->VSTR_S(SUM, LAST_SUM, 0);
  emitter->B(m_next_job);
}

// Two all-pass filters, one after the other. Each of them:
//   d = line[i]; line[j] = x + d * g; result = d - line[j] * g
// All results here have the other sign. (Computing d - y * g at once isn't the same as the
// console's -(y * g - d) if that's zero.)
void GameCubeReverb::GenerateAllPasses(Arm11Emitter* emitter)
{
  constexpr Reg BUFFER = R0;
  constexpr std::array<Reg, 2> READ{R1, R3};
  constexpr std::array<Reg, 2> WRITE{R2, R6};
  constexpr u32 FACTOR = 0;
  constexpr u32 VALUE = 8;
  constexpr u32 DELAYED = 16;
  constexpr u32 OTHER_DELAYED = 24;

  m_all_passes = BeginStage(emitter);
  emitter->VLDR_S(FACTOR, FACTORS, offsetof(Factors, all_pass));
  EmitLoops(emitter, {8, 4, 1}, [&](const Samples& samples) {
    samples.Load(VALUE, BUFFER);
    samples.Load(DELAYED, READ[0]);
    samples.MultiplyAdd(VALUE, DELAYED, FACTOR);
    samples.Load(OTHER_DELAYED, READ[1]);
    samples.MultiplySubtractFrom(DELAYED, VALUE, FACTOR);
    samples.Store(VALUE, WRITE[0]);
    samples.AdvanceLine(READ[0]);
    samples.Advance(WRITE[0]);
    samples.MultiplySubtractFrom(DELAYED, OTHER_DELAYED, FACTOR);
    samples.AdvanceLine(READ[1]);
    samples.MultiplySubtractFrom(OTHER_DELAYED, DELAYED, FACTOR);
    samples.Store(DELAYED, WRITE[1]);
    samples.Advance(WRITE[1]);
    samples.Store(OTHER_DELAYED, BUFFER);
    samples.Advance(BUFFER);
  });
  emitter->B(m_next_job);
}

void GameCubeReverb::GenerateLowPass(Arm11Emitter* emitter)
{
  constexpr LowPass LOW_PASS{
      .channels = 1,
      .buffer_bytes = 0,
      .is_negative = true,
      .input_factor = offsetof(Factors, low_pass_input),
      .feedback_factor = offsetof(Factors, low_pass_feedback),
  };
  m_low_pass = BeginStage(emitter);
  LOW_PASS.Emit(emitter);
  emitter->B(m_next_job);
}

// Another all-pass filter. Then the reverb joins the game's samples.
void GameCubeReverb::GenerateLastStage(Arm11Emitter* emitter)
{
  constexpr Reg BUFFER = R0;
  constexpr Reg READ = R1;
  constexpr Reg WRITE = R2;
  constexpr Reg SAMPLES = R3;
  constexpr u32 FACTOR = 0;
  constexpr u32 REVERB_FACTOR = 1;
  constexpr u32 SAMPLE_FACTOR = 2;
  constexpr u32 VALUE = 8;
  constexpr u32 DELAYED = 16;
  constexpr u32 RESULT = 24;

  m_last_stage = BeginStage(emitter);
  emitter->VLDR_S(FACTOR, FACTORS, offsetof(Factors, all_pass));
  emitter->VLDR_S(REVERB_FACTOR, FACTORS, offsetof(Factors, reverb));
  emitter->VLDR_S(SAMPLE_FACTOR, FACTORS, offsetof(Factors, sample));
  EmitLoops(emitter, {8, 4, 1}, [&](const Samples& samples) {
    samples.Load(VALUE, BUFFER);
    samples.Load(DELAYED, READ);
    samples.Load(RESULT, SAMPLES);
    samples.MultiplyAdd(VALUE, DELAYED, FACTOR);
    samples.FromInteger(RESULT);
    samples.MultiplySubtractFrom(DELAYED, VALUE, FACTOR);
    samples.Multiply(RESULT, RESULT, SAMPLE_FACTOR);
    samples.Store(VALUE, WRITE);
    samples.MultiplySubtract(RESULT, DELAYED, REVERB_FACTOR);
    samples.Advance(BUFFER);
    samples.AdvanceLine(READ);
    samples.Advance(WRITE);
    samples.ToInteger(RESULT);
    samples.Store(RESULT, SAMPLES);
    samples.Advance(SAMPLES);
  });
  emitter->B(m_next_job);
}

// The next round gets what comes out of the lines now.
void GameCubeReverb::GenerateAllPassesEnd(Arm11Emitter* emitter)
{
  constexpr std::array<Reg, ALL_PASSES> LINE{R0, R1, R2};
  constexpr Reg FPRS = R3;

  m_all_passes_end = BeginStage(emitter);
  for (u32 i = 0; i < ALL_PASSES; ++i)
    emitter->VLDR_S(i, LINE[i], 0);
  for (u32 i = 0; i < ALL_PASSES; ++i)
  {
    emitter->VSTR_S(i, FPRS, GetPS0(i));
    emitter->VSTR_S(i, FPRS, GetPS1(i));
  }
  emitter->B(m_next_job);
}

void GameCubeReverb::GenerateCrosstalk(Arm11Emitter* emitter)
{
  constexpr Reg LEFT = R0;
  constexpr Reg RIGHT = R1;
  constexpr std::array<u32, 2> FROM_LEFT{0, 1};
  constexpr std::array<u32, 2> FROM_RIGHT{2, 3};
  constexpr u32 LEFT_SAMPLE = 4;
  constexpr u32 RIGHT_SAMPLE = 8;
  constexpr std::array<u32, 2> RESULT{12, 16};

  m_crosstalk = BeginStage(emitter);
  for (u32 i = 0; i < 2; ++i)
  {
    emitter->VLDR_S(FROM_LEFT[i], FACTORS, offsetof(Factors, from_left) + i * sizeof(u32));
    emitter->VLDR_S(FROM_RIGHT[i], FACTORS, offsetof(Factors, from_right) + i * sizeof(u32));
  }
  EmitLoops(emitter, {4, 1}, [&](const Samples& samples) {
    samples.Load(LEFT_SAMPLE, LEFT);
    samples.Load(RIGHT_SAMPLE, RIGHT);
    samples.FromInteger(LEFT_SAMPLE);
    samples.FromInteger(RIGHT_SAMPLE);
    for (u32 i = 0; i < 2; ++i)
      samples.Multiply(RESULT[i], LEFT_SAMPLE, FROM_LEFT[i]);
    for (u32 i = 0; i < 2; ++i)
      samples.MultiplyAdd(RESULT[i], RIGHT_SAMPLE, FROM_RIGHT[i]);
    for (const u32 result : RESULT)
      samples.RoundToInteger(result);
    samples.Store(RESULT[0], LEFT);
    samples.Store(RESULT[1], RIGHT);
    samples.AdvanceLine(LEFT);
    samples.AdvanceLine(RIGHT);
  });
  emitter->B(m_next_job);
}
