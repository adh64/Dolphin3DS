// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Runs Dolphin's timed events (video interface, audio DMA, music from the disc, processor
// interface) with random register accesses at random times and prints what happened when. Built
// once with the original files and once with the current ones; both have to print the same.
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include "Core/CoreTiming.h"
#include "Core/HW/AudioInterface.h"
#include "Core/HW/DSP.h"
#include "Core/HW/DVD/DVDInterface.h"
#include "Core/HW/MMIO.h"
#include "Core/HW/ProcessorInterface.h"
#include "Core/HW/SystemTimers.h"
#define private public
#include "Core/HW/VideoInterface.h"
#undef private
#include "Core/PowerPC/PowerPC.h"
#include "Core/System.h"
#include "test.h"

static std::vector<std::string> s_trace;
static std::vector<u32> s_blocks;
static u32 s_advances = 0;
static constexpr u64 NEVER = std::numeric_limits<u64>::max();
static u64 s_exception_time = NEVER;

void Trace(const char* what, u32 a, u32 b)
{
  char line[128];
  snprintf(line, sizeof line, "%10llu %s %x %x",
           (unsigned long long)Core::System::GetInstance().GetCoreTiming().GetTicks(), what, a, b);
  s_trace.push_back(line);
}
void AddBlock(u32 address)
{
  s_blocks.push_back(address);
}

using Random = std::mt19937;
static u32 Range(Random& r, u32 low, u32 high)
{
  return low + r() % (high - low + 1);
}

struct Op
{
  u64 time;
  u32 kind, a, b;
};

constexpr u32 VI = 0x0C002000, PI = 0x0C003000, DSP_BASE = 0x0C000000, AI = 0x0C000000,
              DI = 0x0C006000;

static void Run(Core::System& system, MMIO::Mapping* mmio, const Op& op)
{
  auto& vi = system.GetVideoInterface();
  const auto write16 = [&](u32 address, u32 value) { mmio->Write<u16>(system, address, value); };
  const auto read16 = [&](u32 address) { return mmio->Read<u16>(system, address); };
  const auto send_to_drive = [&](u32 command, u32 a, u32 b) {
    mmio->Write<u32>(system, DI | 0x08, command);
    mmio->Write<u32>(system, DI | 0x0C, a);
    mmio->Write<u32>(system, DI | 0x10, b);
    mmio->Write<u32>(system, DI | 0x1C, 1);
  };
  switch (op.kind)
  {
  case 0:
    Trace("vertical beam", read16(VI | 0x2C), 0);
    break;
  case 1:
    Trace("horizontal beam", read16(VI | 0x2E), 0);
    break;
  case 2:  // interrupt registers
  {
    const u32 reg = VI | (0x30 + 4 * (op.a & 3));
    write16(reg, op.b);
    break;
  }
  case 3:
    write16((VI | 0x32) + 4 * (op.a & 3), op.b);
    break;
  case 4:
    write16(VI | 0x00, op.a);
    break;  // ACV, EQU
  case 5:
    write16(VI | 0x06, op.a);
    break;  // HLW
  case 6:
    write16(VI | (op.b & 1 ? 0x0C : 0x10), op.a);
    break;  // PSB
  case 7:
    write16(VI | (op.b & 1 ? 0x0E : 0x12), op.a);
    break;  // PRB
  case 8:
    write16(VI | 0x02, op.a);
    break;  // display control
  case 9:
    write16(VI | 0x6C, op.a);
    break;  // clock
  case 10:
    write16(DSP_BASE | 0x5030, 0x4000 | (op.a & 0x3FF));
    write16(DSP_BASE | 0x5032, op.b & 0xFFE0);
    break;
  case 11:
    write16(DSP_BASE | 0x5036, op.a);
    break;
  case 12:
    Trace("blocks left", read16(DSP_BASE | 0x503A), 0);
    break;
  case 13:
    write16(DSP_BASE | 0x500A, op.a);
    break;  // DSP control: AID interrupt
  case 14:
    mmio->Write<u32>(system, AI | 0x6C00, op.a);
    break;  // sample rates, and whether music from the disc plays
  case 15:
    g_poll_lines = op.a;
    break;
  case 16:
    vi.FakeVIUpdate(op.a & 0x00FFFFE0, 640, 1280, op.b);
    break;
  case 17:
    system.GetSystemTimers().ChangePPCClock(op.a & 1 ? SystemTimers::Mode::Wii :
                                                       SystemTimers::Mode::GC);
    break;
  case 18:
    write16(PI | 0x06, op.a);
    break;  // interrupt mask
  case 19:  // acknowledges a display interrupt as games do: only the flag changes
  {
    const u32 reg = VI | (0x30 + 4 * (op.a & 3));
    write16(reg, read16(reg) & 0x7FFF);
    break;
  }
  case 20:  // music from the disc: starts, or this comes next
    send_to_drive(0xE1000000, op.a, op.b);
    break;
  case 21:  // stops at the end of the track
    send_to_drive(0xE1000000, 0, 0);
    break;
  case 22:
    send_to_drive(0xE1010000, 0, 0);
    break;
  case 23:
    send_to_drive(0xE2000000 | (op.a & 3) << 16, 0, 0);
    Trace("music status", op.a & 3, mmio->Read<u32>(system, DI | 0x20));
    break;
  case 24:  // an exception that the game has to hear of soon
    system.GetPPCState().Exceptions |= EXCEPTION_DECREMENTER;
    system.GetCoreTiming().ForceExceptionCheck(op.a);
    s_exception_time = std::min(s_exception_time, system.GetCoreTiming().GetTicks() + op.a);
    break;
  }
}

static std::vector<Op> MakeOps(Random& r, u32 count)
{
  // Some runs change the video mode a lot, others keep it.
  const bool modes = r() % 3 == 0;
  // Changing the CPU's clock moves events by where the current timing slice began, which isn't the
  // same in both versions.
  static const bool with_clocks = getenv("CLOCKS") != nullptr;
  const bool clocks = r() % 4 == 0 && with_clocks;
  // Some have a lot of music from the disc, with long pauses.
  const bool music = r() % 6 == 0;
  std::vector<Op> ops;
  u64 time = 0;
  for (u32 i = 0; i < count; ++i)
  {
    const u32 scale = r() % 4;
    time += Range(r, 1, scale == 0 ? 50 : scale == 1 ? 20000 : scale == 2 ? 200000 : 3000000);
    if (music && r() % 30 == 0)
      time += Range(r, 1, 200000000);
    Op op{time, r() % 25, r(), r()};
    if (music && r() % 3 == 0)
      op.kind = r() % 5 == 0 ? 14 : Range(r, 20, 23);
    switch (op.kind)
    {
    case 2:
      op.b = Range(r, 0, r() % 4 == 0 ? 0x7FF : 530) | (r() % 3 ? 0x1000 : 0) |
             (r() % 4 == 0 ? 0x8000 : 0);
      break;
    case 3:
      op.b = Range(r, 1, 860);
      break;
    case 4:
      op.a = (Range(r, 0, 1) ? 240 : Range(r, 200, 288)) << 4 | (r() % 4 ? 6 : r() % 8);
      break;
    case 5:
      op.a = r() % 2 ? 429 : r() % 2 ? 432 : Range(r, 380, 440);
      break;
    case 6:
      op.a = Range(r, 0, 12);
      break;
    case 7:
      op.a = Range(r, 0, 60);
      break;
    case 8:
      op.a = (r() & 0x0301) | (r() % 2 ? 4 : 0) | (r() % 6 == 0 ? 2 : 0) | 1;
      break;
    case 9:
      op.a = r() & 1;
      break;
    case 11:
      op.a = (r() % 4 ? 0x8000 : 0) | (r() % 8 == 0 ? 0 : Range(r, 1, r() % 2 ? 24 : 160));
      break;
    case 13:
      op.a = 0x0010 | (r() % 2 ? 0x0008 : 0) | (r() % 12 == 0 ? 1 : 0);
      break;
    case 14:
      op.a = (r() % 2 ? 0x40 : 0) | (r() % 4 ? 2 : 0) | (r() % 4 ? 1 : 0);
      break;
    case 15:
      op.a = r() % 4 == 0 ? 0 : r() % 2 ? Range(r, 100, 263) : Range(r, 1, 60);
      break;
    case 16:
      op.b = r() % 2 ? 448 : 224;
      break;
    case 20:
      op.a = Range(r, 1, 0x100000) * 8;
      op.b = Range(r, 1, r() % 2 ? 60 : 10000) * 32;
      break;
    case 24:
      op.a = r() % 4 ? Range(r, 0, 3000) : 0;
      break;
    }
    if (!modes && ((op.kind >= 4 && op.kind <= 9) || op.kind == 16))
      op.kind = r() % 2 ? 19 : 0;
    if (!clocks && op.kind == 17)
      op.kind = 12;
    ops.push_back(op);
  }
  return ops;
}

int main(int argc, char** argv)
{
  const u32 seed = atoi(argv[1]), cases = atoi(argv[2]), count = argc > 3 ? atoi(argv[3]) : 300;
  auto& system = Core::System::GetInstance();
  auto& core_timing = system.GetCoreTiming();
  auto& ppc = system.GetPPCState();
  u64 total_ticks = 0;
  const bool show_ops = getenv("OPS") != nullptr;
  const u32 first = getenv("CASE") ? atoi(getenv("CASE")) : 0;
  // The first initialization starts at a different time.
  core_timing.Init();
  core_timing.Shutdown();
  for (u32 c = first; c < cases; ++c)
  {
#ifdef NEW_CODE
    // Slices are divided for the samples of the JIT's profile. In some cases, that's most of them.
    SampleClock::MIN_DISTANCE = c % 2 ? 800000 : 1500;
    SampleClock::MAX_DISTANCE = c % 2 ? 2800000 : 30000;
#endif
    s_exception_time = NEVER;
    s_trace.clear();
    s_blocks.clear();
    Random r(seed * 100000 + c);
    core_timing.Init();
    system.GetSystemTimers().PreInit();
    if (c != first)
      system.GetVideoInterface().Preset(r() % 2);
    else
      system.GetVideoInterface().Init(), system.GetVideoInterface().Preset(r() % 2);
    system.GetProcessorInterface().Init();
    system.GetDSP().Init(true);
    system.GetAudioInterface().Init();
    g_has_disc = false;
    system.GetDVDInterface().Init();
    g_has_disc = true;
    system.GetDVDInterface().AudioBufferConfig(true, 10);
    system.GetDVDInterface().SetDriveState(DVD::DriveState::Ready);
    system.GetSystemTimers().Init();
    MMIO::Mapping mapping;
    system.GetVideoInterface().RegisterMMIO(&mapping, 0x0C002000);
    system.GetProcessorInterface().RegisterMMIO(&mapping, 0x0C003000);
    system.GetDSP().RegisterMMIO(&mapping, 0x0C000000);
    system.GetAudioInterface().RegisterMMIO(&mapping, 0x0C000000);
    system.GetDVDInterface().RegisterMMIO(&mapping, 0x0C006000, false);
    g_poll_lines = r() % 2 ? 0 : Range(r, 100, 263);
    for (u32 address : {0x1C, 0x1E, 0x24, 0x26})
      mapping.Write<u16>(system, VI | address, r() & (address & 2 ? 0xFFFF : 0x00FF));
    const std::vector<Op> ops = MakeOps(r, count);

    u32 last_cause = ~0u;
    const auto check_interrupts = [&] {
      const u32 cause = system.GetProcessorInterface().GetCause();
      if (cause != last_cause)
        Trace("interrupts", cause, 0);
      last_cause = cause;
    };
    // (The last case has stopped in the middle of a slice.)
#ifdef NEW_CODE
    if (!core_timing.ContinueSlice())
#endif
      core_timing.Advance();
    check_interrupts();
    // Every case ends some frames after the last access.
    const u64 end = ops.back().time + 20000000;
    size_t i = 0;
    u64 cycles = 0;
    while (true)
    {
      const u64 now = core_timing.GetTicks();
      if (now != cycles)
        Trace("wrong time", static_cast<u32>(cycles), 0);
      cycles = now;
      const u64 next = i < ops.size() ? ops[i].time : end;
      const s64 until_next = static_cast<s64>(next - now);
      if (until_next < ppc.downcount)
      {
        ppc.downcount -= static_cast<int>(until_next);
        cycles += until_next;
        if (i >= ops.size())
          break;
        if (show_ops)
        {
          auto& vi = system.GetVideoInterface();
#ifdef NEW_CODE
          vi.CatchUp();
#endif
          Trace("  state", vi.m_half_line_count, vi.m_ticks_last_line_start);
        }
        if (show_ops)
          Trace(("  op " + std::to_string(ops[i].kind)).c_str(), ops[i].a, ops[i].b);
        Run(system, &mapping, ops[i++]);
      }
      else
      {
        cycles += ppc.downcount;
        ppc.downcount = 0;
        ++s_advances;
        if (core_timing.GetTicks() > s_exception_time)
          Trace("exception too late", 0, 0);
#ifdef NEW_CODE
        // The JIT doesn't always look at everything between two slices.
        if (core_timing.TryStartNextSlice())
          continue;
#endif
        core_timing.Advance();
        ppc.Exceptions &= ~EXCEPTION_DECREMENTER;
        s_exception_time = NEVER;
      }
      check_interrupts();
    }
    // The current version may not have moved the last blocks yet.
    Trace("blocks left", mapping.Read<u16>(system, 0x0C00503A), 0);
    total_ticks += core_timing.GetTicks();

    printf("case %u\n", c);
    for (const std::string& line : s_trace)
      puts(line.c_str());
    u32 hash = 0;
    for (u32 address : s_blocks)
      hash = hash * 31 + address;
    printf("%zu blocks, %08x\n", s_blocks.size(), hash);

    system.GetSystemTimers().Shutdown();
    system.GetDSP().Shutdown();
    core_timing.Shutdown();
  }
  fprintf(stderr, "%u cases, %.1f emulated seconds, %u slices (%.0f a second)\n", cases,
          total_ticks / 486e6, s_advances, s_advances / (total_ticks / 486e6));
}
