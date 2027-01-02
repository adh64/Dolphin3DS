// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// What goes to the speakers when a game runs at different speeds. Few games always run at full
// speed on a 3DS. The sound has to go along with them: slower, in the right pitch, without noise,
// and without playing a beat twice. The mixer from before the port shows how it would be without
// the time stretcher. Also: made-up sounds of all sources come and go, and silent sources may not
// take any time.
//
//   output SEED GAMES BUFFERS
#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <functional>
#include <numbers>
#include <random>
#include <vector>

#include "Common/Config/Config.h"
#include "Core/Config/MainSettings.h"
#include "Core/Core.h"
#include "side.h"

extern Core::State g_state;

namespace
{
constexpr std::size_t BUFFER_SIZE = 512;  // pairs of samples
using Buffer = std::array<s16, BUFFER_SIZE * 2>;
constexpr double TAU = 2 * std::numbers::pi;

double GetSeconds()
{
  timespec time;
  clock_gettime(CLOCK_THREAD_CPUTIME_ID, &time);
  return time.tv_sec + time.tv_nsec * 1e-9;
}

// Plays a sound (volume from -1 to 1 at a time of the game) the way a game at this speed hands it
// on: some of its frames take longer than others. Returns the left side.
std::vector<double> Play(Side* side, u32 source, double speed, double seconds, u64 seed,
                         const std::function<double(double)>& sound)
{
  std::mt19937_64 random(seed);
  const double rate = SAMPLE_RATES[source];
  std::vector<double> out;
  u64 pushed = 0;
  double frame_start = 0, frame_end = 0;  // in real time
  u64 frame = 0;
  for (u64 buffer = 0; buffer * BUFFER_SIZE < seconds * OUTPUT_RATE; ++buffer)
  {
    const double now = static_cast<double>(buffer * BUFFER_SIZE) / OUTPUT_RATE;
    while (true)
    {
      if (now >= frame_end)
      {
        // A frame is never ready before its time, and the game catches up if it can.
        ++frame;
        frame_start = frame_end;
        const double length = 0.4 + static_cast<double>(random() % 1000) * 0.0012;
        frame_end = std::max(frame_start + length / 60 / speed * 0.9, frame / 60.0 / speed);
        continue;
      }
      break;
    }
    const double game_time = (frame - 1 + (now - frame_start) / (frame_end - frame_start)) / 60.0;
    while (static_cast<double>(pushed + 32) <= game_time * rate)
    {
      std::array<s16, 64> samples;
      for (u32 i = 0; i < 32; ++i, ++pushed)
        samples[i * 2] = samples[i * 2 + 1] = std::lround(sound(pushed / rate) * 32767);
      side->Push(source, samples.data(), 32);
    }
    Buffer samples;
    side->Mix(samples.data(), BUFFER_SIZE);
    for (std::size_t i = 0; i < BUFFER_SIZE; ++i)
      out.push_back(samples[i * 2] / 32768.0);
  }
  return out;
}

void Transform(std::vector<std::complex<double>>* data)
{
  const std::size_t size = data->size();
  for (std::size_t i = 1, j = 0; i < size; ++i)
  {
    std::size_t bit = size >> 1;
    for (; (j & bit) != 0; bit >>= 1)
      j ^= bit;
    j ^= bit;
    if (i < j)
      std::swap((*data)[i], (*data)[j]);
  }
  for (std::size_t length = 2; length <= size; length <<= 1)
  {
    const std::complex<double> step = std::polar(1.0, -TAU / static_cast<double>(length));
    for (std::size_t i = 0; i < size; i += length)
    {
      std::complex<double> factor = 1;
      for (std::size_t j = 0; j < length / 2; ++j, factor *= step)
      {
        const std::complex<double> a = (*data)[i + j];
        const std::complex<double> b = (*data)[i + j + length / 2] * factor;
        (*data)[i + j] = a + b;
        (*data)[i + j + length / 2] = a - b;
      }
    }
  }
}

constexpr std::array<double, 5> NOTES = {98.0, 196.0, 246.94, 293.66, 1174.66};

double Chord(double time)
{
  double sum = 0;
  for (const double note : NOTES)
    sum += std::sin(time * TAU * note);
  return sum * 0.15;
}

// How much louder the notes are than everything that isn't near them, in decibels.
double MeasureNotes(const std::vector<double>& samples)
{
  constexpr std::size_t SIZE = 1 << 17;
  std::vector<std::complex<double>> data(SIZE);
  const std::size_t start = samples.size() - SIZE;
  for (std::size_t i = 0; i < SIZE; ++i)
    data[i] = samples[start + i] * (0.5 - 0.5 * std::cos(TAU * i / SIZE));
  Transform(&data);
  double notes = 0, rest = 0;
  for (std::size_t i = 1; i < SIZE / 2; ++i)
  {
    const double frequency = static_cast<double>(i) * OUTPUT_RATE / SIZE;
    const bool is_note = std::ranges::any_of(
        NOTES, [frequency](double note) { return std::abs(frequency - note) < 12; });
    (is_note ? notes : rest) += std::norm(data[i]);
  }
  return 10 * std::log10(notes / rest);
}

// Short beats, four per second.
constexpr double BEATS_PER_SECOND = 4;
double Beats(double time)
{
  const double since = std::fmod(time, 1 / BEATS_PER_SECOND);
  return since < 0.05 ? std::sin(since * TAU * 400) * std::exp(-since * 80) * 0.9 : 0;
}

u32 CountBeats(const std::vector<double>& samples)
{
  u32 count = 0;
  double level = 0;
  bool is_loud = false;
  for (const double sample : samples)
  {
    level = std::max(std::abs(sample), level * 0.9985);
    if (!is_loud && level > 0.35)
    {
      is_loud = true;
      ++count;
    }
    else if (is_loud && level < 0.12)
    {
      is_loud = false;
    }
  }
  return count;
}

u32 TestSpeeds(u64 seed)
{
  struct Limits
  {
    double speed;
    double min_loudness;  // of notes
    double max_more_beats;
  };
  constexpr std::array<Limits, 7> LIMITS = {
      // (At a quarter of the speed, there are breaks in which it can't wait for a good place.)
      {{1.0, 35, 1.5},
       {0.97, 30, 1.5},
       {0.85, 25, 1.5},
       {0.7, 20, 1.5},
       {0.55, 20, 1.5},
       {0.4, 18, 2.5},
       {0.25, 18, 8}}};
  constexpr double SECONDS = 8;
  u32 failures = 0;
  for (const u32 source : {u32(GAME), u32(STREAM)})
  {
    for (const auto& [speed, min_loudness, max_more_beats] : LIMITS)
    {
      std::array<double, 2> loudness;
      std::array<u32, 2> beats;
      for (u32 i = 0; i < 2; ++i)
      {
        const auto make = [i] { return i == 0 ? MakeNewSide() : MakeOriginalSide(); };
        loudness[i] = MeasureNotes(Play(make().get(), source, speed, SECONDS, seed, Chord));
        beats[i] = CountBeats(Play(make().get(), source, speed, SECONDS, seed, Beats));
      }
      const double expected = SECONDS * speed * BEATS_PER_SECOND;
      const bool ok = loudness[0] >= min_loudness && beats[0] >= expected - 2.5 &&
                      beats[0] <= expected + max_more_beats;
      failures += !ok;
      std::printf("%s source %u at %3.0f%%: notes %.1f dB above the noise (without the time "
                  "stretcher %.1f), %u beats of %.0f (%u)\n",
                  ok ? "ok    " : "FAILED", source, speed * 100, loudness[0], loudness[1], beats[0],
                  expected, beats[1]);
    }
  }
  return failures;
}

struct Sound
{
  bool is_playing = false;
  u32 buffers_left = 0;
  double samples_due = 0;
  double pitch = 0;
  double volume = 0;
  double phase = 0;
};

// Sounds of all sources come and go, the speed changes, and sometimes the game is paused. Whatever
// happens, nothing may get louder than it was, and it has to be silent in the end.
class Game
{
public:
  explicit Game(u64 seed) : m_random(seed)
  {
    g_state = Core::State::Running;
    Config::SetCurrent(Config::MAIN_WIIMOTE_ENABLE_SPEAKER, true);
    Config::SetCurrent(Config::MAIN_AUDIO_FILL_GAPS, Below(5) != 0);
    Config::SetCurrent(Config::MAIN_AUDIO_BUFFER_SIZE, static_cast<int>(20 + Below(100)));
    m_side = MakeNewSide();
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

  bool Run(u32 num_buffers)
  {
    const int max_volume = 30000 / m_num_used;
    int loudest = 0;
    Buffer samples;
    for (u32 i = 0; i < num_buffers; ++i)
    {
      if (Below(60) == 0)
        m_speed = Below(3) == 0 ? 1.0 : 0.2 + Below(80) * 0.01;
      if (Below(200) == 0)
        g_state = g_state == Core::State::Running ? Core::State::Paused : Core::State::Running;
      for (u32 source = 0; source < NUM_SOURCES; ++source)
      {
        if (m_is_used[source])
          Play(source, max_volume);
      }
      // Sometimes, the thread that mixes doesn't get its turn for a while.
      if (Below(50) == 0)
        i += Below(40);
      m_side->Mix(samples.data(), BUFFER_SIZE);
      for (const s16 sample : samples)
        loudest = std::max(loudest, std::abs(int(sample)));
    }
    g_state = Core::State::Running;
    for (u32 i = 0; i < 4 * OUTPUT_RATE / BUFFER_SIZE; ++i)
      m_side->Mix(samples.data(), BUFFER_SIZE);
    const bool is_silent =
        std::ranges::all_of(samples, [](s16 sample) { return std::abs(int(sample)) <= 1; });
    if (!is_silent)
      std::puts("It isn't silent in the end.");
    // (Between two samples, a curve may be higher than both.)
    const bool is_too_loud = loudest > max_volume * m_num_used * 1.15;
    if (is_too_loud || loudest < max_volume / 4)
      std::printf("The loudest sample is %d, with %d of %d sources\n", loudest, max_volume,
                  m_num_used);
    return is_silent && !is_too_loud && loudest >= max_volume / 4;
  }

private:
  u32 Below(u32 limit) { return static_cast<u32>(m_random() % limit); }

  void Play(u32 source, int max_volume)
  {
    Sound& sound = m_sounds[source];
    if (sound.buffers_left-- == 0)
    {
      sound.is_playing = !sound.is_playing;
      sound.buffers_left = Below(Below(2) == 0 ? 20 : 300);
      sound.pitch = 0.002 + Below(1000) * 0.0005;
      sound.volume = Below(3) == 0 ? max_volume : Below(max_volume);
      m_side->SetVolume(source, Below(3) == 0 ? Below(256) : 255, 255);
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
        samples[i] = std::lround(std::sin(sound.phase) * sound.volume);
        samples[i + 1] = std::lround(std::cos(sound.phase * 0.7) * sound.volume);
      }
      m_side->Push(source, samples.data(), 32);
      sound.samples_due -= 32;
    }
  }

  std::mt19937_64 m_random;
  std::unique_ptr<Side> m_side;
  std::array<bool, NUM_SOURCES> m_is_used{};
  int m_num_used = 0;
  std::array<Sound, NUM_SOURCES> m_sounds;
  double m_speed = 1.0;
};

// How long a buffer takes when only the game's own sound is playing, at full speed or half of it.
double GetTimePerBuffer(Side* side, double speed)
{
  const u32 pairs = static_cast<u32>(SAMPLE_RATES[GAME] * speed * BUFFER_SIZE / OUTPUT_RATE) + 1;
  constexpr u32 BUFFERS_PER_SECOND = OUTPUT_RATE / BUFFER_SIZE;
  std::vector<s16> sound(pairs * 2);
  double total = 0;
  u64 pushed = 0;
  for (u32 i = 0; i < BUFFERS_PER_SECOND * 5; ++i)
  {
    for (s16& sample : sound)
      sample = std::lround(Chord(static_cast<double>(pushed++ / 2) / SAMPLE_RATES[GAME]) * 30000);
    side->Push(GAME, sound.data(), pairs);
    Buffer samples;
    const double start = GetSeconds();
    side->Mix(samples.data(), BUFFER_SIZE);
    // The other sources are silent from the start, but it takes them a moment to find that out.
    if (i > BUFFERS_PER_SECOND * 2)
      total += GetSeconds() - start;
  }
  return total / (BUFFERS_PER_SECOND * 3);
}
}  // namespace

int main(int argc, char** argv)
{
  const u32 seed = argc > 1 ? std::strtoul(argv[1], nullptr, 0) : 1;
  const u32 num_games = argc > 2 ? std::strtoul(argv[2], nullptr, 0) : 20;
  const u32 num_buffers = argc > 3 ? std::strtoul(argv[3], nullptr, 0) : 2000;
  Config::Init();
  Config::SetCurrent(Config::MAIN_AUDIO_KEEP_PACE, true);

  g_state = Core::State::Running;
  Config::SetCurrent(Config::MAIN_AUDIO_FILL_GAPS, true);
  Config::SetCurrent(Config::MAIN_AUDIO_BUFFER_SIZE, 80);

  u32 failures = TestSpeeds(seed);

  // The shortest times, as other programs may run at the same time.
  double new_time = 1, slow_time = 1, original_time = 1;
  for (u32 i = 0; i < 5; ++i)
  {
    new_time = std::min(new_time, GetTimePerBuffer(MakeNewSide().get(), 1.0));
    slow_time = std::min(slow_time, GetTimePerBuffer(MakeNewSide().get(), 0.5));
    original_time = std::min(original_time, GetTimePerBuffer(MakeOriginalSide().get(), 1.0));
  }
  // There are 12 sources.
  if (new_time > original_time / 4 || slow_time > original_time / 3)
  {
    std::printf("The silent sources or the time stretcher take too much time.\n");
    ++failures;
  }

  for (u32 i = 0; i < num_games; ++i)
  {
    if (Game(seed + i).Run(num_buffers))
      continue;
    std::printf("seed %u failed\n", seed + i);
    ++failures;
  }
  std::printf("output: %u games, %u failures; a buffer takes %.1f us, %.1f at half the speed, "
              "instead of %.1f\n",
              num_games, failures, new_time * 1e6, slow_time * 1e6, original_time * 1e6);
  return failures != 0;
}
