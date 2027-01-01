// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Common/CTR/Firm.h"

#include "Common/CTR/CTRInclude.h"

namespace Common::CTR::Firm
{
namespace
{
// The same as in Source/Firm/kernel/Syscalls.h.
constexpr u32 SYSTEM_INFO_FIRM = 0x4649524D;

// (Takes the same number of arguments each time, as the other registers don't matter.)
template <u32 NUMBER>
u32 CallSystem(u32 first = 0, u32 second = 0, u32 third = 0, u32 fourth = 0)
{
  register u32 r0 asm("r0") = first;
  register u32 r1 asm("r1") = second;
  register u32 r2 asm("r2") = third;
  register u32 r3 asm("r3") = fourth;
  asm volatile("svc %[number]"
               : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3)
               : [number] "i"(NUMBER)
               : "r12", "memory");
  return r0;
}

constexpr u32 START_SOUND = 0xD0;
constexpr u32 STOP_SOUND = 0xD1;
constexpr u32 SET_VOLUME = 0xD2;
constexpr u32 GET_SOUND_POSITION = 0xD3;
constexpr u32 ALLOCATE_CODE = 0xD4;
}  // namespace

bool IsBareMetal()
{
  static const bool s_is_bare_metal = [] {
    s64 answer = 0;
    return R_SUCCEEDED(svcGetSystemInfo(&answer, SYSTEM_INFO_FIRM, 0)) && answer == 1;
  }();
  return s_is_bare_metal;
}

bool AllocateCode(u8* address, size_t size)
{
  return CallSystem<ALLOCATE_CODE>(reinterpret_cast<u32>(address), size) == 0;
}

bool StartSound(const s16* left, const s16* right, u32 size, u32 sample_rate)
{
  return CallSystem<START_SOUND>(reinterpret_cast<u32>(left), reinterpret_cast<u32>(right), size,
                                 sample_rate) == 0;
}

void StopSound()
{
  CallSystem<STOP_SOUND>();
}

void SetSoundVolume(u32 volume)
{
  CallSystem<SET_VOLUME>(volume);
}

u32 GetSoundPosition()
{
  return CallSystem<GET_SOUND_POSITION>();
}
}  // namespace Common::CTR::Firm
