// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/PowerPC/JitArm11/GameCubeReverb.h"

#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <initializer_list>
#include <span>

#include "Common/CommonTypes.h"
#include "Common/FPURoundMode.h"
#include "Core/PowerPC/BigEndianState.h"
#include "Core/PowerPC/ConditionRegister.h"
#include "Core/PowerPC/JitArm11/LoopJobs.h"
#include "Core/PowerPC/JitArm11/LoopStages.h"
#include "Core/PowerPC/PowerPC.h"

using namespace LoopJobs;

namespace
{
template <typename T>
using BigEndian = PowerPC::BigEndian<T>;

// The bits of a floating point register that has a single.
u32 GetSingle(const PowerPC::PowerPCState& state, u32 fpr)
{
  return state.ps.slots[fpr].ps0_single;
}

void SetSingle(PowerPC::PowerPCState& state, u32 fpr, float value)
{
  state.ps.slots[fpr].ps0_single = std::bit_cast<u32>(value);
  state.ps.slots[fpr].ps1 = std::bit_cast<u32>(value);
}

bool IsSame(float value, u32 bits)
{
  return std::bit_cast<u32>(value) == bits;
}

float GetSample(u32 host_address, u32 index)
{
  return static_cast<float>(
      reinterpret_cast<const BigEndian<s32>*>(uintptr_t{host_address})[index]);
}
}  // namespace

// Offsets and lengths are in bytes.
struct GameCubeReverb::DelayLine
{
  BigEndian<u32> write_offset;
  BigEndian<u32> read_offset;
  BigEndian<u32> length;
  BigEndian<u32> address;
  BigEndian<float> last;  // The last one that came out of it: goes into the next round.
};

struct GameCubeReverb::Effect
{
  std::array<std::array<DelayLine, ALL_PASSES>, CHANNELS> all_passes;
  std::array<std::array<DelayLine, COMBS>, CHANNELS> combs;
  BigEndian<float> all_pass_factor;
  std::array<std::array<BigEndian<float>, COMBS>, CHANNELS> comb_factors;
  std::array<BigEndian<float>, CHANNELS> low_pass;
  BigEndian<float> level;
  BigEndian<float> damping;
  BigEndian<u32> pre_delay_length;  // in samples; 0: none
  BigEndian<float> crosstalk;
  std::array<BigEndian<u32>, CHANNELS> pre_delay_lines;
  std::array<BigEndian<u32>, CHANNELS> pre_delay_positions;  // addresses

  static void CheckOffsets()
  {
    static_assert(offsetof(Effect, combs) == 180);
    static_assert(offsetof(Effect, low_pass) == 400);
    static_assert(offsetof(Effect, pre_delay_positions) == 440);
  }
};

// What the functions have on the stack.
struct GameCubeReverb::ReverbFrame
{
  std::array<u32, 20> unknown_1;
  BigEndian<u32> channel;
  BigEndian<u32> effect;
  std::array<u32, 26> unknown_2;

  static void CheckOffsets()
  {
    static_assert(offsetof(ReverbFrame, channel) == 80);
    static_assert(sizeof(ReverbFrame) == 192);
  }
};

struct GameCubeReverb::CrosstalkFrame
{
  std::array<u32, 12> unknown;
};

Work GameCubeReverb::PrepareReverb(PowerPC::PowerPCState& state, const MemoryAreas& memory,
                                   const Cycles& cycles)
{
  // The usual code always gets the last round. After that, all registers and the stack have what
  // they should have, as no round uses what the one before has left in those that aren't changed
  // here.
  const u32 rounds_left = CTR(state);
  if (rounds_left < 2 || rounds_left > MAX_SAMPLES)
    return {};

  // These change. The code that comes next relies on their formats, so they have to be singles
  // already. (Some stages also have values with the other sign. With all other rounding modes, that
  // could make a difference.)
  constexpr u32 SAMPLE_FPR = 12;
  constexpr u32 FIRST_COMB_FPR = 16;
  constexpr u32 FIRST_ALL_PASS_FPR = 19;
  constexpr u32 LOW_PASS_FPR = 25;
  constexpr u32 CHANGED_FPRS =
      (1U << SAMPLE_FPR) | (((1U << LINES) - 1) << FIRST_COMB_FPR) | (1U << LOW_PASS_FPR);
  if ((state.ps.doubles & CHANGED_FPRS) != 0 || state.fpscr.RN != Common::FPU::ROUND_NEAR)
    return {};

  // (With the samples, and two parts of the pre-delay.)
  SeparateParts<2 + LINES + 3> parts(memory);
  const auto* const frame = parts.Add<ReverbFrame>(state.gpr[1]);
  if (!frame)
    return {};
  const u32 channel = frame->channel;
  auto* const effect = parts.Add<Effect>(frame->effect);
  if (!effect || channel >= CHANNELS ||
      state.gpr[27] != frame->effect + channel * sizeof(effect->all_passes[0]) ||
      state.gpr[28] != frame->effect + channel * sizeof(u32))
  {
    return {};
  }

  // The library has a mistake in its pre-delay: instead of the new position, something in the line
  // changes. So the position is always the same, and what comes out is the sample before.
  const bool has_pre_delay = (state.cr.GetField(7) & PowerPC::CR_EQ) == 0;
  BigEndian<u32>* delayed = nullptr;
  u32 round_cycles = cycles.round;
  if (has_pre_delay)
  {
    const u32 line = effect->pre_delay_lines[channel];
    const u32 position = effect->pre_delay_positions[channel];
    delayed = parts.Add<BigEndian<u32>>(position);
    if (!delayed || !parts.Add<u32>(line + offsetof(Effect, pre_delay_positions)))
      return {};
    // The first stage has integers.
    const float value = std::bit_cast<float>(static_cast<u32>(*delayed));
    if (!(std::abs(value) < 0x1p31f))
      return {};
    const s32 sample = static_cast<s32>(value);
    if (!IsSame(static_cast<float>(sample), *delayed))
      return {};
    m_delayed_sample = sample;
    const bool is_at_end = position + SAMPLE_SIZE == line + state.gpr[22];
    round_cycles += cycles.pre_delay + is_at_end;
  }
  const u32 rounds = GetRoundsInSlice(state, rounds_left - 1, round_cycles);

  // The game's samples. (The next one is always in a register already.)
  const u32 samples = parts.Add(state.gpr[3], (rounds + 1) * SAMPLE_SIZE);
  if (samples == 0 || !IsSame(GetSample(samples, 0), GetSingle(state, SAMPLE_FPR)))
    return {};

  // Delay lines, and the registers with their offsets.
  struct Line
  {
    u32 address;
    u32 size;
    u32 write_guest;
    u32 read_guest;
  };
  const auto& all_passes = effect->all_passes[channel];
  const std::array<Line, LINES> lines{{
      {state.gpr[4], state.gpr[25], 21, 20},
      {state.gpr[5], state.gpr[24], 19, 18},
      {state.gpr[6], state.gpr[23], 17, 16},
      {all_passes[0].address, state.gpr[15], 12, 11},
      {all_passes[1].address, state.gpr[14], 10, 9},
      {all_passes[2].address, all_passes[2].length, 8, 7},
  }};
  // For each line, the first one is where samples come out, beginning with the one that's in a
  // register. The other one is where samples go in.
  Positions<2 * LINES> positions;
  std::array<u32, LINES> host_lines;
  // How often an offset gets to the end of its line. The one that samples are read from is a round
  // ahead of the position here.
  u32 ends = 0;
  for (u32 i = 0; i < LINES; ++i)
  {
    const Line& line = lines[i];
    const u32 length = line.size / SAMPLE_SIZE;
    const u32 write_offset = state.gpr[line.write_guest];
    const u32 read_offset = state.gpr[line.read_guest];
    if ((line.size | write_offset | read_offset) % SAMPLE_SIZE != 0 || length < MIN_LINE_LENGTH ||
        length > MAX_LINE_LENGTH || write_offset >= line.size || read_offset >= line.size)
    {
      return {};
    }
    const u32 delay = write_offset - read_offset + (write_offset < read_offset ? line.size : 0);
    host_lines[i] = parts.Add(line.address, line.size);
    if (host_lines[i] == 0 || delay < MIN_DELAY * SAMPLE_SIZE)
      return {};
    const u32 last_offset = (read_offset == 0 ? line.size : read_offset) - SAMPLE_SIZE;
    const u32 last =
        *reinterpret_cast<const BigEndian<u32>*>(uintptr_t{host_lines[i] + last_offset});
    if (last != GetSingle(state, FIRST_COMB_FPR + i))
      return {};
    positions[2 * i] = {last_offset / SAMPLE_SIZE, length};
    positions[2 * i + 1] = {write_offset / SAMPLE_SIZE, length};
    ends -= read_offset == 0;
  }

  const auto get_fpr = [&state](u32 index) {
    return static_cast<float>(state.ps[index].PS0AsDouble());
  };
  for (u32 i = 0; i < COMBS; ++i)
    m_factors.combs[i] = get_fpr(22 + i);
  m_factors.all_pass = get_fpr(2);
  m_factors.low_pass_input = get_fpr(6);
  m_factors.low_pass_feedback = get_fpr(15);
  m_factors.reverb = get_fpr(3);
  m_factors.sample = get_fpr(4);

  m_jobs.Clear();
  const auto add_job = [this](const u8* code, u32 count, std::initializer_list<u32> registers) {
    m_jobs.Add(code, count, &m_factors, registers);
  };
  const auto get_place = [&](u32 position) {
    return host_lines[position / 2] + positions[position].value * SAMPLE_SIZE;
  };
  const u32 buffer = ToU32(&m_buffer[1]);
  constexpr u32 COMB_POSITIONS = 2 * COMBS;
  constexpr u32 LAST_POSITIONS = 2 * (LINES - 1);
  ends +=
      ForEachPart(std::span(positions).first<COMB_POSITIONS>(), rounds, [&](u32 sample, u32 count) {
        const auto add_combs = [&](u32 input, u32 first, u32 samples_count) {
          const u32 offset = first * SAMPLE_SIZE;
          // (What a round adds up is what the next one uses.)
          add_job(m_combs, samples_count,
                  {input, get_place(0) + offset, get_place(2) + offset, get_place(4) + offset,
                   get_place(1) + offset, get_place(3) + offset, get_place(5) + offset,
                   buffer + (sample + first - 1) * SAMPLE_SIZE});
        };
        if (!has_pre_delay)
        {
          add_combs(samples + sample * SAMPLE_SIZE, 0, count);
          return;
        }
        const u32 first = sample == 0 ? 1 : 0;
        if (first != 0)
          add_combs(ToU32(&m_delayed_sample), 0, 1);
        if (count != first)
          add_combs(samples + (sample + first - 1) * SAMPLE_SIZE, first, count - first);
      });
  add_job(m_combs_end, 0,
          {get_place(0), get_place(2), get_place(4), buffer + (rounds - 1) * SAMPLE_SIZE,
           ToU32(&state.ps.slots[FIRST_COMB_FPR])});
  ends +=
      ForEachPart(std::span(positions).subspan<COMB_POSITIONS, LAST_POSITIONS - COMB_POSITIONS>(),
                  rounds, [&](u32 sample, u32 count) {
                    add_job(m_all_passes, count,
                            {buffer + sample * SAMPLE_SIZE, get_place(6), get_place(7),
                             get_place(8), get_place(9)});
                  });
  add_job(m_low_pass, (rounds + LowPass::SAMPLES - 1) / LowPass::SAMPLES,
          {buffer, ToU32(&state.ps.slots[LOW_PASS_FPR].ps0_single),
           buffer + (rounds - 1) * SAMPLE_SIZE});
  ends += ForEachPart(std::span(positions).last<2>(), rounds, [&](u32 sample, u32 count) {
    add_job(m_last_stage, count,
            {buffer + sample * SAMPLE_SIZE, get_place(10), get_place(11),
             samples + sample * SAMPLE_SIZE});
  });
  add_job(m_all_passes_end, 0,
          {get_place(6), get_place(8), get_place(10), ToU32(&state.ps.slots[FIRST_ALL_PASS_FPR])});
  add_job(m_end, 0, {});

  // What else has changed after these rounds.
  if (has_pre_delay)
    *delayed = std::bit_cast<u32>(GetSample(samples, rounds - 1));
  SetSingle(state, SAMPLE_FPR, GetSample(samples, rounds));
  for (u32 i = 0; i < LINES; ++i)
  {
    const u32 last_offset = positions[2 * i].value * SAMPLE_SIZE;
    const bool is_last = last_offset + SAMPLE_SIZE == lines[i].size;
    ends += is_last;
    state.gpr[lines[i].read_guest] = is_last ? 0 : last_offset + SAMPLE_SIZE;
    state.gpr[lines[i].write_guest] = positions[2 * i + 1].value * SAMPLE_SIZE;
  }
  state.gpr[3] += rounds * SAMPLE_SIZE;
  CTR(state) = rounds_left - rounds;
  // Beginning a line again takes the console another instruction.
  state.downcount -= static_cast<int>(rounds * round_cycles + ends);
  return {.jobs = m_jobs.GetFirst(), .rounds = rounds};
}

Work GameCubeReverb::PrepareCrosstalk(PowerPC::PowerPCState& state, const MemoryAreas& memory,
                                      const Cycles& cycles)
{
  // (The usual code gets the last round here, too.) Each round is for two samples of each channel,
  // which are in registers already.
  constexpr u32 ROUND_SAMPLES = 2;
  constexpr u32 FIRST_FPR = 5;
  constexpr u32 CHANGED_FPRS = 0xFU << FIRST_FPR;
  const u32 rounds_left = CTR(state);
  if (rounds_left < 2 || rounds_left > MAX_SAMPLES / ROUND_SAMPLES ||
      (state.ps.doubles & CHANGED_FPRS) != 0)
  {
    return {};
  }
  const u32 rounds = GetRoundsInSlice(state, rounds_left - 1, cycles.round);
  const u32 count = rounds * ROUND_SAMPLES;
  const u32 size = (count + ROUND_SAMPLES) * SAMPLE_SIZE;
  SeparateParts<3> parts(memory);
  const bool has_frame = parts.Add<CrosstalkFrame>(state.gpr[1]) != nullptr;
  const u32 left = parts.Add(state.gpr[3], size);
  const u32 right = parts.Add(state.gpr[4], size);
  if (!has_frame || left == 0 || right == 0)
    return {};
  const std::array<u32, 2> channels{left, right};
  for (u32 i = 0; i < 2 * ROUND_SAMPLES; ++i)
  {
    if (!IsSame(GetSample(channels[i % 2], i / 2), GetSingle(state, FIRST_FPR + i)))
      return {};
  }

  constexpr std::array<u32, 2> FACTORS_FPR{3, 4};
  for (u32 i = 0; i < 2; ++i)
  {
    m_factors.from_left[i] = static_cast<float>(state.ps[FACTORS_FPR[i]].PS0AsDouble());
    m_factors.from_right[i] = static_cast<float>(state.ps[FACTORS_FPR[i]].PS1AsDouble());
  }
  m_jobs.Clear();
  m_jobs.Add(m_crosstalk, count, &m_factors, {left, right});
  m_jobs.Add(m_end, 0, &m_factors, {});

  for (u32 i = 0; i < 2 * ROUND_SAMPLES; ++i)
    SetSingle(state, FIRST_FPR + i, GetSample(channels[i % 2], count + i / 2));
  state.gpr[3] += count * SAMPLE_SIZE;
  state.gpr[4] += count * SAMPLE_SIZE;
  CTR(state) = rounds_left - rounds;
  state.downcount -= static_cast<int>(rounds * cycles.round);
  return {.jobs = m_jobs.GetFirst(), .rounds = rounds};
}
