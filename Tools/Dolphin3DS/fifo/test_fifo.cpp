// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Runs random stores to the gather pipe and random register accesses, and prints everything that
// the game or the video thread can see. The original code and the new one must print the same.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>

#include "Core/HW/GPFifo.h"
#include "Core/HW/MMIO.h"
#include "Core/HW/ProcessorInterface.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/System.h"
#include "VideoCommon/CommandProcessor.h"
#include "test.h"

static Core::System* s_system;
static u32 Hash(u32 address, u32 size, u32 hash = 0x811c9dc5)
{
  for (u32 i = 0; i < size; ++i)
    hash = (hash ^ g_ram[address + i]) * 16777619;
  return hash;
}

// The video thread reads its FIFO up to where it has been filled.
void Consume(u32 bytes)
{
  auto& fifo = s_system->GetCommandProcessor().GetFifo();
  u32 hash = 0x811c9dc5, n = 0;
  while (fifo.CPReadWriteDistance >= 32 && n < bytes)
  {
    hash = Hash(fifo.CPReadPointer, 32, hash);
    if (fifo.CPReadPointer == fifo.CPEnd)
      fifo.CPReadPointer = fifo.CPBase.load();
    else
      fifo.CPReadPointer += 32;
    fifo.CPReadWriteDistance -= 32;
    fifo.SafeCPReadPointer = fifo.CPReadPointer.load();
    n += 32;
  }
  printf("video read %x hash %08x\n", n, hash);
}
void ConsumeAll()
{
  Consume(~0u);
}

int main(int argc, char** argv)
{
  const u32 seed = atoi(argv[1]), cases = atoi(argv[2]), ops = atoi(argv[3]);
  std::mt19937 rng(seed);
  const auto r = [&] { return static_cast<u32>(rng()); };
  auto& system = Core::System::GetInstance();
  s_system = &system;
  system.Initialize();
  auto& pipe = system.GetGPFifo();
  auto& ppc = system.GetPPCState();
  auto& cp = system.GetCommandProcessor();
  auto& pi = system.GetProcessorInterface();
  static MMIO::Mapping mmio;
  pi.Init();
  cp.Init();
  pipe.Init();
  pi.RegisterMMIO(&mmio, 0x0C003000);
  cp.RegisterMMIO(&mmio, 0x0C000000);

  // As MMU.cpp does before each access to a hardware register.
  const auto see = [&] { pipe.FastCheckGatherPipe(); };
  const auto before_write = [&] {
#ifdef NEW_CODE
    pipe.LeaveFifo();
#else
    pipe.FastCheckGatherPipe();
#endif
  };
  const auto w16 = [&](u32 a, u32 v) {
    before_write();
    mmio.Write<u16>(system, a, static_cast<u16>(v));
  };
  const auto w32 = [&](u32 a, u32 v) {
    before_write();
    mmio.Write<u32>(system, a, v);
  };
  // The new code writes incomplete bursts to emulated RAM, too. That only matters to the test, and
  // only if the rest of a burst never comes.
  const auto clear_incomplete_burst = [&] {
    before_write();
    memset(g_ram + pi.m_fifo_cpu_write_pointer, 0, GPFifo::GATHER_PIPE_SIZE);
  };
  const auto split = [&](u32 a, u32 v) {
    w16(0x0C000000 | a, v);
    w16(0x0C000000 | (a + 2), v >> 16);
  };
  const auto show = [&] {
    see();
    const auto& fifo = cp.GetFifo();
    printf("pi %x %x %x cp %x %x %x distance %x flushes %u rest %d\n", pi.m_fifo_cpu_base,
           pi.m_fifo_cpu_end, pi.m_fifo_cpu_write_pointer, fifo.CPBase.load(), fifo.CPEnd.load(),
           fifo.CPWritePointer.load(), fifo.CPReadWriteDistance.load(), g_flushes,
           int(ppc.gather_pipe_ptr - ppc.gather_pipe_base_ptr));
  };

  for (u32 c = 0; c < cases; ++c)
  {
    printf("case %u\n", c);
    // Two FIFOs. The game attaches either of them to the CPU and to the video thread.
    u32 base[2], end[2];
    for (u32 i = 0; i < 2; ++i)
    {
      base[i] = 0x100000 * i + 32 * (r() % 64);
      end[i] = base[i] + 32 * (63 + r() % 1024);
    }
    clear_incomplete_burst();
    pipe.ResetGatherPipe();
    const auto attach_cpu = [&](u32 i, bool wrap) {
      clear_incomplete_burst();
      w32(0x0C00300C, base[i]);
      w32(0x0C003010, end[i]);
      w32(0x0C003014,
          wrap ? end[i] - 32 * (r() % 8) : base[i] + 32 * (r() % ((end[i] - base[i]) / 32)));
    };
    const auto attach_gp = [&](u32 i) {
      see();
      Consume(~0u);
      const u32 p = pi.m_fifo_cpu_base == base[i] ? pi.m_fifo_cpu_write_pointer : base[i];
      split(0x20, base[i]);
      split(0x24, end[i]);
      split(0x28, 0x03ffffe0);
      split(0x2c, 0);
      split(0x34, p);
      split(0x38, p);
      split(0x30, 0);
    };
    w16(0x0C000002, 0);
    attach_cpu(0, r() % 2);
    attach_gp(0);
    bool linked = r() % 4 != 0;
    w16(0x0C000002, linked ? 0x11 : 0x01);
    for (u32 o = 0; o < ops; ++o)
    {
      const u32 kind = r() % 400;
      if (kind < 300)
      {
        // The interpreter's stores, each with a check.
        const u32 v = r(), v2 = r();
        switch (r() % 4)
        {
        case 0:
          pipe.Write8(v);
          break;
        case 1:
          pipe.Write16(v);
          break;
        case 2:
          pipe.Write32(v);
          break;
        default:
          pipe.Write64(static_cast<u64>(v) << 32 | v2);
          break;
        }
      }
      else if (kind < 380)
      {
        // A block of the JIT: up to 256 bytes until the next check.
        for (u32 n = r() % 65; n != 0; --n)
          pipe.FastWrite32(r());
        if (static_cast<u32>(ppc.gather_pipe_ptr - ppc.gather_pipe_base_ptr) >= LIMIT)
          pipe.FastCheckGatherPipe();
      }
      else if (kind < 386)
      {
        const u32 bytes = r() % 0x4000;
        see();
        Consume(bytes);
      }
      else if (kind < 392)
      {
        show();
      }
      else if (kind < 394)
      {
        see();
        for (u32 a : {0x0Cu, 0x10u, 0x14u})
          printf("pi %x\n", mmio.Read<u32>(system, 0x0C003000 | a));
      }
      else if (kind < 396)
      {
        see();
        for (u32 a : {0x20u, 0x22u, 0x24u, 0x26u, 0x30u, 0x32u, 0x34u, 0x36u, 0x38u, 0x3au})
          printf("cp %x %x\n", a, mmio.Read<u16>(system, 0x0C000000 | a));
      }
      else if (kind == 396)
      {
        clear_incomplete_burst();
        pipe.ResetGatherPipe();
        printf("reset\n");
      }
      else if (kind == 397)
      {
        // Games give both sides the same pointers when they link them.
        const u32 i = pi.m_fifo_cpu_base == base[1];
        linked = !linked && pi.m_fifo_cpu_base == cp.GetFifo().CPBase;
        if (linked)
        {
          w16(0x0C000002, 0);
          attach_gp(i);
        }
        w16(0x0C000002, linked ? 0x11 : 0x01);
      }
      else if (kind == 398 && !linked)
      {
        attach_cpu(r() % 2, r() % 2);
      }
      else if (kind == 399 && !linked)
      {
        attach_gp(r() % 2);
      }
      // The FIFO never overflows: games wait for the video thread before that.
      if (r() % 8 == 0 || getenv("OPS"))
        see();
      if (getenv("OPS"))
        printf("op %u kind %u: pi %x cp %x distance %x rest %d ram %08x\n", o, kind,
               pi.m_fifo_cpu_write_pointer, cp.GetFifo().CPWritePointer.load(),
               cp.GetFifo().CPReadWriteDistance.load(),
               int(ppc.gather_pipe_ptr - ppc.gather_pipe_base_ptr), Hash(0, 0x8000));
      const u32 not_sent =
          linked ? static_cast<u32>(ppc.gather_pipe_ptr - ppc.gather_pipe_base_ptr) & ~31u : 0;
      if (cp.GetFifo().CPReadWriteDistance + not_sent + 0x400 >
          cp.GetFifo().CPEnd - cp.GetFifo().CPBase)
      {
        see();
        Consume(~0u);
      }
    }
    show();
    clear_incomplete_burst();
    printf("RAM %08x\n", Hash(0, RAM_SIZE));
    if (getenv("DUMP") && c == static_cast<u32>(atoi(getenv("DUMP"))))
    {
      FILE* f = fopen(argv[4], "wb");
      fwrite(g_ram, 1, RAM_SIZE, f);
      fclose(f);
      return 0;
    }
  }
  fprintf(stderr, "%u hand-overs\n", g_runs);
}
