// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// The best reverb of the sound library that comes with the Wii's SDK. (New Super Mario Bros. Wii
// has it.)
//
// The DSP mixes the sounds of a game, but their echoes are up to the CPU. This one sends every
// sample of three channels through ten delay lines, and can be a third of all that a game's code
// does.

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

class WiiReverb
{
public:
  // Always generates the same code for the same place.
  void GenerateCode(Arm11Gen::Arm11Emitter* emitter, const LoopJobs::Runner& runner);

  // At the start of a round of the library's loop. Makes the jobs for all rounds that can be done
  // now, and changes the registers and the guest's memory to what they will be after those, except
  // for the samples and the delay lines. There are none if the usual code has to go on.
  LoopJobs::Work Prepare(PowerPC::PowerPCState& state, const LoopJobs::MemoryAreas& memory,
                         const LoopJobs::Cycles& cycles);

private:
  static constexpr u32 CHANNELS = 3;
  static constexpr u32 TAPS = 3;  // of a line for early echoes
  static constexpr u32 COMBS = 3;
  static constexpr u32 ALL_PASSES = 2;  // before the low-pass, and there's one after it
  // Which of a channel's delay lines is for what.
  static constexpr u32 EARLY_LINE = 0;
  static constexpr u32 PRE_DELAY_LINE = 1;
  static constexpr u32 COMB_LINES = 2;
  static constexpr u32 ALL_PASS_LINES = COMB_LINES + COMBS;
  static constexpr u32 LAST_LINE = ALL_PASS_LINES + ALL_PASSES;
  static constexpr u32 LINES = LAST_LINE + 1;

  // Of the loop.
  static constexpr u32 MAX_ROUNDS = 96;
  // The lines of a game are longer than this.
  static constexpr u32 MIN_LINE_LENGTH = 32;
  static constexpr u32 MAX_LINE_LENGTH = 0x10000;
  // How often each stage and channel can have a line that ends.
  static constexpr u32 MAX_ENDS = MAX_ROUNDS / MIN_LINE_LENGTH;
  static constexpr u32 MAX_JOBS = CHANNELS * (1 + (1 + (TAPS + 1 + COMBS) * MAX_ENDS) +
                                              (1 + ALL_PASSES * MAX_ENDS) + (1 + MAX_ENDS)) +
                                  4;

  // Between the stages, for each channel: the early echoes, and the reverb. The low-pass goes on a
  // little after the last sample.
  static constexpr u32 BUFFER_SIZE = MAX_ROUNDS + 4;
  static constexpr s32 BUFFER_BYTES = BUFFER_SIZE * sizeof(u32);
  // Offsets have to be small. So one register is for both buffers of a channel, and points to
  // halfway between them.
  static constexpr s32 TO_REVERB = static_cast<s32>(CHANNELS) * BUFFER_BYTES / 2;
  static constexpr s32 TO_EARLY = -TO_REVERB;

  struct Effect;
  struct Frame;

  struct Line
  {
    u32 address;
    u32 length;  // in samples; 0: isn't used
    bool operator==(const Line&) const = default;
  };
  using Lines = std::array<std::array<Line, LINES>, CHANNELS>;

  // What the stages multiply by.
  struct alignas(32) Factors
  {
    template <typename T>
    using BigEndian = PowerPC::BigEndian<T>;

    std::array<BigEndian<float>, TAPS> early;
    std::array<BigEndian<float>, COMBS> combs;
    BigEndian<float> zero;
    BigEndian<float> all_pass;
    BigEndian<float> low_pass_input;
    BigEndian<float> low_pass_feedback;
    BigEndian<float> reverb;
    BigEndian<float> crosstalk;
  };

  void GenerateSum(Arm11Gen::Arm11Emitter* emitter);
  void GenerateFirstStages(Arm11Gen::Arm11Emitter* emitter, bool has_pre_delay);
  void GenerateAllPasses(Arm11Gen::Arm11Emitter* emitter);
  void GenerateLowPass(Arm11Gen::Arm11Emitter* emitter);
  void GenerateLastAllPass(Arm11Gen::Arm11Emitter* emitter);
  void GenerateMix(Arm11Gen::Arm11Emitter* emitter);

  bool AreLinesValid(const Lines& lines, const LoopJobs::MemoryAreas& memory, u32 effect_address);
  bool CheckLines(const LoopJobs::MemoryAreas& memory);
  bool IsInLines(u32 address, u32 size) const;

  // Host addresses.
  u32 GetEarlyBuffer(u32 channel) const;
  u32 GetReverbBuffer(u32 channel, u32 sample = 0) const;
  u32 GetBuffers(u32 channel, u32 sample) const;

  alignas(32) std::array<u32, 2 * CHANNELS * BUFFER_SIZE> m_buffers;
  Factors m_factors;
  LoopJobs::JobList<MAX_JOBS> m_jobs;

  // The lines that were checked last, and what came of it.
  Lines m_lines{};
  LoopJobs::MemoryAreas m_memory{};
  u32 m_effect_address = 0;
  bool m_are_lines_valid = false;
  std::array<std::array<u32, LINES>, CHANNELS> m_host_lines;
  // All of them are between these addresses.
  u32 m_lines_begin = 0;
  u32 m_lines_end = 0;

  const u8* m_next_job = nullptr;
  const u8* m_end = nullptr;
  const u8* m_sum = nullptr;
  std::array<const u8*, 2> m_first_stages{};  // without and with a pre-delay
  const u8* m_all_passes = nullptr;
  const u8* m_low_pass = nullptr;
  const u8* m_last_all_pass = nullptr;
  const u8* m_mix = nullptr;
};
