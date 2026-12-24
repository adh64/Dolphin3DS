// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/PowerPC/JitArm11/WiiReverb.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <initializer_list>
#include <span>

#include "Common/CommonTypes.h"
#include "Common/SmallVector.h"
#include "Core/PowerPC/BigEndianState.h"
#include "Core/PowerPC/JitArm11/LoopJobs.h"
#include "Core/PowerPC/JitArm11/LoopStages.h"
#include "Core/PowerPC/PowerPC.h"

using namespace LoopJobs;

namespace
{
template <typename T>
using BigEndian = PowerPC::BigEndian<T>;
}  // namespace

// Positions and lengths are in samples.
struct WiiReverb::Effect
{
  std::array<BigEndian<u32>, CHANNELS> early_lines;
  std::array<BigEndian<u32>, TAPS> early_positions;  // the last one is where new samples go
  BigEndian<u32> early_length;
  u32 unknown_1;
  std::array<BigEndian<float>, TAPS> early_factors;
  std::array<BigEndian<u32>, CHANNELS> pre_delay_lines;
  BigEndian<u32> pre_delay_position;
  BigEndian<u32> pre_delay_length;  // 0: none
  u32 unknown_2;
  std::array<std::array<BigEndian<u32>, COMBS>, CHANNELS> comb_lines;
  std::array<BigEndian<u32>, COMBS> comb_positions;
  std::array<BigEndian<u32>, COMBS> comb_lengths;
  std::array<u32, 3> unknown_3;
  std::array<BigEndian<float>, COMBS> comb_factors;
  std::array<std::array<BigEndian<u32>, ALL_PASSES>, CHANNELS> all_pass_lines;
  std::array<BigEndian<u32>, ALL_PASSES> all_pass_positions;
  std::array<BigEndian<u32>, ALL_PASSES> all_pass_lengths;
  std::array<u32, 2> unknown_4;
  std::array<BigEndian<u32>, CHANNELS> last_lines;
  std::array<BigEndian<u32>, CHANNELS> last_positions;
  std::array<BigEndian<u32>, CHANNELS> last_lengths;
  std::array<u32, 4> unknown_5;
  std::array<BigEndian<float>, CHANNELS> low_pass;
  std::array<u32, 12> unknown_6;
  BigEndian<u32> inputs;   // three more buffers whose samples come in, or 0
  BigEndian<u32> outputs;  // three more buffers for the results, or 0
  BigEndian<float> volume;
  BigEndian<float> outputs_volume;

  static void CheckOffsets()
  {
    static_assert(offsetof(Effect, pre_delay_lines) == 44);
    static_assert(offsetof(Effect, comb_factors) == 140);
    static_assert(offsetof(Effect, last_lines) == 200);
    static_assert(offsetof(Effect, low_pass) == 252);
    static_assert(offsetof(Effect, outputs_volume) == 324);
  }
};

// What the function has on the stack.
struct WiiReverb::Frame
{
  std::array<u32, 2> unknown_1;
  std::array<BigEndian<u32>, CHANNELS> inputs;
  std::array<u32, 6> results;
  std::array<BigEndian<u32>, CHANNELS> samples;
  std::array<u32, 14> unknown_2;

  static void CheckOffsets()
  {
    static_assert(offsetof(Frame, samples) == 44);
    static_assert(sizeof(Frame) == 112);
  }
};

// --- The delay lines ---

// Whether they are in memory, and don't overlap with each other or the effect's data. A game sets
// them up once, so there's mostly nothing to do.
bool WiiReverb::AreLinesValid(const Lines& lines, const MemoryAreas& memory, u32 effect_address)
{
  if (lines != m_lines || memory != m_memory || effect_address != m_effect_address)
  {
    m_lines = lines;
    m_memory = memory;
    m_effect_address = effect_address;
    m_are_lines_valid = CheckLines(memory);
  }
  return m_are_lines_valid;
}

bool WiiReverb::CheckLines(const MemoryAreas& memory)
{
  m_lines_begin = ~0U;
  m_lines_end = 0;
  Common::SmallVector<Line, CHANNELS * LINES> checked;
  for (u32 channel = 0; channel < CHANNELS; ++channel)
  {
    for (u32 i = 0; i < LINES; ++i)
    {
      const Line line = m_lines[channel][i];
      if (line.length == 0)
        continue;
      if (line.length < MIN_LINE_LENGTH || line.length > MAX_LINE_LENGTH)
        return false;
      const u32 size = line.length * SAMPLE_SIZE;
      m_host_lines[channel][i] = GetHostAddress(memory, line.address, size);
      if (m_host_lines[channel][i] == 0 ||
          Overlap(line.address, size, m_effect_address, sizeof(Effect)) ||
          std::ranges::any_of(checked, [&](const Line& other) {
            return Overlap(line.address, size, other.address, other.length * SAMPLE_SIZE);
          }))
      {
        return false;
      }
      checked.push_back(line);
      m_lines_begin = std::min(m_lines_begin, line.address);
      m_lines_end = std::max(m_lines_end, line.address + size);
    }
  }
  return true;
}

// Whether a part of this is in one of the lines.
bool WiiReverb::IsInLines(u32 address, u32 size) const
{
  if (!Overlap(address, size, m_lines_begin, m_lines_end - m_lines_begin))
    return false;
  return std::ranges::any_of(m_lines, [&](const auto& lines) {
    return std::ranges::any_of(lines, [&](const Line& line) {
      return line.length != 0 && Overlap(address, size, line.address, line.length * SAMPLE_SIZE);
    });
  });
}

// --- Jobs ---

u32 WiiReverb::GetEarlyBuffer(u32 channel) const
{
  return ToU32(m_buffers.data()) + channel * BUFFER_BYTES;
}

u32 WiiReverb::GetReverbBuffer(u32 channel, u32 sample) const
{
  return GetEarlyBuffer(CHANNELS + channel) + sample * SAMPLE_SIZE;
}

u32 WiiReverb::GetBuffers(u32 channel, u32 sample) const
{
  return GetReverbBuffer(channel, sample) - TO_REVERB;
}

Work WiiReverb::Prepare(PowerPC::PowerPCState& state, const MemoryAreas& memory,
                        const Cycles& cycles)
{
  // The usual code always gets the last round. After that, all registers and the stack have what
  // they should have, as no round uses what the one before has left in those that aren't changed
  // here.
  const u32 rounds_done = state.gpr[31];
  if (rounds_done >= MAX_ROUNDS - 1)
    return {};
  const u32 effect_address = state.gpr[4];
  const u32 frame_address = state.gpr[1];
  auto* const effect = GetPointer<Effect>(memory, effect_address);
  auto* const frame = GetPointer<Frame>(memory, frame_address);
  if (!effect || !frame || Overlap(effect_address, sizeof(Effect), frame_address, sizeof(Frame)))
  {
    return {};
  }

  const bool has_pre_delay = effect->pre_delay_length != 0;
  const bool has_inputs = effect->inputs != 0;
  const bool has_outputs = effect->outputs != 0;
  const u32 round_cycles = cycles.round + (has_pre_delay ? cycles.pre_delay : 0) +
                           (has_inputs ? cycles.inputs : 0) + (has_outputs ? cycles.outputs : 0);
  const u32 rounds = GetRoundsInSlice(state, MAX_ROUNDS - 1 - rounds_done, round_cycles);

  // Delay lines.
  Lines lines;
  for (u32 channel = 0; channel < CHANNELS; ++channel)
  {
    auto& own_lines = lines[channel];
    own_lines[EARLY_LINE] = {effect->early_lines[channel], effect->early_length};
    own_lines[PRE_DELAY_LINE] = {effect->pre_delay_lines[channel], effect->pre_delay_length};
    for (u32 i = 0; i < COMBS; ++i)
      own_lines[COMB_LINES + i] = {effect->comb_lines[channel][i], effect->comb_lengths[i]};
    for (u32 i = 0; i < ALL_PASSES; ++i)
    {
      own_lines[ALL_PASS_LINES + i] = {effect->all_pass_lines[channel][i],
                                       effect->all_pass_lengths[i]};
    }
    own_lines[LAST_LINE] = {effect->last_lines[channel], effect->last_lengths[channel]};
  }
  if (!AreLinesValid(lines, memory, effect_address) || IsInLines(frame_address, sizeof(Frame)))
    return {};

  // Where the stages are in them.
  constexpr u32 PRE_DELAY = TAPS;
  constexpr u32 FIRST_COMB = TAPS + 1;
  Positions<TAPS + 1 + COMBS> first_positions;
  for (u32 i = 0; i < TAPS; ++i)
    first_positions[i] = {effect->early_positions[i], effect->early_length};
  if (has_pre_delay)
    first_positions[PRE_DELAY] = {effect->pre_delay_position, effect->pre_delay_length};
  for (u32 i = 0; i < COMBS; ++i)
    first_positions[FIRST_COMB + i] = {effect->comb_positions[i], effect->comb_lengths[i]};
  Positions<ALL_PASSES> all_pass_positions;
  for (u32 i = 0; i < ALL_PASSES; ++i)
    all_pass_positions[i] = {effect->all_pass_positions[i], effect->all_pass_lengths[i]};
  Positions<CHANNELS> last_positions;
  for (u32 i = 0; i < CHANNELS; ++i)
    last_positions[i] = {effect->last_positions[i], effect->last_lengths[i]};
  if (!AreValid(first_positions) || !AreValid(all_pass_positions) || !AreValid(last_positions))
    return {};
  // The early echoes of four samples are read before the first of these samples goes to the line.
  for (u32 i = 0; i < TAPS - 1; ++i)
  {
    const auto [position, length] = first_positions[i];
    const u32 delay = (first_positions[TAPS - 1].value + length - position) % length;
    if (delay != 0 && delay < 4)
      return {};
  }

  // The game's samples. All that come in are read before the first result is there.
  const u32 size = rounds * SAMPLE_SIZE;
  struct Buffer
  {
    u32 address;
    u32 host_address;
  };
  Common::SmallVector<Buffer, 3 * CHANNELS> buffers;
  const auto add_buffer = [&](u32 address) {
    const u32 host_address = GetHostAddress(memory, address, size);
    if (host_address == 0 || IsInLines(address, size) ||
        Overlap(address, size, effect_address, sizeof(Effect)) ||
        Overlap(address, size, frame_address, sizeof(Frame)) ||
        std::ranges::any_of(buffers, [&](const Buffer& other) {
          return other.address != address && Overlap(other.address, size, address, size);
        }))
    {
      return false;
    }
    buffers.push_back({address, host_address});
    return true;
  };
  constexpr std::array<u32, CHANNELS> OUTPUT_GUESTS{3, 5, 6};
  if (!std::ranges::all_of(frame->samples, add_buffer) ||
      (has_inputs && !std::ranges::all_of(frame->inputs, add_buffer)) ||
      (has_outputs && !std::ranges::all_of(
                          OUTPUT_GUESTS, [&](u32 guest) { return add_buffer(state.gpr[guest]); })))
  {
    return {};
  }
  const std::span<const Buffer> samples = std::span(buffers).first(CHANNELS);
  const std::span<const Buffer> inputs = std::span(buffers).subspan(CHANNELS);
  const std::span<const Buffer> outputs = std::span(buffers).last(CHANNELS);

  const auto get_fpr = [&state](u32 index) {
    return static_cast<float>(state.ps[index].PS0AsDouble());
  };
  m_factors.early = effect->early_factors;
  m_factors.combs = effect->comb_factors;
  m_factors.zero = 0.0f;
  m_factors.all_pass = get_fpr(3);
  m_factors.low_pass_input = get_fpr(4);
  m_factors.low_pass_feedback = get_fpr(1);
  m_factors.reverb = get_fpr(5);
  m_factors.crosstalk = get_fpr(6);

  m_jobs.Clear();
  const auto add_job = [this](const u8* code, u32 count, std::initializer_list<u32> registers) {
    m_jobs.Add(code, count, &m_factors, registers);
  };
  // (The sums can be where the early echoes go. Those come after all that still needs them.)
  if (has_inputs)
  {
    for (u32 channel = 0; channel < CHANNELS; ++channel)
    {
      add_job(
          m_sum, rounds,
          {samples[channel].host_address, inputs[channel].host_address, GetEarlyBuffer(channel)});
    }
  }
  u32 ends = ForEachPart(first_positions, rounds, [&](u32 sample, u32 count) {
    for (u32 channel = 0; channel < CHANNELS; ++channel)
    {
      const auto& own_lines = m_host_lines[channel];
      const auto get_place = [&](u32 line, u32 position) {
        return own_lines[line] + first_positions[position].value * SAMPLE_SIZE;
      };
      const u32 input = has_inputs ? GetEarlyBuffer(channel) : samples[channel].host_address;
      add_job(m_first_stages[has_pre_delay], count,
              {input + sample * SAMPLE_SIZE, get_place(EARLY_LINE, 0), get_place(EARLY_LINE, 1),
               get_place(EARLY_LINE, 2), has_pre_delay ? get_place(PRE_DELAY_LINE, PRE_DELAY) : 0,
               get_place(COMB_LINES, FIRST_COMB), get_place(COMB_LINES + 1, FIRST_COMB + 1),
               get_place(COMB_LINES + 2, FIRST_COMB + 2), GetBuffers(channel, sample)});
    }
  });
  ends += ForEachPart(all_pass_positions, rounds, [&](u32 sample, u32 count) {
    for (u32 channel = 0; channel < CHANNELS; ++channel)
    {
      const u32* const own_lines = &m_host_lines[channel][ALL_PASS_LINES];
      add_job(m_all_passes, count,
              {GetReverbBuffer(channel, sample),
               own_lines[0] + all_pass_positions[0].value * SAMPLE_SIZE,
               own_lines[1] + all_pass_positions[1].value * SAMPLE_SIZE});
    }
  });
  add_job(m_low_pass, (rounds + LowPass::SAMPLES - 1) / LowPass::SAMPLES,
          {GetReverbBuffer(1), ToU32(effect->low_pass.data()), GetReverbBuffer(1, rounds - 1)});
  for (u32 channel = 0; channel < CHANNELS; ++channel)
  {
    Position& position = last_positions[channel];
    ends += ForEachPart({&position, 1}, rounds, [&](u32 sample, u32 count) {
      add_job(m_last_all_pass, count,
              {GetBuffers(channel, sample),
               m_host_lines[channel][LAST_LINE] + position.value * SAMPLE_SIZE});
    });
  }
  const auto add_mix = [&](std::span<const Buffer> results, float volume) {
    add_job(m_mix, rounds,
            {GetReverbBuffer(1), results[0].host_address, results[1].host_address,
             results[2].host_address, std::bit_cast<u32>(volume)});
  };
  add_mix(samples, effect->volume);
  if (has_outputs)
    add_mix(outputs, effect->outputs_volume);
  add_job(m_end, 0, {});

  // What else has changed after these rounds.
  for (u32 i = 0; i < TAPS; ++i)
    effect->early_positions[i] = first_positions[i].value;
  if (has_pre_delay)
    effect->pre_delay_position = first_positions[PRE_DELAY].value;
  for (u32 i = 0; i < COMBS; ++i)
    effect->comb_positions[i] = first_positions[FIRST_COMB + i].value;
  for (u32 i = 0; i < ALL_PASSES; ++i)
    effect->all_pass_positions[i] = all_pass_positions[i].value;
  for (u32 i = 0; i < CHANNELS; ++i)
  {
    effect->last_positions[i] = last_positions[i].value;
    frame->samples[i] += size;
    if (has_inputs)
      frame->inputs[i] += size;
    if (has_outputs)
      state.gpr[OUTPUT_GUESTS[i]] += size;
  }
  state.gpr[31] = rounds_done + rounds;
  // Beginning a line again takes the console another instruction.
  state.downcount -= static_cast<int>(rounds * round_cycles + ends);
  return {.jobs = m_jobs.GetFirst(), .rounds = rounds};
}
