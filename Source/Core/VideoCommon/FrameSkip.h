// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <string_view>
#include <utility>

#include "Common/CommonTypes.h"
#include "Common/Timer.h"

// Frame skipping for slow hosts (the Nintendo 3DS frontend sets it). While a frame is skipped,
// the software renderer leaves out its draws and EFB clears, so the frame's XFB copy shows the last
// frame that was drawn. EFB copies still happen. The frame boundary is the XFB copy.
namespace FrameSkip
{
// The 3DS GPU renderer is drawing: it shows frames itself (no XFB in RAM to present), and
// s_present_efb takes the XFB copy's source rectangle (left, top, right, bottom) instead.
inline std::atomic<bool> s_gpu_renderer{false};
inline void (*s_present_efb)(int left, int top, int right, int bottom) = nullptr;

// Microseconds the GPU thread has spent working (not waiting for commands), the emulated CPU
// waiting for it, and the emulated CPU sleeping because the game runs at full speed.
inline std::atomic<std::uint64_t> s_gpu_busy_us{0};
inline std::atomic<std::uint64_t> s_cpu_wait_us{0};
inline std::atomic<std::uint64_t> s_cpu_spare_us{0};

// What the GPU thread is doing right now. Some of these take a microsecond or two at a time, so
// asking for the time at the start and the end of each would cost more than they do. The frontend
// looks at this a thousand times a second instead.
enum class Phase : u32
{
  Idle,      // there are no commands
  Commands,  // reading the game's commands, and everything that isn't one of these:
  State,     // bringing the 3DS GPU's state up to date for a draw
  Vertices,  // converting vertices for the 3DS GPU, or the software renderer's draws
  Textures,  // converting textures for the 3DS GPU
  Copies,    // EFB and XFB copies, and showing frames
  GpuWait,   // waiting for the 3DS GPU to finish
};
constexpr u32 NUM_PHASES = 7;
inline std::atomic<u32> s_phase{0};

// The GPU thread is in a phase while this exists.
class PhaseScope
{
public:
  explicit PhaseScope(Phase phase) : m_previous(s_phase.load(std::memory_order_relaxed))
  {
    s_phase.store(static_cast<u32>(phase), std::memory_order_relaxed);
  }
  ~PhaseScope() { s_phase.store(m_previous, std::memory_order_relaxed); }
  PhaseScope(const PhaseScope&) = delete;
  PhaseScope& operator=(const PhaseScope&) = delete;

private:
  const u32 m_previous;
};

// What the emulated CPU waits for. All but the first two wait for all commands, because the game
// may need something that the GPU thread has yet to do.
enum class CpuWait : u32
{
  LastFrame,    // the game is done with a frame, but the one before is still being drawn
  FullFifo,     // there is no room for the game's commands
  InStep,       // the game isn't meant to go ahead of the GPU thread
  Register,     // the game looks at a register that shows how far the GPU is
  ReadsOff,     // the game makes the GPU stop reading commands
  Breakpoint,   // the game wants to know when the GPU gets to a place in the FIFO
  MidFrame,     // there is no end of a frame among the last commands
  LongWait,     // the game was told that the GPU was done, but still waits after some time
  RamWrite,     // the GPU thread has changed emulated RAM in the last frames
  ChangedData,  // the game has changed something in the last frames that had only just been read
  JustPassed,   // the GPU thread has got to the end of the frame while the game was about to go
                // ahead
};
constexpr u32 NUM_CPU_WAITS = 11;

constexpr std::string_view GetName(CpuWait reason)
{
  // In the order of CpuWait.
  constexpr std::array<std::string_view, NUM_CPU_WAITS> NAMES{
      "last frame", "full FIFO", "in step",   "register",     "reads off",   "breakpoint",
      "mid-frame",  "long wait", "RAM write", "changed data", "just passed",
  };
  const auto index = static_cast<size_t>(reason);
  return index < NAMES.size() ? NAMES[index] : "?";
}

// How often it waited for each of them, and for how many microseconds.
struct CpuWaits
{
  std::atomic<std::uint32_t> count{0};
  std::atomic<std::uint32_t> time_us{0};
};
inline std::array<CpuWaits, NUM_CPU_WAITS> s_cpu_waits{};

// When it started to wait, if it still does.
inline std::atomic<std::uint64_t> s_cpu_waiting_since{0};

// How much there was to do: bytes that the emulated CPU has put into the FIFO, and in how many
// pieces, commands from the game (in the FIFO and in display lists), frames that were drawn and
// skipped, textures converted for the 3DS GPU and how many tiles (8x8 texels) that were, the game's
// draws, for how many of them the 3DS GPU had the vertices already, what they were merged into for
// it, in how many parts it got them, and the corners of all their triangles.
inline std::atomic<std::uint32_t> s_fifo_bytes{0};
inline std::atomic<std::uint32_t> s_fifo_pieces{0};
inline std::atomic<std::uint32_t> s_commands{0};
inline std::atomic<std::uint32_t> s_frames_drawn{0};
inline std::atomic<std::uint32_t> s_frames_skipped{0};
inline std::atomic<std::uint32_t> s_textures_converted{0};
inline std::atomic<std::uint32_t> s_tiles_converted{0};
// How many of these tiles another core has done for the video thread.
inline std::atomic<std::uint32_t> s_assistant_tiles{0};
inline std::atomic<std::uint32_t> s_draws{0};
inline std::atomic<std::uint32_t> s_kept_draws{0};
inline std::atomic<std::uint32_t> s_batches{0};
inline std::atomic<std::uint32_t> s_gpu_parts{0};
inline std::atomic<std::uint32_t> s_vertices{0};

// For the counters that only one thread changes.
inline void Count(std::atomic<std::uint32_t>& counter, std::uint32_t amount = 1)
{
  counter.store(counter.load(std::memory_order_relaxed) + amount, std::memory_order_relaxed);
}

// Adds the time from construction to destruction to a counter.
class TimeScope
{
public:
  explicit TimeScope(std::atomic<std::uint64_t>& counter)
      : m_counter(counter), m_start(Common::Timer::NowUs())
  {
  }
  ~TimeScope() { m_counter.fetch_add(Common::Timer::NowUs() - m_start, std::memory_order_relaxed); }
  TimeScope(const TimeScope&) = delete;
  TimeScope& operator=(const TimeScope&) = delete;

private:
  std::atomic<std::uint64_t>& m_counter;
  std::uint64_t m_start;
};

// The GPU thread is working while this exists.
class BusyScope
{
private:
  TimeScope m_time{s_gpu_busy_us};
  PhaseScope m_phase{Phase::Commands};
};

// The emulated CPU is waiting for the GPU thread while this exists.
class CpuWaitScope
{
public:
  explicit CpuWaitScope(CpuWait reason)
      : m_waits(s_cpu_waits[static_cast<u32>(reason)]), m_start(Common::Timer::NowUs())
  {
    s_cpu_waiting_since.store(m_start, std::memory_order_relaxed);
  }
  ~CpuWaitScope()
  {
    const std::uint64_t time = Common::Timer::NowUs() - m_start;
    s_cpu_waiting_since.store(0, std::memory_order_relaxed);
    s_cpu_wait_us.fetch_add(time, std::memory_order_relaxed);
    Count(m_waits.count);
    Count(m_waits.time_us, static_cast<std::uint32_t>(time));
  }
  CpuWaitScope(const CpuWaitScope&) = delete;
  CpuWaitScope& operator=(const CpuWaitScope&) = delete;

private:
  CpuWaits& m_waits;
  const std::uint64_t m_start;
};

// Decides whether a frame is drawn or skipped. Frames are skipped when drawing them slows the game
// down: when the emulated CPU waits for the GPU thread for more than a small part of the time, and
// for longer than the time that it has to spare anyway.
class AutoSkip
{
public:
  // Whether to draw the next frame. The times are in microseconds: now, and how long the emulated
  // CPU has waited and slept so far. max_skip is the most frames to skip one after another.
  bool OnFrame(std::uint64_t now, std::uint64_t waited, std::uint64_t spare, int max_skip)
  {
    const auto since = [](std::uint64_t time, std::uint64_t* last) {
      return static_cast<std::int64_t>(time - std::exchange(*last, time));
    };
    m_balance += since(now, &m_last_now) / ALLOWED_PART;
    m_balance += since(spare, &m_last_spare);
    m_balance -= since(waited, &m_last_waited);
    m_balance = std::clamp(m_balance, -MAX_BALANCE, MAX_BALANCE);

    if (m_balance >= 0 || m_skipped >= max_skip)
    {
      m_skipped = 0;
      return true;
    }
    ++m_skipped;
    return false;
  }

private:
  // Waiting for a 25th of the time (4%) is fine.
  static constexpr std::int64_t ALLOWED_PART = 25;
  // What was longer ago than this makes up for doesn't count any more.
  static constexpr std::int64_t MAX_BALANCE = 40'000;

  std::int64_t m_balance = 0;
  std::uint64_t m_last_now = 0;
  std::uint64_t m_last_waited = 0;
  std::uint64_t m_last_spare = 0;
  int m_skipped = 0;
};

// The most frames to skip after each drawn frame (0: draw every frame). Set from any thread.
inline std::atomic<int> s_max_skip{0};
// If the game's drawing code is skipped too, there could always be another frame to skip. So for
// more than one after another, each picture has to be gone after this time, in microseconds.
inline std::atomic<u32> s_max_picture_time_us{100'000};

// GPU thread only.
inline AutoSkip s_auto_skip;
inline bool s_skipping = false;

inline bool IsSkipping()
{
  return s_skipping;
}

// What the emulated CPU has decided about the frame after an XFB copy, if anything: maybe it has
// left out the game's drawing code for it (see Core/PowerPC/DrawCode/Skipper.h).
enum class NextFrame : u32
{
  Undecided,
  Draw,
  Skip,
};

// The end of a frame.
inline void OnXFBCopy(NextFrame next_frame)
{
  Count(s_skipping ? s_frames_skipped : s_frames_drawn);

  // Includes the wait that is going on.
  const std::uint64_t now = Common::Timer::NowUs();
  std::uint64_t waited = s_cpu_wait_us.load(std::memory_order_relaxed);
  const std::uint64_t waiting_since = s_cpu_waiting_since.load(std::memory_order_relaxed);
  if (waiting_since != 0 && waiting_since < now)
    waited += now - waiting_since;

  s_skipping = !s_auto_skip.OnFrame(now, waited, s_cpu_spare_us.load(std::memory_order_relaxed),
                                    s_max_skip.load(std::memory_order_relaxed));
  if (next_frame != NextFrame::Undecided)
    s_skipping = next_frame == NextFrame::Skip;
}

// XFB copies left out while skipping. The EFB still holds the last drawn frame, so the copy
// would only repeat it; but a game that alternates between two XFBs would then show the older
// frame still in the other one. So such an address is marked stale and not shown until a drawn
// frame is copied there again. GPU thread only.
inline std::array<std::uint32_t, 4> s_stale_xfb{};

inline void MarkXFBStale(std::uint32_t address)
{
  for (std::uint32_t& entry : s_stale_xfb)
  {
    if (entry == address)
      return;
  }
  for (std::uint32_t& entry : s_stale_xfb)
  {
    if (entry == 0)
    {
      entry = address;
      return;
    }
  }
  s_stale_xfb[0] = address;
}

inline void MarkXFBFresh(std::uint32_t address)
{
  for (std::uint32_t& entry : s_stale_xfb)
  {
    if (entry == address)
      entry = 0;
  }
}

// When a game starts, before the GPU thread reads its first commands.
inline void Reset()
{
  s_auto_skip = AutoSkip();
  s_skipping = false;
  s_stale_xfb = {};
}

inline bool IsXFBStale(std::uint32_t address)
{
  if (address == 0)
    return false;
  for (const std::uint32_t entry : s_stale_xfb)
  {
    if (entry == address)
      return true;
  }
  return false;
}
}  // namespace FrameSkip
