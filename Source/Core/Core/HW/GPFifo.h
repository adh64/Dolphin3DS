// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "Common/CommonTypes.h"

class PointerWrap;

namespace Core
{
class System;
}

namespace GPFifo
{
// This address is configurable in the WPAR SPR, but all games put it at this address
// (and presumably the hardware backing this system uses this address).
constexpr u32 GATHER_PIPE_PHYSICAL_ADDRESS = 0x0C008000;

constexpr u32 GATHER_PIPE_SIZE = 32;
#ifdef __3DS__
// Handing data over to the video thread takes as long for 32 bytes as it does for many more, so
// that only happens once there is this much. Everything that could notice calls
// FastCheckGatherPipe() first: accesses to hardware registers, the end of a timing slice, and
// idling.
constexpr u32 GATHER_PIPE_BATCH_SIZE = GATHER_PIPE_SIZE * 64;
constexpr u32 GATHER_PIPE_EXTRA_SIZE = GATHER_PIPE_SIZE * 128;
// While the FIFO has enough room, the game's commands go straight to their place in emulated RAM
// instead of the buffer, which saves copying them. The FIFO's pointers only move with whole
// batches, so nothing looks at what comes after them.
constexpr bool GATHER_PIPE_IN_PLACE = true;
#else
constexpr u32 GATHER_PIPE_BATCH_SIZE = GATHER_PIPE_SIZE;
constexpr u32 GATHER_PIPE_EXTRA_SIZE = GATHER_PIPE_SIZE * 16;
constexpr bool GATHER_PIPE_IN_PLACE = false;
#endif

class GPFifoManager final
{
public:
  explicit GPFifoManager(Core::System& system);

  // Init
  void Init();
  void DoState(PointerWrap& p);

  // ResetGatherPipe
  void ResetGatherPipe();
  void UpdateGatherPipe();
  void CheckGatherPipe();
  void FastCheckGatherPipe();
  // Before the game changes hardware registers: whole bursts are handed over, and the rest is in
  // the buffer afterwards, as it may have to go somewhere else now.
  void LeaveFifo();

  bool IsBNE() const;

  // Write
  void Write8(u8 value);
  void Write16(u16 value);
  void Write32(u32 value);
  void Write64(u64 value);

  // These expect pre-byteswapped values
  // Also there's an upper limit of about 512 per batch
  // Most likely these should be inlined into JIT instead
  void FastWrite8(u8 value);
  void FastWrite16(u16 value);
  void FastWrite32(u32 value);
  void FastWrite64(u64 value);

private:
  size_t GetGatherPipeCount();
  void SetGatherPipe(u8* base, size_t size);
  u8* FindPlaceInFifo();

  // More room for the fastmodes
  alignas(GATHER_PIPE_SIZE) u8 m_gather_pipe[GATHER_PIPE_EXTRA_SIZE]{};

  Core::System& m_system;
};

// For use from the JIT.
void UpdateGatherPipe(GPFifoManager& gpfifo);
void FastCheckGatherPipe(GPFifoManager& gpfifo);
}  // namespace GPFifo
