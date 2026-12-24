// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// A game on the emulated CPU's thread, which uses the GPU like games with Nintendo's GX library do,
// and the video thread. Both run Dolphin's real code for the FIFO, the pixel engine, the command
// reader and timed events, with random amounts of work on both sides. Checked are that
//  - the video thread gets each draw once, in order and with the right vertices, also from display
//    lists that the game writes again two frames later,
//  - each GXDrawDone is answered by exactly one interrupt,
//  - the game never is more than one frame ahead,
//  - it doesn't have to wait where it only waits for the next field, but time doesn't pass for it
//    where it waits for the GPU,
//  - the token register, copies to RAM and the FIFO's status are right when the game looks at them,
//  - the interrupt for a breakpoint in the FIFO comes once, and after those for all tokens before
//    it. A game that only uses it to go on doesn't wait for the GPU when it looks at the FIFO,
//  - nothing hangs.
//
//   ahead SEED RUNS FRAMES
//
// Settings (environment variables): AHEAD=0 for a game that's always in step, MIDFRAME=0 for one
// that is only in step in the middle of its frames, KIND=n for one kind of game, RUN=n for one run,
// SHOW=1 for the numbers of each run, LOG=1 for Dolphin's log.
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <vector>

#define private public
#include "Common/BlockingLoop.h"
#include "Core/HW/ProcessorInterface.h"
#include "VideoCommon/CommandProcessor.h"
#include "VideoCommon/Fifo.h"
#include "VideoCommon/PixelEngine.h"
#undef private

#include "Common/Config/Config.h"
#include "Common/Swap.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HW/GPFifo.h"
#include "Core/HW/MMIO.h"
#include "Core/HW/MemoryChanges.h"
#include "Core/HW/SystemTimers.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/System.h"
#include "VideoCommon/AsyncRequests.h"
#include "VideoCommon/BPMemory.h"
#include "VideoCommon/DirectDraw.h"
#include "VideoCommon/FrameSkip.h"
#include "test.h"

namespace Core
{
void DeclareAsCPUThread();
}

using Clock = std::chrono::steady_clock;

namespace
{
constexpr u32 CP = 0x0C000000, PE = 0x0C001000, PI = 0x0C003000;
constexpr u32 CAUSE_VI = 0x100, CAUSE_TOKEN = 0x200, CAUSE_FINISH = 0x400, CAUSE_CP = 0x800;

void Spin(double us)
{
  const auto end = Clock::now() + std::chrono::nanoseconds(static_cast<s64>(us * 1000));
  while (Clock::now() < end)
  {
  }
}

struct Random
{
  explicit Random(u32 seed) : m_rng(seed) {}
  u32 operator()() { return static_cast<u32>(m_rng()); }
  u32 operator()(u32 n) { return static_cast<u32>(m_rng() % n); }
  bool Chance(u32 percent) { return m_rng() % 100 < percent; }
  std::mt19937 m_rng;
};

// ---- What the game has sent, for the video thread to compare with ----

constexpr u32 MAX_DRAWS = 1u << 20;
std::vector<u32> g_expected(MAX_DRAWS);  // serial numbers of the draws, in order
std::atomic<u32> g_issued{0};
std::atomic<u32> g_seen{0};
std::atomic<bool> g_check_order{true};  // each draw has to come through
std::atomic<u32> g_errors{0};
std::atomic<u32> g_mismatches{0};
std::atomic<u32> g_pictures{0};
std::atomic<u64> g_progress{0};
std::atomic<double> g_video_load{1.0};
std::string g_what;

u32 Mix(u32 a, u32 b)
{
  u32 h = (a ^ 0x9E3779B9u) * 0x85EBCA6Bu + b;
  h ^= h >> 13;
  h *= 0xC2B2AE35u;
  return h ^ (h >> 16);
}

void Error(const char* text, u32 a = 0, u32 b = 0)
{
  if (g_errors.fetch_add(1) < 10)
    printf("ERROR (%s): %s %x %x\n", g_what.c_str(), text, a, b);
}

// ---- Video thread ----

Random g_video_random{1};

void VideoWork(u32 serial)
{
  const u32 h = Mix(serial, 77);
  const double load = g_video_load.load(std::memory_order_relaxed);
  double us = (h & 0xFF) * load * 0.02;
  if ((h >> 8) % 400 == 0)
    us += 400 * load;
  if ((h >> 20) % 100 == 0)
    std::this_thread::yield();
  if (us > 0)
    Spin(us);
}

void CheckDraw(u32 count, const u8* src)
{
  const auto word = [src](u32 i) { return Common::swap32(src + i * 4); };
  const u32 serial = word(0);
  // Wait in the middle of reading now and then.
  if (Mix(serial, 5) % 64 == 0)
    Spin(3);
  bool right = true;
  for (u32 i = 1; i < count * 3; ++i)
    right &= word(i) == Mix(serial, i);

  u32 index = g_seen.load(std::memory_order_relaxed);
  if (g_check_order.load(std::memory_order_relaxed))
  {
    if (!right || serial != g_expected[index])
    {
      ++g_mismatches;
      Error(right ? "another draw than expected" : "wrong vertices", serial, g_expected[index]);
    }
  }
  else
  {
    // Draws of skipped frames don't come through.
    const u32 issued = g_issued.load(std::memory_order_acquire);
    u32 found = index;
    while (found < issued && g_expected[found] != serial)
      ++found;
    if (!right || found == issued)
      ++g_mismatches;
    else
      index = found;
  }
  g_seen.store(index + 1, std::memory_order_release);
  VideoWork(serial);
}

void OnDraws(const VertexLoaderBase& loader, const TVtxDesc&, const VAT&,
             const DirectDraw::Draws& draws)
{
  const u8* command = draws.begin;
  while (command < draws.end)
  {
    const u32 count = DirectDraw::GetVertexCount(command);
    CheckDraw(count, DirectDraw::GetVertices(command));
    command += DirectDraw::DRAW_HEADER_SIZE + count * loader.m_vertex_size;
  }
}

}  // namespace

void OnEfbCopy(u32 address)
{
  // What the picture is like: the number of the last draw.
  const u32 seen = g_seen.load(std::memory_order_relaxed);
  const u32 value = Common::swap32(seen != 0 ? g_expected[seen - 1] : 0);
  Spin(2);
  for (u32 i = 0; i < 64; ++i)
    std::memcpy(g_ram + address + i * 4, &value, 4);
}

namespace
{
void OnPicture(int, int, int, int)
{
  g_pictures.fetch_add(1, std::memory_order_relaxed);
  if (g_video_load.load() > 0 && g_pictures.load() % 3 == 0)
    Spin(20 * g_video_load.load());
}

// ---- Emulated CPU ----

enum class Kind : u32
{
  DrawDone,      // GXDrawDone at the end of each frame, then the picture is shown
  SetDrawDone,   // GXSetDrawDone, and GXWaitDrawDone before the next frame's first command
  NoRetrace,     // the same, but it doesn't always wait for the next field
  Token,         // waits for a token's interrupt
  Poll,          // waits until the FIFO is empty
  TwoFifos,      // writes one FIFO while the GPU reads the other
  Copies,        // copies the EFB to RAM and reads it, in some of the time
  Skipping,      // like DrawDone, with frames skipped
  Rewriting,     // changes its display lists right after GXDrawDone
  MidRetrace,    // like DrawDone, but it also waits for the next field in the middle of a frame
  LateWait,      // sends much more between GXSetDrawDone and GXWaitDrawDone
  LateToken,     // waits for a token in the middle of a frame
  MidRewriting,  // changes a display list after it has waited for the next field
  Breakpoint,    // has the GPU stop in the middle of each frame, right after a token
  COUNT,
};
const char* const KIND_NAMES[] = {
    "DrawDone", "SetDrawDone", "NoRetrace",  "Token",    "Poll",      "TwoFifos",     "Copies",
    "Skipping", "Rewriting",   "MidRetrace", "LateWait", "LateToken", "MidRewriting", "Breakpoint"};

// A game that changes what the GPU is reading may send it nonsense, and then wait forever for an
// answer to a command that was lost.
struct GaveUp
{
};

struct Stats
{
  u64 frames = 0, ahead = 0, waits = 0, idles = 0, finishes = 0, suspends = 0;
  // In the middle of a frame: how often the GPU still had something to do when the game began to
  // wait for a field and when it had one, how often Dolphin made it wait for the GPU, and how many
  // fields passed while the game waited for that itself.
  u64 mid_busy = 0, mid_ahead = 0, mid_waits = 0, fields_lost = 0;
  bool needs_no_mid_waits = false;  // It only ever waits for fields there.
  // How often it had the GPU stop, and how often it heard of that before the video thread was
  // there.
  u64 breakpoints = 0, early_breakpoints = 0, breakpoint_waits = 0, register_waits = 0;
  bool has_plain_breakpoints = false;  // There are no other tokens before them.
  u64 late_tokens = 0;                 // heard of after a later one
};

u32 CountWaits(FrameSkip::CpuWait reason)
{
  return FrameSkip::s_cpu_waits[static_cast<u32>(reason)].count;
}

class Game
{
public:
  Game(Core::System& system, Random& random, Kind kind)
      : m_system(system), m_timing(system.GetCoreTiming()), m_ppc(system.GetPPCState()),
        m_pipe(system.GetGPFifo()), m_random(random), m_kind(kind)
  {
    auto& pi = system.GetProcessorInterface();
    pi.Init();
    system.GetCommandProcessor().Init();
    system.GetPixelEngine().Init();
    m_pipe.Init();
    pi.RegisterMMIO(&m_mmio, PI);
    system.GetCommandProcessor().RegisterMMIO(&m_mmio, CP);
    system.GetPixelEngine().RegisterMMIO(&m_mmio, PE);
    m_vi_event = m_timing.RegisterEvent("VI", [](Core::System& s, u64, s64 late) {
      s.GetProcessorInterface().SetInterrupt(CAUSE_VI, true);
      s.GetCoreTiming().ScheduleEvent(FIELD - late, s_vi_event);
    });
    s_vi_event = m_vi_event;
    m_timing.ScheduleEvent(FIELD, m_vi_event);
    m_timing.Advance();
    W32(PI + 4, CAUSE_VI | CAUSE_TOKEN | CAUSE_FINISH | CAUSE_CP);
    W16(PE + 0x0A, 3);

    m_fifo_size = 0x8000u << m_random(4);
    SetUpFifos();
    m_cpu_us = m_random(5) == 0 ? 0 : m_random(200);
    g_video_load = m_random(5) == 0 ? 0.0 : m_random(150) / 100.0;
    m_draws_per_frame = 1 + m_random(m_random.Chance(30) ? 200 : 40);
    m_vertices = 3 + m_random(m_random.Chance(30) ? 250 : 40);
    // Many games don't use tokens.
    m_tokens_in_draws = (m_kind != Kind::MidRetrace && m_kind != Kind::MidRewriting &&
                         m_kind != Kind::Breakpoint) ||
                        m_random.Chance(30);
    m_stats.needs_no_mid_waits = m_kind == Kind::MidRetrace && !m_tokens_in_draws;
    m_waits_in_frame = m_random.Chance(30);
    m_handles_breakpoint_late = m_random.Chance(30);
    m_has_surprises = m_kind == Kind::Breakpoint && !m_tokens_in_draws && m_random.Chance(20);
    m_stats.has_plain_breakpoints =
        m_kind == Kind::Breakpoint && !m_tokens_in_draws && !m_waits_in_frame && !m_has_surprises;
    if (m_kind != Kind::TwoFifos)
      SetFormat();
  }

  void Run(u32 frames)
  {
    for (u32 frame = 0; frame < frames && g_errors == 0; ++frame)
    {
      Frame();
      ++g_progress;
      ++m_stats.frames;
      if (m_random(100) == 0)
      {
        m_cpu_us = m_random(5) == 0 ? 0 : m_random(200);
        g_video_load = m_random(5) == 0 ? 0.0 : m_random(150) / 100.0;
      }
      if (g_issued.load() > MAX_DRAWS - 2000)
        break;
    }
    if (g_errors == 0 && m_random.Chance(70))
      Finish();
  }

  Stats m_stats;

private:
  static constexpr s64 FIELD = 486000000 / 60;
  static constexpr u32 FIFO_BASE = 0x100000, LIST_BASE = 0x200000, COPY_BASE = 0x300000;
  static constexpr u32 NUM_LISTS = 6, LIST_SIZE = 0x1000;
  static inline CoreTiming::EventType* s_vi_event = nullptr;

  // ---- The CPU ----

  // As MMU.cpp does before each access to a hardware register.
  void W16(u32 a, u32 v)
  {
    m_pipe.LeaveFifo();
    m_mmio.Write<u16>(m_system, a, static_cast<u16>(v));
  }
  void W32(u32 a, u32 v)
  {
    m_pipe.LeaveFifo();
    m_mmio.Write<u32>(m_system, a, v);
  }
  u16 R16(u32 a)
  {
    m_pipe.FastCheckGatherPipe();
    return m_mmio.Read<u16>(m_system, a);
  }
  u32 R32(u32 a)
  {
    m_pipe.FastCheckGatherPipe();
    return m_mmio.Read<u32>(m_system, a);
  }

  void Work(u32 cycles)
  {
    m_ppc.downcount -= static_cast<int>(cycles);
    if (m_ppc.downcount <= 0)
      m_timing.Advance();
    Interrupts();
  }

  // The GPU has stopped where the game wanted it to, after everything before that.
  void OnBreakpoint()
  {
    ++m_breakpoint_interrupts;
    if (m_breakpoint_interrupts != m_stats.breakpoints)
      Error("breakpoint interrupts", m_breakpoint_interrupts, u32(m_stats.breakpoints));
    m_is_breakpoint_early = m_system.GetCommandProcessor().IsBreakpointEarly();
    // Unless the token has come while the game was here for another reason.
    const bool has_token = R32(PI) & CAUSE_TOKEN;
    if (!has_token && !(m_has_surprises && m_is_breakpoint_early) &&
        static_cast<s16>(m_token_seen - m_breakpoint_token) < 0)
    {
      Error("breakpoint before a token", m_token_seen, m_breakpoint_token);
    }
    if (m_is_breakpoint_early)
      ++m_stats.early_breakpoints;
    else if (g_seen.load(std::memory_order_acquire) < m_breakpoint_draws)
      Error("draws left at the breakpoint", g_seen, m_breakpoint_draws);
    const u32 read_pointer = ReadPair(0x38);
    if (read_pointer != m_breakpoint)
      Error("read pointer at the breakpoint", read_pointer, m_breakpoint);
    if (R16(CP) & 4)
    {
      if (ReadPair(0x30) != 0)
        Error("the GPU is idle at the breakpoint, but has something to read");
    }
    m_known_position = m_breakpoint_position;
    LookAtFifo();
    m_control &= ~0x20u;
    W16(CP + 2, m_control);
    if (m_handles_breakpoint_late)
      m_is_at_breakpoint = true;
    else
      LeaveBreakpoint();
  }

  void LeaveBreakpoint()
  {
    m_is_at_breakpoint = false;
    m_control &= ~2u;
    W16(CP + 2, m_control);
  }

  // The OS has nothing to run: its idle loop, which Dolphin notices.
  void Idle()
  {
    if (m_is_at_breakpoint && m_random.Chance(50))
      LeaveBreakpoint();
    if (g_alerts != 0 && m_kind == Kind::MidRewriting)
      throw GaveUp{};
    ++m_stats.idles;
    m_timing.Idle();
    m_wait_position = m_system.GetCommandProcessor().GetWritePosition();
    m_timing.Advance();
    Interrupts();
  }

  void Interrupts()
  {
    while (!m_in_interrupt && (m_ppc.Exceptions & EXCEPTION_EXTERNAL_INT))
    {
      m_in_interrupt = true;
      const u32 cause = R32(PI) & R32(PI + 4);
      if (cause & CAUSE_VI)
      {
        m_system.GetProcessorInterface().SetInterrupt(CAUSE_VI, false);
        ++m_retraces;
      }
      if (cause & CAUSE_TOKEN)
      {
        const u16 token = R16(PE + 0x0E);
        W16(PE + 0x0A, 3 | 4);
        if (static_cast<s16>(token - m_token_seen) >= 0)
          m_token_seen = token;
        else if (m_has_surprises)
          ++m_stats.late_tokens;
        else
          Error("token goes back", token, m_token_seen);
      }
      if (cause & CAUSE_FINISH)
      {
        W16(PE + 0x0A, 3 | 8);
        ++m_finish_interrupts;
        m_known_position = m_finish_position;
        if (m_breakpoint_interrupts != m_stats.breakpoints)
          Error("finish before the breakpoint");
        if (m_is_breakpoint_early && !m_has_surprises &&
            static_cast<s16>(m_token_seen - m_interrupt_token) < 0)
        {
          Error("finish before a token", m_token_seen, m_interrupt_token);
        }
        if (m_finish_interrupts != m_finishes)
          Error("finish interrupt without a finish", m_finish_interrupts, m_finishes);
      }
      if (cause & CAUSE_CP)
      {
        const u16 status = R16(CP);
        if ((m_control & 0x20) && (status & 0x10))
          OnBreakpoint();
        else if ((m_control & 4) && (status & 1))
        {
          // Overflow: the thread that draws is suspended until the FIFO is nearly empty.
          m_suspended = true;
          ++m_stats.suspends;
          m_control = (m_control & ~4) | 8;
          W16(CP + 2, m_control);
          W16(CP + 4, 1);
        }
        else if ((m_control & 8) && (status & 2))
        {
          m_suspended = false;
          W16(CP + 4, 3);
          m_control = (m_control & ~8) | 4;
          W16(CP + 2, m_control);
        }
      }
      m_in_interrupt = false;
      m_ppc.downcount -= 300;
      if (m_ppc.downcount <= 0)
        m_timing.Advance();
    }
  }

  // ---- The FIFO ----

  void Split(u32 a, u32 v)
  {
    W16(CP + a, v & 0xFFFF);
    W16(CP + a + 2, v >> 16);
  }

  // Again if it has changed in the meantime.
  u32 ReadPair(u32 a)
  {
    u32 high = R16(CP + a + 2);
    while (true)
    {
      const u32 last_high = high;
      const u32 low = R16(CP + a);
      high = R16(CP + a + 2);
      if (high == last_high)
        return high << 16 | low;
    }
  }

  // What the FIFO's registers show has to fit what the game knows of already. The game only has to
  // wait for that if it may have been waiting for the GPU before.
  void LookAtFifo()
  {
    const u32 waits = CountWaits(FrameSkip::CpuWait::Register);
    const u32 write_pointer = ReadPair(0x34);
    const u32 position = m_system.GetCommandProcessor().GetWritePosition();
    const u32 distance = ReadPair(0x30);
    const u32 read_pointer = ReadPair(0x38);
    if (distance > position - m_known_position)
      Error("FIFO distance", distance, position - m_known_position);
    // The GPU goes on in the meantime.
    const u32 bytes_left =
        write_pointer - read_pointer + (write_pointer < read_pointer ? m_fifo_size : 0);
    if (bytes_left > distance)
      Error("FIFO read pointer goes back", bytes_left, distance);
    if (position != m_wait_position && CountWaits(FrameSkip::CpuWait::Register) != waits)
      Error("waited at a register");
  }

  // The GPU stops after everything that the game has sent so far (GXEnableBreakPt).
  void SetBreakpoint()
  {
    Flush();
    LookAtFifo();
    m_breakpoint = ReadPair(0x34);
    m_breakpoint_position = m_system.GetCommandProcessor().GetWritePosition();
    m_breakpoint_token = m_interrupt_token;
    m_breakpoint_draws = g_issued.load();
    ++m_stats.breakpoints;
    W16(CP + 2, m_control & ~1u);
    Split(0x3C, m_breakpoint);
    m_control |= 0x22;
    W16(CP + 2, m_control & ~1u);
    W16(CP + 2, m_control);
  }

  u32 FifoBase(u32 i) const { return FIFO_BASE + i * 0x80000; }

  void AttachCpu(u32 i)
  {
    W32(PI + 0x0C, FifoBase(i));
    W32(PI + 0x10, FifoBase(i) + m_fifo_size - 32);
    W32(PI + 0x14, FifoBase(i));
  }

  // The GPU gets what is in a FIFO up to `write_pointer`.
  void AttachGpu(u32 i, u32 write_pointer, bool link)
  {
    m_control = 0;
    W16(CP + 2, 0);
    W16(CP + 4, 3);
    Split(0x20, FifoBase(i));
    Split(0x24, FifoBase(i) + m_fifo_size - 32);
    Split(0x28, m_fifo_size - 0x4000);
    Split(0x2C, (m_fifo_size / 2) & ~31u);
    Split(0x30, write_pointer - FifoBase(i));
    Split(0x34, write_pointer);
    Split(0x38, FifoBase(i));
    m_control = 1 | (link ? 0x10 | 4 : 0);
    W16(CP + 2, m_control);
  }

  void SetUpFifos()
  {
    AttachCpu(0);
    if (m_kind != Kind::TwoFifos)
      AttachGpu(0, FifoBase(0), true);
  }

  // Sends bytes through the gather pipe, like the interpreter or like a block of the JIT does.
  void Send(const std::vector<u8>& data)
  {
    size_t i = 0;
    while (i < data.size())
    {
      const size_t block =
          std::min<size_t>(data.size() - i, 1 + m_random(m_random.Chance(50) ? 8 : 200));
      const bool fast = m_random.Chance(80);
      for (const size_t end = i + block; i < end;)
      {
        if (i + 4 <= end)
        {
          const u32 v = Common::swap32(&data[i]);
          fast ? m_pipe.FastWrite32(v) : m_pipe.Write32(v);
          i += 4;
        }
        else
        {
          fast ? m_pipe.FastWrite8(data[i]) : m_pipe.Write8(data[i]);
          ++i;
        }
      }
      if (fast && static_cast<u32>(m_ppc.gather_pipe_ptr - m_ppc.gather_pipe_base_ptr) >=
                      GPFifo::GATHER_PIPE_BATCH_SIZE)
      {
        m_pipe.FastCheckGatherPipe();
      }
      Work(static_cast<u32>(block));
      while (m_suspended)
        Idle();
    }
  }

  static void Add8(std::vector<u8>* out, u32 v) { out->push_back(static_cast<u8>(v)); }
  static void Add16(std::vector<u8>* out, u32 v)
  {
    Add8(out, v >> 8);
    Add8(out, v);
  }
  static void Add32(std::vector<u8>* out, u32 v)
  {
    Add16(out, v >> 16);
    Add16(out, v);
  }
  static void AddBP(std::vector<u8>* out, u32 reg, u32 v)
  {
    Add8(out, 0x61);
    Add32(out, reg << 24 | (v & 0xFFFFFF));
  }

  void Flush() { Send(std::vector<u8>(32, 0)); }

  void SetFormat()
  {
    std::vector<u8> c;
    const auto cp = [&c](u32 reg, u32 v) {
      Add8(&c, 0x08);
      Add8(&c, reg);
      Add32(&c, v);
    };
    cp(0x50, 0x200);
    cp(0x60, 0);
    cp(0x70, 1 | 4 << 1);
    cp(0x80, 0);
    cp(0x90, 0);
    AddBP(&c, 0xFE, 0xFFFFFF);
    Send(c);
  }

  // ---- Drawing ----

  void AddDraw(std::vector<u8>* out, u32 serial)
  {
    const u32 count = 1 + Mix(serial, 9) % m_vertices;
    Add8(out, 0x80);
    Add16(out, count);
    Add32(out, serial);
    for (u32 i = 1; i < count * 3; ++i)
      Add32(out, Mix(serial, i));
  }

  void Expect(u32 serial)
  {
    const u32 issued = g_issued.load(std::memory_order_relaxed);
    g_expected[issued] = serial;
    g_issued.store(issued + 1, std::memory_order_release);
    m_last_serial = serial;
  }

  u32 ListAddress(u32 list) const
  {
    const u32 buffer = m_kind == Kind::Rewriting ? 0 : m_frame & 1;
    return LIST_BASE + (buffer * NUM_LISTS + list) * LIST_SIZE;
  }

  // The frame's display lists, in one of two sets.
  void WriteLists()
  {
    for (u32 list = 0; list < NUM_LISTS; ++list)
    {
      std::vector<u8> data;
      m_list_serials[list].clear();
      while (true)
      {
        const u32 serial = 0x80000000u | m_next_serial;
        std::vector<u8> draw;
        AddDraw(&draw, serial);
        if (data.size() + draw.size() > LIST_SIZE || m_list_serials[list].size() >= 4)
          break;
        ++m_next_serial;
        data.insert(data.end(), draw.begin(), draw.end());
        m_list_serials[list].push_back(serial);
      }
      data.resize((data.size() + 31) & ~31u);
      m_list_size[list] = static_cast<u32>(data.size());
      if (m_kind == Kind::Rewriting && m_random.Chance(50))
        std::memset(g_ram + ListAddress(list), m_random.Chance(50) ? 0xCC : 0x00, LIST_SIZE);
      std::memcpy(g_ram + ListAddress(list), data.data(), data.size());
      // As real games do, it writes them back from the CPU's cache.
      MemoryChanges::OnWritten(ListAddress(list), LIST_SIZE);
    }
  }

  void CallList(u32 list)
  {
    for (const u32 serial : m_list_serials[list])
      Expect(serial);
    std::vector<u8> c;
    Add8(&c, 0x40);
    Add32(&c, ListAddress(list));
    Add32(&c, m_list_size[list]);
    Send(c);
  }

  void Draws()
  {
    const u32 draws = 1 + m_random(m_draws_per_frame);
    for (u32 i = 0; i < draws; ++i)
    {
      if (m_random(6) == 0)
      {
        CallList(m_random(NUM_LISTS));
      }
      else
      {
        const u32 serial = m_next_serial++ & 0x7FFFFFFF;
        Expect(serial);
        std::vector<u8> c;
        if (m_random(4) == 0)
          AddBP(&c, BPMEM_TEV_COLOR_RA, m_random());
        AddDraw(&c, serial);
        Send(c);
      }
      if (m_cpu_us != 0 && m_random(draws) < 4)
        Spin(m_random(m_cpu_us + 1) / 4.0);
      if (m_tokens_in_draws && m_random(10) == 0)
        SetToken(m_random.Chance(50));
      if (m_random(200) == 0)
        CheckStatus(false);
    }
  }

  void SetToken(bool interrupt)
  {
    ++m_token;
    std::vector<u8> c;
    if (interrupt)
    {
      m_interrupt_token = m_token;
      AddBP(&c, BPMEM_PE_TOKEN_INT_ID, m_token);
    }
    AddBP(&c, BPMEM_PE_TOKEN_ID, m_token);
    m_token_draws = g_issued.load();
    Send(c);
  }

  void SetDrawDone()
  {
    std::vector<u8> c;
    AddBP(&c, BPMEM_SETDRAWDONE, 2);
    if (m_finishes != m_finish_interrupts)
      Error("test: two finishes at once");
    ++m_finishes;
    ++m_stats.finishes;
    m_finish_draws.push_back(g_issued.load());
    m_finish_token = m_token;
    Send(c);
    // The command may still be in the gather pipe, or in its last burst.
    m_finish_position = m_system.GetCommandProcessor().GetWritePosition();
    Flush();
  }

  void WaitDrawDone()
  {
    while (m_finish_interrupts != m_finishes)
    {
      ++m_stats.waits;
      Idle();
    }
    if (g_seen.load(std::memory_order_acquire) < m_finish_draws.back())
      ++m_stats.ahead;
    if (g_check_order && m_finish_draws.size() >= 2)
    {
      const u32 seen = g_seen.load(std::memory_order_acquire);
      if (seen < m_finish_draws[m_finish_draws.size() - 2])
        Error("more than one frame ahead", seen, m_finish_draws[m_finish_draws.size() - 2]);
    }
    while (m_finish_draws.size() > 4)
      m_finish_draws.pop_front();
  }

  void ShowPicture()
  {
    std::vector<u8> c;
    AddBP(&c, BPMEM_EFB_TL, 0);
    AddBP(&c, BPMEM_EFB_WH, 639 | 447 << 10);
    AddBP(&c, BPMEM_EFB_ADDR, (0x3C0000 + (m_frame & 1) * 0x1000) >> 5);
    AddBP(&c, BPMEM_EFB_STRIDE, 40);
    AddBP(&c, BPMEM_TRIGGER_EFB_COPY, 0x4003);
    Send(c);
    Flush();
  }

  // The same in the middle of a frame.
  void WaitForRetraceInFrame()
  {
    Flush();
    const u32 issued = g_issued.load();
    if (g_seen.load() < issued)
      ++m_stats.mid_busy;
    WaitForRetrace();
    if (g_seen.load(std::memory_order_acquire) < issued)
      ++m_stats.mid_ahead;
  }

  void WaitForToken()
  {
    const u16 token = m_token;
    const u32 retraces = m_retraces;
    while (m_token_seen != token)
      Idle();
    m_stats.fields_lost += m_retraces - retraces;
    if (g_check_order && g_seen < m_token_draws)
      Error("draws left after the token", g_seen, m_token_draws);
  }

  void WaitForRetrace()
  {
    const u32 start = m_retraces;
    const u32 fields = m_random(20) == 0 ? 1 + m_random(6) : 1;
    while (m_retraces - start < fields)
      Idle();
  }

  // The game looks at the FIFO's status, and waits until everything has been read. The read pointer
  // only gets to the end if the last command is complete.
  void CheckStatus(bool flushed = true)
  {
    u32 tries = 0;
    while ((R16(CP) & 0x0C) != 0x0C)
    {
      m_wait_position = m_system.GetCommandProcessor().GetWritePosition();
      Work(200);
      if (m_is_at_breakpoint)
        LeaveBreakpoint();
      if (++tries == 50000000)
      {
        Error("the FIFO never gets empty");
        break;
      }
    }
    if (flushed && m_random.Chance(50) && g_errors == 0)
    {
      const u32 distance = R16(CP + 0x30) | R16(CP + 0x32) << 16;
      if (distance != 0)
        Error("FIFO distance after it was empty", distance);
    }
  }

  void CheckToken()
  {
    const u16 token = R16(PE + 0x0E);
    if (token != m_finish_token)
      Error("token register after the finish", token, m_finish_token);
  }

  void Logic()
  {
    // Emulated time passes as well.
    for (u32 n = m_random(20); n != 0; --n)
      Work(m_random(60000));
    if (m_cpu_us != 0)
      Spin(m_random(m_cpu_us + 1));
  }

  void Finish()
  {
    if (m_kind == Kind::TwoFifos)
      return;
    if (m_finishes != 0)
      WaitDrawDone();
    SetDrawDone();
    WaitDrawDone();
    CheckStatus();
    if (g_check_order && g_seen != g_issued)
      Error("draws left at the end", g_seen, g_issued);
    if (m_finish_interrupts != m_finishes)
      Error("finishes at the end", m_finish_interrupts, m_finishes);
  }

  // ---- Frames ----

  void Frame()
  {
    ++m_frame;
    switch (m_kind)
    {
    case Kind::DrawDone:
    case Kind::Skipping:
    case Kind::Rewriting:
      Logic();
      WriteLists();
      Draws();
      if (m_random(3) == 0)
        ShowPicture();
      SetDrawDone();
      WaitDrawDone();
      if (m_random(6) == 0)
        CheckToken();
      if (m_random(3) == 0)
        ShowPicture();
      if (m_random(30) == 0)
        CheckStatus();
      if (m_random(40) == 0)
        ResetFifo();
      WaitForRetrace();
      break;

    case Kind::SetDrawDone:
    case Kind::NoRetrace:
      Logic();
      WriteLists();
      if (m_finishes != 0)
        WaitDrawDone();
      Draws();
      ShowPicture();
      SetDrawDone();
      if (m_kind == Kind::SetDrawDone || m_random.Chance(80))
        WaitForRetrace();
      break;

    case Kind::MidRetrace:
    case Kind::MidRewriting:
      Logic();
      WriteLists();
      Draws();
      WaitForRetraceInFrame();
      if (m_kind == Kind::MidRewriting)
        WriteLists();
      Draws();
      ShowPicture();
      SetDrawDone();
      WaitDrawDone();
      if (m_random.Chance(50))
        WaitForRetrace();
      break;

    case Kind::LateWait:
    {
      Logic();
      WriteLists();
      Draws();
      ShowPicture();
      SetDrawDone();
      // Enough to hide the end of the frame from a look at the last commands.
      Send(std::vector<u8>(1056 + 32 * m_random(200), 0));
      const u32 retraces = m_retraces;
      WaitDrawDone();
      m_stats.fields_lost += m_retraces - retraces;
      WaitForRetrace();
      break;
    }

    case Kind::LateToken:
      Logic();
      WriteLists();
      Draws();
      SetToken(true);
      Flush();
      WaitForToken();
      Draws();
      ShowPicture();
      SetDrawDone();
      WaitDrawDone();
      WaitForRetrace();
      break;

    case Kind::Breakpoint:
      Logic();
      WriteLists();
      if (m_random(4) == 0)
        LookAtFifo();
      // If there is only one now and then, the game gets to know of it too late.
      if (m_tokens_in_draws || (m_has_surprises && m_random(20) == 0))
        SetToken(true);
      Draws();
      if (m_waits_in_frame && m_random(10) == 0)
        WaitForRetraceInFrame();
      if (m_random.Chance(80))
        SetToken(true);
      SetBreakpoint();
      if (m_random.Chance(80))
        SetToken(true);
      if (m_waits_in_frame && m_random(10) == 0)
        WaitForRetraceInFrame();
      if (m_random.Chance(80))
        Draws();
      if (m_random(3) == 0)
        SetToken(true);
      ShowPicture();
      Logic();
      if (m_random(4) == 0)
        LookAtFifo();
      SetDrawDone();
      WaitDrawDone();
      if (m_random(4) == 0)
        LookAtFifo();
      if (m_random(30) == 0)
        CheckStatus();
      if (m_random(40) == 0)
        ResetFifo();
      if (m_random.Chance(70))
        WaitForRetrace();
      break;

    case Kind::Token:
    {
      Logic();
      WriteLists();
      Draws();
      ShowPicture();
      SetToken(true);
      Flush();
      WaitForToken();
      WaitForRetrace();
      break;
    }

    case Kind::Poll:
      Logic();
      WriteLists();
      Draws();
      ShowPicture();
      CheckStatus();
      if (g_seen != g_issued)
        Error("draws left in an empty FIFO", g_seen, g_issued);
      if (m_random.Chance(30))
      {
        SetDrawDone();
        WaitDrawDone();
      }
      WaitForRetrace();
      break;

    case Kind::TwoFifos:
      FrameWithTwoFifos();
      break;

    case Kind::Copies:
      FrameWithCopies();
      break;

    case Kind::COUNT:
      break;
    }
  }

  // Starts the FIFO again at its beginning, once the GPU is done with everything (GXAbortFrame,
  // GXSetGPFifo).
  void ResetFifo()
  {
    Flush();
    AttachCpu(0);
    AttachGpu(0, FifoBase(0), true);
    m_known_position = m_system.GetCommandProcessor().GetWritePosition();
  }

  void FrameWithTwoFifos()
  {
    const u32 cpu = m_frame & 1;
    AttachCpu(cpu);
    if (m_frame == 1)
      SetFormat();
    Logic();
    WriteLists();
    // This FIFO has to take all of it.
    const u32 draws = m_draws_per_frame;
    m_draws_per_frame = std::min(draws, (m_fifo_size - 0x1000) / (m_vertices * 12 + 64) / 2 + 1);
    const u16 token = m_token;
    Draws();
    m_draws_per_frame = draws;
    ShowPicture();

    // The GPU may still be reading the other one.
    if (m_finishes != 0)
      WaitDrawDone();
    if (g_seen > g_issued)
      Error("too many draws");
    std::vector<u8> c;
    AddBP(&c, BPMEM_SETDRAWDONE, 2);
    ++m_finishes;
    ++m_stats.finishes;
    m_finish_draws.push_back(g_issued.load());
    Send(c);
    Flush();
    Send(std::vector<u8>(32 * (1 + m_random(3)), 0));
    m_pipe.FastCheckGatherPipe();
    const u32 write_pointer = R32(PI + 0x14) & 0x1FFFFFE0;
    AttachGpu(cpu, write_pointer, false);
    if (m_random.Chance(50))
      WaitForRetrace();
    static_cast<void>(token);
  }

  void FrameWithCopies()
  {
    // Some frames in a row copy to RAM, then some don't.
    if (m_phase_left == 0)
    {
      m_copying = !m_copying;
      m_phase_left = 2 + m_random(30);
      m_phase_frame = 0;
    }
    --m_phase_left;
    ++m_phase_frame;

    Logic();
    WriteLists();
    Draws();
    const u32 address = COPY_BASE;
    u32 expected = 0;
    if (m_copying)
    {
      std::vector<u8> c;
      AddBP(&c, BPMEM_EFB_TL, 0);
      AddBP(&c, BPMEM_EFB_WH, 63 | 63 << 10);
      AddBP(&c, BPMEM_EFB_ADDR, address >> 5);
      AddBP(&c, BPMEM_EFB_STRIDE, 4);
      AddBP(&c, BPMEM_TRIGGER_EFB_COPY, 0x0040);
      expected = m_last_serial;
      Send(c);
      Draws();
    }
    ShowPicture();
    SetDrawDone();
    WaitDrawDone();
    // The first copy may come too late.
    if (m_copying && m_phase_frame >= 2)
    {
      u32 value;
      std::memcpy(&value, g_ram + address + 4 * m_random(64), 4);
      if (Common::swap32(value) != expected)
        Error("copy in RAM", Common::swap32(value), expected);
      // The game uses this memory for something else now.
      const u8 pattern = static_cast<u8>(m_random());
      std::memset(g_ram + address, pattern, 256);
      Logic();
      WaitForRetrace();
      for (u32 i = 0; i < 256; ++i)
      {
        if (g_ram[address + i] != pattern)
        {
          Error("a copy has overwritten the game's data", m_phase_frame, m_phase_left);
          break;
        }
      }
    }
    else
    {
      WaitForRetrace();
    }
  }

  Core::System& m_system;
  CoreTiming::CoreTimingManager& m_timing;
  PowerPC::PowerPCState& m_ppc;
  GPFifo::GPFifoManager& m_pipe;
  MMIO::Mapping m_mmio;
  Random& m_random;
  const Kind m_kind;
  CoreTiming::EventType* m_vi_event = nullptr;

  u32 m_fifo_size = 0;
  u32 m_cpu_us = 0;
  u32 m_draws_per_frame = 0;
  u32 m_vertices = 0;
  bool m_tokens_in_draws = true;

  bool m_in_interrupt = false;
  bool m_suspended = false;
  u32 m_control = 0;
  u32 m_retraces = 0;
  u16 m_token = 0, m_token_seen = 0, m_finish_token = 0;
  u32 m_token_draws = 0;
  u32 m_finishes = 0, m_finish_interrupts = 0;
  std::deque<u32> m_finish_draws;

  // Places in the FIFO, by the number of bytes that the game had sent: the GPU has got to the first
  // one for all that the game knows.
  u32 m_known_position = 0, m_finish_position = 0, m_breakpoint_position = 0;
  u32 m_wait_position = 0;  // where the game last waited for something
  u32 m_breakpoint = 0, m_breakpoint_interrupts = 0, m_breakpoint_draws = 0;
  u16 m_breakpoint_token = 0, m_interrupt_token = 0;
  bool m_is_at_breakpoint = false, m_handles_breakpoint_late = false;
  bool m_is_breakpoint_early = false, m_waits_in_frame = false, m_has_surprises = false;

  u32 m_frame = 0;
  u32 m_next_serial = 1;
  u32 m_last_serial = 0;
  std::array<std::vector<u32>, NUM_LISTS> m_list_serials;
  std::array<u32, NUM_LISTS> m_list_size{};

  bool m_copying = true;
  u32 m_phase_left = 0, m_phase_frame = 0;
};

// Says where it hangs, if it does.
void Watch(Core::System& system, std::atomic<bool>* stop)
{
  u64 last = ~0ull;
  u32 same = 0;
  while (!stop->load())
  {
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    const u64 now = g_progress.load();
    same = now == last ? same + 1 : 0;
    last = now;
    if (same < 60)
      continue;
    const auto& fifo = system.GetCommandProcessor().GetFifo();
    const auto& cp = system.GetCommandProcessor();
    printf("  interrupt set %d waiting %d, low %d hi int %d low int %d, state %d, PI cause %x mask "
           "%x, exceptions %x, finish pending %d signal %d raised %d\n",
           int(cp.m_interrupt_set.IsSet()), int(cp.m_interrupt_waiting.IsSet()),
           int(fifo.bFF_LoWatermark.load()), int(fifo.bFF_HiWatermarkInt.load()),
           int(fifo.bFF_LoWatermarkInt.load()),
           system.GetFifo().m_gpu_mainloop.m_running_state.load(),
           system.GetProcessorInterface().m_interrupt_cause,
           system.GetProcessorInterface().m_interrupt_mask, system.GetPPCState().Exceptions,
           int(system.GetPixelEngine().m_finish_interrupt_pending),
           int(system.GetPixelEngine().m_signal_finish_interrupt),
           int(system.GetPixelEngine().m_event_raised));
    printf("HANGS (%s): distance %x read %x write %x enable %d hi %d early %x done %d issued %u "
           "seen %u in step %d\n",
           g_what.c_str(), fifo.CPReadWriteDistance.load(), fifo.CPReadPointer.load(),
           fifo.CPWritePointer.load(), int(fifo.bFF_GPReadEnable.load()),
           int(fifo.bFF_HiWatermark.load()), system.GetPixelEngine().GetEarlyFinish(),
           int(system.GetFifo().m_gpu_mainloop.IsDone()), g_issued.load(), g_seen.load(),
           int(system.GetFifo().m_stay_in_step.load()));
    fflush(stdout);
    if (getenv("WAIT"))
      std::this_thread::sleep_for(std::chrono::hours(1));
    _exit(3);
  }
}
}  // namespace

int main(int argc, char** argv)
{
  const u32 seed = argc > 1 ? atoi(argv[1]) : 1, runs = argc > 2 ? atoi(argv[2]) : 20;
  const u32 frames = argc > 3 ? atoi(argv[3]) : 500;
  const char* const ahead = getenv("AHEAD");
  const char* const mid_frame = getenv("MIDFRAME");
  const bool show = getenv("SHOW") != nullptr;
  const char* const only_kind = getenv("KIND");
  auto& system = Core::System::GetInstance();
  Core::DeclareAsCPUThread();
  system.Initialize();
  DirectDraw::s_draw = OnDraws;
  FrameSkip::s_present_efb = OnPicture;
  FrameSkip::s_gpu_renderer = true;
  bpmem.bpMask = 0xFFFFFF;  // As in BPInit().

  std::atomic<bool> stop_watching{false};
  std::thread watcher(Watch, std::ref(system), &stop_watching);
  std::map<std::string, Stats> totals;
  std::map<std::string, double> times;
  u32 rewritten = 0, in_step = 0, failed = 0;
  const char* const only_run = getenv("RUN");
  for (u32 run = 0; run < runs; ++run)
  {
    if (only_run && run != u32(atoi(only_run)))
      continue;
    Random random(seed * 100003 + run);
    const Kind kind = only_kind ? Kind(atoi(only_kind)) : Kind(random(u32(Kind::COUNT)));
    g_what = std::string(KIND_NAMES[u32(kind)]) + " run " + std::to_string(run);
    g_issued = g_seen = 0;
    g_errors = g_mismatches = g_pictures = 0;
    g_alerts = 0;
    const bool changes_data =
        kind == Kind::Rewriting || kind == Kind::NoRetrace || kind == Kind::MidRewriting;
    g_check_order = kind != Kind::Skipping && !changes_data;
    FrameSkip::s_skipping = false;
    FrameSkip::s_auto_skip = {};
    FrameSkip::s_max_skip = kind == Kind::Skipping ? 1 + random(4) : 0;

    auto& fifo = system.GetFifo();
    system.GetCoreTiming().Init();
    fifo.Init();
    fifo.Prepare();
    fifo.m_config_game_ahead = !ahead || atoi(ahead) != 0;
    fifo.m_wait_in_mid_frame = mid_frame && atoi(mid_frame) == 0;
    std::thread video([&fifo] { fifo.RunGpuLoop(); });
    fifo.EmulatorState(true);

    const u32 mid_waits_before = CountWaits(FrameSkip::CpuWait::MidFrame);
    const u32 register_waits_before = CountWaits(FrameSkip::CpuWait::Register);
    const u32 breakpoint_waits_before = CountWaits(FrameSkip::CpuWait::Breakpoint);
    const auto start = Clock::now();
    Stats stats;
    {
      auto game = std::make_unique<Game>(system, random, kind);
      try
      {
        game->Run(1 + random(frames));
      }
      catch (const GaveUp&)
      {
        printf("%s gave up\n", g_what.c_str());
      }
      stats = game->m_stats;
    }
    const double seconds = std::chrono::duration<double>(Clock::now() - start).count();
    fifo.ExitGpuLoop();
    video.join();
    fifo.Shutdown();
    system.GetCoreTiming().Shutdown();

    stats.mid_waits = CountWaits(FrameSkip::CpuWait::MidFrame) - mid_waits_before;
    stats.register_waits = CountWaits(FrameSkip::CpuWait::Register) - register_waits_before;
    stats.breakpoint_waits = CountWaits(FrameSkip::CpuWait::Breakpoint) - breakpoint_waits_before;
    if (show)
    {
      printf(
          "%s: %llu frames, waited for the GPU in the middle %llu times, %llu fields passed while "
          "it waited, %llu overflows\n",
          g_what.c_str(), stats.frames, stats.mid_waits, stats.fields_lost, stats.suspends);
      if (stats.breakpoints != 0)
      {
        printf("  %llu breakpoints%s, %llu of them early, waits: %llu for the breakpoint, %llu at "
               "a register, %llu tokens too late\n",
               stats.breakpoints, stats.has_plain_breakpoints ? "" : " after other tokens",
               stats.early_breakpoints, stats.breakpoint_waits, stats.register_waits,
               stats.late_tokens);
      }
    }
    // Where games go on too often or not often enough. The computer that runs this can be busy,
    // too, so these limits are far from what is usual.
    if (stats.suspends == 0 && !ahead && !mid_frame)
    {
      if (stats.needs_no_mid_waits && stats.mid_waits > stats.frames / 2 + 100)
        Error("waited in the middle of its frames", u32(stats.mid_waits), u32(stats.frames));
      if (kind == Kind::LateWait && stats.fields_lost > stats.frames / 2 + 50)
        Error("time passed for a game that waited", u32(stats.fields_lost), u32(stats.frames));
    }

    if (changes_data)
    {
      printf("%s: %u wrong draws of %u, %llu frames, ahead of %llu, noticed %u times, pause %u, "
             "lists broken %d, %u alerts\n",
             g_what.c_str(), g_mismatches.load(), g_issued.load(), stats.frames, stats.ahead,
             fifo.m_changed_frames + fifo.m_mid_frame_mistakes, fifo.m_pause,
             fifo.m_stay_in_step + fifo.m_wait_in_mid_frame, g_alerts.load());
      rewritten += g_mismatches;
      in_step += fifo.m_changed_frames + fifo.m_mid_frame_mistakes;
    }
    else if (g_errors != 0 || g_mismatches != 0 || g_alerts != 0)
    {
      ++failed;
      printf("%s: %u errors, %u mismatches, %u alerts\n", g_what.c_str(), g_errors.load(),
             g_mismatches.load(), g_alerts.load());
    }
    Stats& total = totals[KIND_NAMES[u32(kind)]];
    total.frames += stats.frames;
    total.ahead += stats.ahead;
    total.waits += stats.waits;
    total.idles += stats.idles;
    total.finishes += stats.finishes;
    total.suspends += stats.suspends;
    total.mid_busy += stats.mid_busy;
    total.mid_ahead += stats.mid_ahead;
    total.mid_waits += stats.mid_waits;
    total.fields_lost += stats.fields_lost;
    total.breakpoints += stats.breakpoints;
    total.early_breakpoints += stats.early_breakpoints;
    total.breakpoint_waits += stats.breakpoint_waits;
    total.register_waits += stats.register_waits;
    total.late_tokens += stats.late_tokens;
    times[KIND_NAMES[u32(kind)]] += seconds;
    ++g_progress;
  }
  stop_watching = true;
  watcher.join();
  for (const auto& [name, s] : totals)
  {
    printf("%-12s %7llu frames, ahead after %6llu of %6llu finishes, %7llu idles, %5llu overflows, "
           "%.3f ms a frame\n",
           name.c_str(), s.frames, s.ahead, s.finishes, s.idles, s.suspends,
           times[name] * 1000 / std::max<u64>(s.frames, 1));
    if (s.mid_waits != 0)
      printf("             waited for the GPU in the middle %llu times\n", s.mid_waits);
    if (s.mid_busy != 0)
    {
      printf(
          "             GPU busy at %llu waits for a field in mid-frame, and after %llu of them\n",
          s.mid_busy, s.mid_ahead);
    }
    if (s.fields_lost != 0)
      printf("             %llu fields passed while it waited for the GPU\n", s.fields_lost);
    if (s.register_waits != 0)
      printf("             waited for the GPU at a register %llu times\n", s.register_waits);
    if (s.breakpoints != 0)
    {
      printf("             %llu breakpoints, %llu of them early, waited for %llu, %llu tokens too "
             "late\n",
             s.breakpoints, s.early_breakpoints, s.breakpoint_waits, s.late_tokens);
    }
  }
  printf("games that change data too early: %u wrong draws, noticed %u times\n", rewritten,
         in_step);
  printf("%u of %u runs failed\n", failed, runs);
  return failed != 0;
}
