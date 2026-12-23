// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "arm/armcode.h"

#include <cstdio>
#include <cstdlib>

#include "Common/CTR/CodeMemory.h"

ArmSimulator g_arm;
static uint32_t s_stack[4096];
uint32_t g_stack_begin = (uint32_t)(uintptr_t)s_stack,
         g_stack_end = (uint32_t)(uintptr_t)(s_stack + 4096);

static void OnFail(ArmSimulator& sim, const char* what, uint32_t v)
{
  printf("ARM code: %s (%08x) at %08x, instruction %08x\n", what, v, sim.r[15] - 4,
         *(uint32_t*)(uintptr_t)(sim.r[15] - 4));
  for (int i = 0; i < 16; i++)
    printf("r%d=%08x%s", i, sim.r[i], i % 8 == 7 ? "\n" : " ");
  fflush(stdout);
}

namespace Common::CTR
{
bool MakeExecutable(u8* begin, size_t size)
{
  g_arm.Init(begin, size);
  g_arm.on_fail = OnFail;
  if (g_arm.writable.empty())
    g_arm.writable.push_back({0x1000, 0xFFFFF000, "everything"});
  return true;
}

void FlushCode(const void* begin, const void* end)
{
  g_arm.FlushCode(begin, end);
}

u32 RunArmCode(const void* code, const u32* args, size_t num_args)
{
  if (g_arm.r[13] == 0)
    g_arm.r[13] = (uint32_t)(uintptr_t)(s_stack + 4096);
  for (int i = 0; i < 4; i++)
    g_arm.r[i] = i < (int)num_args ? args[i] : 0xDEADBEE0 + i;
  g_arm.r[12] = 0xDEADBEEC;
  // (The flags can be anything.)
  g_arm.C = g_arm.insns & 1;
  g_arm.Run((uint32_t)(uintptr_t)code);
  return g_arm.r[0];
}
}  // namespace Common::CTR
