// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// The mixer for the sound output against the one from before the port: made-up sounds of all
// sources go through both. They come and go, at times slower than they're played, as in a game that
// doesn't run at full speed. Nobody may hear a difference, and silent sources may not take any
// time.
//
//   output SEED GAMES BUFFERS
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <random>
#include <vector>

#include "Common/Config/Config.h"
#include "Core/Config/MainSettings.h"
#include "Core/Core.h"
#include "side.h"

extern Core::State g_state;

namespace
{
constexpr std::size_t BUFFER_SIZE = 1024;  // pairs of samples
using Buffer = std::array<s16, BUFFER_SIZE * 2>;

struct Sound
{
  bool is_playing = false;
  u32 buffers_left = 0;
  double samples_due = 0;
  double pitch = 0;
  double volume = 0;
  double noise = 0;
  double phase = 0;
};

double GetSeconds()
{
  timespec time;
  clock_gettime(CLOCK_THREAD_CPUTIME_ID, &time);
  return time.tv_sec + time.tv_nsec * 1e-9;
}

class Game
{
public:
  explicit Game(u64 seed) : m_random(seed)
  {
    g_state = Core::State::Running;
    Config::SetCurrent(Config::MAIN_WIIMOTE_ENABLE_SPEAKER, true);
    Config::SetCurrent(Config::MAIN_AUDIO_FILL_GAPS, Below(5) != 0);
    // (On a 3DS, there's room for 125 ms of a GBA's sound. The usual setting is 80 ms.)
    Config::SetCurrent(Config::MAIN_AUDIO_BUFFER_SIZE, static_cast<int>(20 + Below(100)));
    m_new_side = MakeNewSide();
    m_original_side = MakeOriginalSide();
    // Most games only use one or two sources.
    const bool has_many = Below(2) == 0;
    for (u32 source = 0; source < NUM_SOURCES; ++source)
    {
      if (source == GAME || Below(has_many ? 2 : 12) == 0)
      {
        m_is_used[source] = true;
        ++m_num_used;
      }
    }
  }

  // The new mixer leaves out what changes a sample by less than 1. After that, a source's samples
  // may be rounded in the other direction.
  int GetMaxDifference() const { return m_num_used; }

  // Returns the biggest difference of a sample.
  int Run(u32 num_buffers, u64* num_different)
  {
    int biggest = 0;
    for (u32 i = 0; i < num_buffers; ++i)
    {
      if (Below(60) == 0)
        m_speed = Below(3) == 0 ? 1.0 : 0.2 + Below(80) * 0.01;
      if (Below(200) == 0)
        g_state = g_state == Core::State::Running ? Core::State::Paused : Core::State::Running;
      for (u32 source = 0; source < NUM_SOURCES; ++source)
      {
        if (m_is_used[source])
          Play(source);
      }

      Buffer new_samples, original_samples;
      m_new_side->Mix(new_samples.data(), BUFFER_SIZE);
      m_original_side->Mix(original_samples.data(), BUFFER_SIZE);
      for (std::size_t j = 0; j < new_samples.size(); ++j)
      {
        const int difference = std::abs(new_samples[j] - original_samples[j]);
        biggest = std::max(biggest, difference);
        *num_different += difference != 0;
      }
    }
    return biggest;
  }

private:
  u32 Below(u32 limit) { return static_cast<u32>(m_random() % limit); }

  void Play(u32 source)
  {
    Sound& sound = m_sounds[source];
    if (sound.buffers_left-- == 0)
    {
      sound.is_playing = !sound.is_playing;
      sound.buffers_left = Below(Below(2) == 0 ? 10 : 150);
      sound.pitch = 0.002 + Below(1000) * 0.0005;
      sound.volume = Below(30000);
      sound.noise = Below(3) == 0 ? Below(8000) : 0;
      const u32 left = Below(256);
      const u32 right = Below(3) == 0 ? Below(256) : left;
      m_new_side->SetVolume(source, left, right);
      m_original_side->SetVolume(source, left, right);
    }
    if (!sound.is_playing || g_state != Core::State::Running)
      return;

    sound.samples_due += SAMPLE_RATES[source] * m_speed * BUFFER_SIZE / OUTPUT_RATE;
    // (The sound chip hands them on in such pieces.)
    while (sound.samples_due >= 32)
    {
      std::array<s16, 32 * 2> samples;
      for (std::size_t i = 0; i < samples.size(); i += 2)
      {
        sound.phase += sound.pitch;
        const double noise = sound.noise * (Below(2001) * 0.001 - 1);
        samples[i] = std::clamp(std::sin(sound.phase) * sound.volume + noise, -32768.0, 32767.0);
        samples[i + 1] =
            std::clamp(std::cos(sound.phase * 0.7) * sound.volume - noise, -32768.0, 32767.0);
      }
      m_new_side->Push(source, samples.data(), 32);
      m_original_side->Push(source, samples.data(), 32);
      sound.samples_due -= 32;
    }
  }

  std::mt19937_64 m_random;
  std::unique_ptr<Side> m_new_side;
  std::unique_ptr<Side> m_original_side;
  std::array<bool, NUM_SOURCES> m_is_used{};
  int m_num_used = 0;
  std::array<Sound, NUM_SOURCES> m_sounds;
  double m_speed = 1.0;
};

// How long a buffer takes when only the game's own sound is playing.
double GetTimePerBuffer(Side* side)
{
  constexpr u32 PAIRS_PER_BUFFER = SAMPLE_RATES[GAME] * BUFFER_SIZE / OUTPUT_RATE + 1;
  constexpr std::array<s16, PAIRS_PER_BUFFER * 2> SAMPLES{100, 200, 300};
  constexpr u32 BUFFERS_PER_SECOND = OUTPUT_RATE / BUFFER_SIZE;
  double shortest = 1;
  for (u32 i = 0; i < BUFFERS_PER_SECOND * 3; ++i)
  {
    side->Push(GAME, SAMPLES.data(), PAIRS_PER_BUFFER);
    Buffer samples;
    const double start = GetSeconds();
    side->Mix(samples.data(), BUFFER_SIZE);
    // The other sources are silent from the start, but it takes them a second to find that out.
    if (i > BUFFERS_PER_SECOND * 2)
      shortest = std::min(shortest, GetSeconds() - start);
  }
  return shortest;
}
}  // namespace

int main(int argc, char** argv)
{
  const u32 seed = argc > 1 ? std::strtoul(argv[1], nullptr, 0) : 1;
  const u32 num_games = argc > 2 ? std::strtoul(argv[2], nullptr, 0) : 20;
  const u32 num_buffers = argc > 3 ? std::strtoul(argv[3], nullptr, 0) : 1000;
  Config::Init();

  u32 failures = 0;
  u64 num_different = 0;
  for (u32 i = 0; i < num_games; ++i)
  {
    Game game(seed + i);
    const int difference = game.Run(num_buffers, &num_different);
    if (difference <= game.GetMaxDifference())
      continue;
    std::printf("seed %u: a sample differs by %d\n", seed + i, difference);
    ++failures;
  }

  g_state = Core::State::Running;
  Config::SetCurrent(Config::MAIN_AUDIO_FILL_GAPS, true);
  const double new_time = GetTimePerBuffer(MakeNewSide().get());
  const double original_time = GetTimePerBuffer(MakeOriginalSide().get());
  // There are 12 sources.
  if (new_time > original_time / 6)
  {
    std::printf("The silent sources still take time.\n");
    ++failures;
  }
  std::printf("output: %u games, %u failures; %.4f%% of the samples are rounded differently; a "
              "buffer takes %.1f us instead of %.1f\n",
              num_games, failures,
              num_different * 100.0 /
                  (static_cast<double>(num_games) * num_buffers * 2 * BUFFER_SIZE),
              new_time * 1e6, original_time * 1e6);
  return failures != 0;
}
