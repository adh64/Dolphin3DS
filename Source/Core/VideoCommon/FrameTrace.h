// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>

#include "Common/CommonTypes.h"
#include "Common/Timer.h"

// What the emulated CPU, the GPU thread and the disc drive did most recently, in the order in which
// it happened. The frontend writes it to the log on request, to show what waits for what in a
// frame.
namespace FrameTrace
{
enum class Event : u32
{
  // On the emulated CPU's thread:
  Idle,         // the game has nothing to do; where it loops, and for how many us it worked before
  WaitForGpu,   // the FrameSkip::CpuWait
  WaitForDisc,  // the game can't do anything else until a read is done
  GoOn,         // the end of either wait; 1 if because of an interrupt from the busy GPU
  NoWait,       // the game goes on in the middle of a frame although the GPU is busy
  FinishEarly,  // the game is about to hear that the GPU is done with a frame, though it isn't yet
  TokenEarly,   // or that it has got to the mark with this number
  BreakpointEarly,  // or that it has stopped at this address in the FIFO
  Finish,           // interrupt: the GPU is done with a frame
  Token,            // the GPU has got to the game's mark with this number; 1 if with an interrupt
  FifoControl,  // the game sets the command processor's control register; the breakpoint's address
  FifoInterrupt,  // the command processor's interrupt changes: 1 on, 0 off
  Field,          // the TV starts with a field; the address of its picture
  DiscRead,       // the game reads from the disc; the number of bytes
  DiscReadDone,   // the game gets them

  // On the GPU thread:
  GpuBusy,    // there are commands again, after this many microseconds without any
  GpuFinish,  // it has got to the end of a frame; the command's address
  GpuToken,   // it has got to a mark; its number
  EfbCopy,    // the address of the copy; 1 if its pixels go to emulated RAM
  XfbCopy,    // the address of the picture; 1 if the frame was drawn, 0 if it was skipped
};

struct Entry
{
  u32 time;  // in microseconds
  Event event;
  u32 value;
  u32 detail;
};

inline std::array<Entry, 1024> s_entries{};
inline std::atomic<u32> s_count{0};

// From any thread. This isn't free (it asks for the time), so only for what happens up to a few
// dozen times per frame.
inline void Add(Event event, u32 value = 0, u32 detail = 0)
{
  const u32 index = s_count.fetch_add(1, std::memory_order_relaxed);
  s_entries[index % s_entries.size()] = {static_cast<u32>(Common::Timer::NowUs()), event, value,
                                         detail};
}
}  // namespace FrameTrace
