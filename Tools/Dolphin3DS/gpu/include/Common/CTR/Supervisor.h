// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// PC test: instead of Luma3DS, the GPU model has the registers.
#pragma once
#include "Common/CommonTypes.h"
namespace pica
{
extern bool g_has_supervisor;
volatile uint32_t* PhysicalRegister(uint32_t address);
void AfterSupervisor();
}  // namespace pica
namespace Common::CTR
{
inline bool HasSupervisor()
{
  return pica::g_has_supervisor;
}
template <typename Argument>
u32 CallSupervisor(u32 (*function)(Argument*), Argument* argument)
{
  const u32 result = function(argument);
  pica::AfterSupervisor();
  return result;
}
template <typename T>
T* SupervisorPointer(u32 address)
{
  return const_cast<T*>(reinterpret_cast<const volatile u32*>(pica::PhysicalRegister(address)));
}
}  // namespace Common::CTR
