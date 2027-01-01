// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Common/CTR/Cores.h"

#include <array>
#include <utility>

#include "Common/CTR/CTRInclude.h"
#include "Common/CTR/Firm.h"
#include "Common/CommonTypes.h"

namespace Common::CTR
{
namespace
{
struct Cores
{
  int video;
  int helpers;
  int sound;
};

// Whether threads can be created for a core, and also get to run there.
bool CanUseCore(int core)
{
  constexpr int PRIORITY = 0x30;
  constexpr s64 MAX_WAIT_NS = 100'000'000;
  // (All it does is to end. Its stack is still there if that takes too long.)
  alignas(8) static std::array<u8, 0x200> s_stack;
  Handle thread = 0;
  if (R_FAILED(svcCreateThread(
          &thread, [](void*) { svcExitThread(); }, 0,
          reinterpret_cast<ctru_u32*>(s_stack.data() + s_stack.size()), PRIORITY, core)))
  {
    return false;
  }
  // (A timeout doesn't count as a failure for R_FAILED.)
  const bool has_run = svcWaitSynchronization(thread, MAX_WAIT_NS) == 0;
  svcCloseHandle(thread);
  return has_run;
}

Cores FindCores()
{
  const bool has_core_2 = CanUseCore(2);
  const bool has_core_3 = CanUseCore(3);
  if (!has_core_2 && !has_core_3)
    return {USUAL_CORE, USUAL_CORE, USUAL_CORE};
  const int helpers = has_core_3 ? 3 : 2;
  const int sound = Firm::IsBareMetal() && CanUseCore(1) ? 1 : helpers;
  return {has_core_2 ? 2 : 3, helpers, sound};
}

const Cores& GetCores()
{
  static const Cores s_cores = FindCores();
  return s_cores;
}

thread_local std::optional<int> t_expected_core;
}  // namespace

int GetVideoCore()
{
  return GetCores().video;
}

int GetHelperCore()
{
  return GetCores().helpers;
}

int GetSoundCore()
{
  return GetCores().sound;
}

void ExpectVideoThread()
{
  t_expected_core = GetVideoCore();
}

void ExpectSoundThread()
{
  t_expected_core = GetSoundCore();
}

std::optional<int> TakeExpectedCore()
{
  return std::exchange(t_expected_core, std::nullopt);
}
}  // namespace Common::CTR
