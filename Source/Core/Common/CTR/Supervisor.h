// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Things that normally only the system can do. Luma3DS lets programs do them as well.

#pragma once

#include "Common/CommonTypes.h"

namespace Common::CTR
{
// Whether CallSupervisor() works. Without Luma3DS, on emulators for example, it stops the program.
bool HasSupervisor();

// Runs `function(argument)` in supervisor mode, on the calling core, with Luma3DS'
// svcCustomBackdoor. It has to be ARM code and should be short.
template <typename Argument>
u32 CallSupervisor(u32 (*function)(Argument*), Argument* argument)
{
  register u32 r0 asm("r0") = reinterpret_cast<u32>(function);
  register u32 r1 asm("r1") = reinterpret_cast<u32>(argument);
  asm volatile("svc 0x80" : "+r"(r0), "+r"(r1) : : "r2", "r3", "r12", "cc", "memory");
  return r0;
}

// Where physical memory and hardware registers are in supervisor mode. Luma3DS maps all of them.
template <typename T>
T* SupervisorPointer(u32 physical_address)
{
  return reinterpret_cast<T*>(physical_address | 1u << 31);
}
}  // namespace Common::CTR
