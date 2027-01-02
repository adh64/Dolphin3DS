// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "AudioCommon/TimeStretcher.h"

#include <algorithm>
#include <cmath>

void TimeStretcher::SetSampleRate(u32 sample_rate)
{
  if (sample_rate == m_sample_rate)
    return;
  m_sample_rate = sample_rate;
  // Jumps of up to a period of the lowest notes, so that there's always a place that fits.
  const auto from_milliseconds = [sample_rate](u32 time) { return sample_rate * time / 1000; };
  m_overlap = std::clamp(from_milliseconds(10), 8u, SIZE / 8);
  m_min_distance = std::clamp(from_milliseconds(6), 8u, SIZE / 8);
  m_max_distance = std::clamp(from_milliseconds(28), 16u, SIZE / 4);
  m_step = std::max(sample_rate / 8000, 1u);
}

// Looks for a place that sounds like what comes next, at one of these distances behind or ahead.
TimeStretcher::Place TimeStretcher::FindSimilar(u32 first_distance, u32 last_distance, bool forward)
{
  const auto mono = [this](u32 position) {
    const Pair& pair = At(position);
    return static_cast<float>(pair.left + pair.right);
  };
  const auto get_position = [this, forward](u32 distance) {
    return forward ? m_position + distance : m_position - distance;
  };

  // Every few samples only, as averages.
  constexpr u32 MAX_POINTS = 512;
  const auto get_point = [this, &mono](u32 position) {
    float sum = 0;
    for (u32 i = 0; i < m_step; ++i)
      sum += mono(position + i);
    return sum;
  };
  const u32 length = std::min(m_overlap / m_step, MAX_POINTS / 2);
  const u32 num_places = std::min((last_distance - first_distance) / m_step + 1, MAX_POINTS);
  std::array<float, MAX_POINTS / 2> wanted;
  std::array<float, MAX_POINTS + MAX_POINTS / 2> points;
  for (u32 i = 0; i < length; ++i)
    wanted[i] = get_point(m_position + i * m_step);
  // The points go forward in time, and so do the places.
  const u32 start = forward ? get_position(first_distance) :
                              get_position(first_distance + (num_places - 1) * m_step);
  for (u32 i = 0; i < num_places + length; ++i)
    points[i] = get_point(start + i * m_step);

  // It has to be as loud, too. Otherwise, the end of a beat would go well with its start.
  const auto get_similarity = [](float product, float energy_1, float energy_2) {
    return 2.0f * product / (energy_1 + energy_2 + 1.0f);
  };
  float energy = 0, wanted_energy = 0;
  for (u32 i = 0; i < length; ++i)
  {
    energy += points[i] * points[i];
    wanted_energy += wanted[i] * wanted[i];
  }
  const bool is_silence = energy == 0 && wanted_energy == 0;
  // What lies between a place and now gets played again. The loudest part of it:
  std::array<float, MAX_POINTS + 1> loudest_after;
  if (!forward)
  {
    float later_energy = 0;
    for (u32 i = 0; i < length; ++i)
      later_energy += points[num_places + i] * points[num_places + i];
    loudest_after[num_places] = later_energy;
    for (u32 place = num_places; place-- != 0;)
    {
      later_energy +=
          points[place] * points[place] - points[place + length] * points[place + length];
      loudest_after[place] = std::max(loudest_after[place + 1], later_energy);
    }
  }
  constexpr float BEAT = 2.5f;  // That much louder than before and after it.
  float best_score = -4.0f, similarity = 0;
  u32 best_place = forward ? num_places - 1 : 0;
  for (u32 place = 0; place < num_places; ++place)
  {
    float product = 0;
    for (u32 i = 0; i < length; ++i)
      product += wanted[i] * points[place + i];
    // Long jumps are needed less often.
    const u32 from_first = forward ? place : num_places - 1 - place;
    const float bonus = 0.05f * static_cast<float>(from_first) / num_places;
    float here = get_similarity(product, wanted_energy, energy);
    if (!forward && loudest_after[place] > BEAT * std::max(energy, wanted_energy) + 1.0f)
      here -= 2.0f;
    if (here + bonus > best_score)
    {
      best_score = here + bonus;
      similarity = here;
      best_place = place;
    }
    energy += points[place + length] * points[place + length] - points[place] * points[place];
    energy = std::max(energy, 0.0f);
  }
  const u32 rough = first_distance + (forward ? best_place : num_places - 1 - best_place) * m_step;
  if (is_silence)
    return {rough, 1.0f};
  if (m_step == 1)
    return {rough, similarity};

  // Now exactly.
  const u32 first = std::max(rough - std::min(rough, m_step - 1), first_distance);
  const u32 last = std::min(rough + m_step - 1, last_distance);
  u32 best = rough;
  best_score = -2.0f;
  for (u32 distance = first; distance <= last; ++distance)
  {
    const u32 position = get_position(distance);
    float product = 0, place_energy = 0, exact_energy = 0;
    for (u32 i = 0; i < m_overlap; i += 2)
    {
      const float sample = mono(position + i);
      const float next = mono(m_position + i);
      product += next * sample;
      place_energy += sample * sample;
      exact_energy += next * next;
    }
    const float score = get_similarity(product, exact_energy, place_energy);
    if (score > best_score)
    {
      best_score = score;
      best = distance;
    }
  }
  return {best, std::min(best_score, similarity)};
}

// What was played before fades out, for which `available` samples are left.
void TimeStretcher::GoTo(u32 position, u32 available)
{
  m_old_position = m_position;
  m_was_silent = m_is_silent;
  m_position = position;
  m_is_silent = false;
  m_overlap_length = m_was_silent ? m_overlap : std::min(m_overlap, available);
  m_overlap_left = m_overlap_length;
}

void TimeStretcher::GoToSilence(u32 available)
{
  GoTo(m_position, available);
  m_is_silent = true;
  m_debt = 0;
}

void TimeStretcher::PlanJump(u32 count, u32 available, u32 delay, bool can_repeat)
{
  const float count_f = static_cast<float>(count);
  // The slower the game, the longer it takes until something new comes.
  constexpr u32 MAX_DELAY = SIZE * 2 / 5;
  delay = std::min(static_cast<u32>(static_cast<float>(delay) / std::clamp(m_speed, 0.35f, 1.0f)),
                   std::max(delay, MAX_DELAY));

  // After that, nobody can hear the fading sound any more.
  const bool is_over = m_time_without_samples > m_sample_rate + m_sample_rate / 2;
  if (available < m_overlap + count)
  {
    if (!can_repeat || is_over)
    {
      GoToSilence(available);
      return;
    }
    // Far enough to get through the overlap and to the next jump.
    const u32 first = std::clamp(m_overlap + 2 * count, m_min_distance, m_max_distance);
    const u32 distance = FindSimilar(first, m_max_distance, false).distance;
    GoTo(m_position - distance, available);
    m_debt = std::max(m_debt - static_cast<float>(distance), 0.0f);
    return;
  }

  // After a long break of the thread that reads.
  if (available > std::min(delay * 3, SIZE * 3 / 4) + count)
  {
    GoTo(m_position + available - delay, available);
    m_debt = 0;
    return;
  }

  // The number of waiting samples goes up and down all the time. At full speed, it only matters
  // when it gets far away from what it should be. In a slow game, the more there are, the more
  // freely it can choose where to jump.
  constexpr float SLOW = 0.95f;
  constexpr float MIN_CHANGE = 0.04f;
  const float tolerance = m_speed < SLOW ? 0.0f : 0.6f;
  const float error =
      (static_cast<float>(available) - static_cast<float>(delay)) / static_cast<float>(delay);
  const float correction = error > tolerance  ? error - tolerance :
                           error < -tolerance ? error + tolerance :
                                                0.0f;
  const float missing = 1.0f - std::clamp(m_speed + correction * 0.5f, 0.05f, 1.5f);
  if (std::abs(missing) < MIN_CHANGE)
  {
    m_debt *= 0.98f;
    return;
  }
  m_debt += missing * count_f;
  const float limit = static_cast<float>(m_max_distance) * 0.7f;
  // Where nothing fits, such as right after a beat, it can wait for a while.
  constexpr float SIMILAR = 0.7f;
  const float patience = limit * 3.0f;
  if (m_debt >= limit && can_repeat)
  {
    const auto [distance, similarity] = FindSimilar(m_min_distance, m_max_distance, false);
    if (similarity < SIMILAR && m_debt < patience)
      return;
    GoTo(m_position - distance, available);
    m_debt -= static_cast<float>(distance);
  }
  else if (m_debt <= -limit)
  {
    const u32 needed = 2 * m_overlap + count;
    if (available <= needed + m_min_distance)
      return;
    const auto [distance, similarity] =
        FindSimilar(m_min_distance, std::min(m_max_distance, available - needed), true);
    if (similarity < SIMILAR && m_debt > -patience)
      return;
    GoTo(m_position + distance, available);
    m_debt += static_cast<float>(distance);
  }
}

bool TimeStretcher::Read(float (*out)[2], u32 count, u32 sample_rate, u32 delay, bool can_repeat)
{
  SetSampleRate(sample_rate);
  // There are at least two pieces in an overlap, also for the slow samples of a Wii Remote.
  const u32 piece = std::max(m_overlap / 2, 1u);
  delay = std::clamp(delay, m_overlap + 2 * piece, SIZE / 4);
  bool should_fade = false;
  while (count != 0)
  {
    const u32 now = std::min(count, piece);
    should_fade = ReadPiece(out, now, delay, can_repeat);
    out += now;
    count -= now;
  }
  return should_fade;
}

bool TimeStretcher::ReadPiece(float (*out)[2], u32 count, u32 delay, bool can_repeat)
{
  const u32 end = m_end_position.load(std::memory_order_acquire);
  const u32 num_new = end - m_last_end;
  m_last_end = end;
  m_time_without_samples = num_new != 0 ? 0 : std::min(m_time_without_samples + count, 1u << 30);

  if (m_is_silent && m_overlap_left == 0)
  {
    // It starts once enough is there, or with all there is if that's the whole sound.
    const u32 available = end - m_position;
    const bool is_whole = m_time_without_samples > m_sample_rate / 30;
    if (available >= delay || (is_whole && available > m_overlap))
    {
      m_speed = m_fast_average = 1.0f;
      m_debt = 0;
      GoTo(available > delay ? end - delay : m_position, 0);
    }
  }
  else if (!m_is_silent)
  {
    // About a quarter of a second each. (It's the same as an average of what's in this time.)
    const float weight =
        std::min(static_cast<float>(count) * 4.0f / static_cast<float>(m_sample_rate), 1.0f);
    const float speed = static_cast<float>(num_new) / static_cast<float>(count);
    m_fast_average += weight * (speed - m_fast_average);
    m_speed += weight * (m_fast_average - m_speed);
    if (m_overlap_left == 0)
      PlanJump(count, end - m_position, delay, can_repeat);
  }

  const float overlap_scale =
      m_overlap_length != 0 ? 1.0f / static_cast<float>(m_overlap_length) : 0.0f;
  for (u32 i = 0; i < count; ++i)
  {
    float left = 0, right = 0;
    if (!m_is_silent)
    {
      const Pair& pair = At(m_position++);
      left = pair.left;
      right = pair.right;
    }
    if (m_overlap_left != 0)
    {
      const float old_part = static_cast<float>(m_overlap_left--) * overlap_scale;
      left *= 1.0f - old_part;
      right *= 1.0f - old_part;
      if (!m_was_silent)
      {
        const Pair& old = At(m_old_position++);
        left += old.left * old_part;
        right += old.right * old_part;
      }
    }
    out[i][0] = left;
    out[i][1] = right;
  }
  if (m_is_silent && !m_was_silent && m_overlap_left == 0)
    m_position = m_old_position;

  const u32 oldest =
      m_overlap_left != 0 && !m_was_silent && static_cast<s32>(m_old_position - m_position) < 0 ?
          m_old_position :
          m_position;
  m_oldest_position.store(oldest - m_max_distance - m_step, std::memory_order_release);
  constexpr u32 FADES_AFTER = 8;  // a part of a second
  return m_is_silent || m_time_without_samples > m_sample_rate / FADES_AFTER;
}
