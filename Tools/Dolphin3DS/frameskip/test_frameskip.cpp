// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Runs FrameSkip::AutoSkip against a simple model of the two threads: the emulated CPU needs `cpu`
// ms for each frame of the game, the video thread `draw` ms for a frame that is drawn and `skip` ms
// for one that isn't. The CPU may be one frame ahead (ahead) or not at all.
#include <cstdio>
#include <cstdlib>
#include <random>
#include "VideoCommon/FrameSkip.h"
u64 Common::Timer::NowUs()
{
  return 0;
}

struct Result
{
  double fps, drawn, waiting;
  int longest_gap;
};
static Result Run(double cpu, double draw, double skip, bool ahead, int max_skip, double noise)
{
  std::mt19937 rng(1);
  std::uniform_real_distribution<double> d(1 - noise, 1 + noise);
  FrameSkip::AutoSkip auto_skip;
  double cpu_time = 0, video_time = 0, waited = 0, spare = 0;
  bool drawing = true;
  int drawn = 0, gap = 0, longest = 0;
  const int FRAMES = 6000;
  for (int n = 0; n < FRAMES; ++n)
  {
    const double start = cpu_time;
    const double last_video = video_time;
    cpu_time += cpu * d(rng);
    // The video thread works on what the game sends during the frame, up to its end.
    const double work = (drawing ? draw : skip) * d(rng);
    video_time = std::max(cpu_time, std::max(last_video, start) + work);
    const double wait_until = ahead ? last_video : video_time;
    if (wait_until > cpu_time)
    {
      waited += wait_until - cpu_time;
      cpu_time = wait_until;
    }
    // No faster than the real console: 60 frames a second here.
    const double frame_end = (n + 1) * 1000.0 / 60;
    if (cpu_time < frame_end && cpu_time - start < 1000.0 / 60)
    {
      const double end = start + 1000.0 / 60;
      spare += end - cpu_time;
      cpu_time = end;
    }
    if (drawing)
    {
      ++drawn;
      gap = 0;
    }
    else
      longest = std::max(longest, ++gap);
    drawing =
        auto_skip.OnFrame(u64(video_time * 1000), u64(waited * 1000), u64(spare * 1000), max_skip);
  }
  return {FRAMES / cpu_time * 1000, drawn / cpu_time * 1000, 100 * waited / cpu_time, longest};
}

int main()
{
  printf("%5s %5s %5s | %-28s | %-34s | %-28s\n", "cpu", "draw", "skip",
         "in step, 3: speed fps drawn", "ahead, 3: speed fps drawn wait gap",
         "ahead, draws everything");
  const double cases[][3] = {{30, 12, 3},  {30, 25, 3}, {30, 35, 3},  {30, 60, 3},
                             {30, 120, 5}, {20, 25, 3}, {20, 40, 5},  {20, 100, 8},
                             {12, 10, 2},  {12, 20, 2}, {12, 30, 3},  {8, 14, 3},
                             {8, 40, 4},   {60, 40, 4}, {15, 200, 5}, {30, 30, 28}};
  for (const auto& c : cases)
  {
    const Result a = Run(c[0], c[1], c[2], false, 3, 0.2), b = Run(c[0], c[1], c[2], true, 3, 0.2),
                 n = Run(c[0], c[1], c[2], true, 0, 0.2);
    printf("%5.0f %5.0f %5.0f | %5.1f fps %5.1f drawn         | %5.1f fps %5.1f drawn %4.1f%% gap "
           "%d | %5.1f fps %5.1f drawn %4.1f%%\n",
           c[0], c[1], c[2], a.fps, a.drawn, b.fps, b.drawn, b.waiting, b.longest_gap, n.fps,
           n.drawn, n.waiting);
  }
}
