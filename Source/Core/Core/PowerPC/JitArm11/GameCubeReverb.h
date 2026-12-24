// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// The best reverb of the sound library that comes with the GameCube's SDK. (Sonic Adventure 2
// Battle has it.)
//
// It has two loops. The first one sends the samples of one channel through six delay lines. When
// the left and the right channel are done, the second one gives each of them a part of the other.
//
// Each delay line has a position where samples go in, and another one where they come out. The loop
// takes the next one out at the end of a round, and leaves it in a register until it's needed. The
// code here doesn't: it reads all of them again.

#pragma once

#include <array>

#include "Common/CommonTypes.h"
#include "Core/PowerPC/BigEndianState.h"
#include "Core/PowerPC/JitArm11/LoopJobs.h"

namespace Arm11Gen
{
class Arm11Emitter;
}
namespace LoopJobs
{
class Runner;
}
namespace PowerPC
{
struct PowerPCState;
}

class GameCubeReverb
{
public:
  // Always generates the same code for the same place.
  void GenerateCode(Arm11Gen::Arm11Emitter* emitter, const LoopJobs::Runner& runner);

  // At the start of a round of one of the library's loops. Makes the jobs for all rounds that can
  // be done now, and changes the registers and the guest's memory to what they will be after those,
  // except for what depends on the jobs' results: they take care of that. There are none if the
  // usual code has to go on.
  LoopJobs::Work PrepareReverb(PowerPC::PowerPCState& state, const LoopJobs::MemoryAreas& memory,
                               const LoopJobs::Cycles& cycles);
  LoopJobs::Work PrepareCrosstalk(PowerPC::PowerPCState& state, const LoopJobs::MemoryAreas& memory,
                                  const LoopJobs::Cycles& cycles);

private:
  static constexpr u32 CHANNELS = 3;
  static constexpr u32 COMBS = 3;
  static constexpr u32 ALL_PASSES = 3;  // The low-pass is between the last two.
  static constexpr u32 LINES = COMBS + ALL_PASSES;

  static constexpr u32 MAX_SAMPLES = 160;
  // The lines of a game are longer than this, and so is the way of a sample through one.
  static constexpr u32 MIN_LINE_LENGTH = 32;
  static constexpr u32 MAX_LINE_LENGTH = 0x10000;
  static constexpr u32 MIN_DELAY = 8;
  // How often one of a line's two positions can get to its end.
  static constexpr u32 MAX_ENDS = MAX_SAMPLES / MIN_LINE_LENGTH;
  static constexpr u32 MAX_JOBS = 2 * LINES * MAX_ENDS + 8;

  struct DelayLine;
  struct Effect;
  struct ReverbFrame;
  struct CrosstalkFrame;

  // What the stages multiply by.
  struct alignas(32) Factors
  {
    template <typename T>
    using BigEndian = PowerPC::BigEndian<T>;

    std::array<BigEndian<float>, COMBS> combs;
    BigEndian<float> all_pass;
    BigEndian<float> low_pass_input;
    BigEndian<float> low_pass_feedback;
    BigEndian<float> reverb;
    BigEndian<float> sample;
    // For the left channel, then for the right one.
    std::array<BigEndian<float>, 2> from_left;
    std::array<BigEndian<float>, 2> from_right;
  };

  void GenerateCombs(Arm11Gen::Arm11Emitter* emitter);
  void GenerateCombsEnd(Arm11Gen::Arm11Emitter* emitter);
  void GenerateAllPasses(Arm11Gen::Arm11Emitter* emitter);
  void GenerateLowPass(Arm11Gen::Arm11Emitter* emitter);
  void GenerateLastStage(Arm11Gen::Arm11Emitter* emitter);
  void GenerateAllPassesEnd(Arm11Gen::Arm11Emitter* emitter);
  void GenerateCrosstalk(Arm11Gen::Arm11Emitter* emitter);

  // The samples between the stages. Some stages also write in front of the first one, and the
  // low-pass goes on a little after the last one.
  alignas(32) std::array<u32, 1 + MAX_SAMPLES + 4> m_buffer;
  // What comes out of the pre-delay first.
  PowerPC::BigEndian<s32> m_delayed_sample;
  Factors m_factors;
  LoopJobs::JobList<MAX_JOBS> m_jobs;

  const u8* m_next_job = nullptr;
  const u8* m_end = nullptr;
  const u8* m_combs = nullptr;
  const u8* m_combs_end = nullptr;
  const u8* m_all_passes = nullptr;
  const u8* m_low_pass = nullptr;
  const u8* m_last_stage = nullptr;
  const u8* m_all_passes_end = nullptr;
  const u8* m_crosstalk = nullptr;
};
