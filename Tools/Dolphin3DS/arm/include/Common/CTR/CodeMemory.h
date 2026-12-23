// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// The PC's version for tests: generated ARM code runs in arm/armsim.h.
#pragma once

#include <cstddef>
#include <cstdint>

#include "Common/CommonTypes.h"

namespace Common::CTR
{
bool MakeExecutable(u8* begin, size_t size);
void FlushCode(const void* begin, const void* end);
u32 RunArmCode(const void* code, const u32* args, size_t num_args);

template <typename Result, typename... Args>
Result CallCode(const void* code, Args... args)
{
  const u32 values[] = {static_cast<u32>(reinterpret_cast<uintptr_t>(args))...};
  return reinterpret_cast<Result>(
      static_cast<uintptr_t>(RunArmCode(code, values, sizeof...(args))));
}
}  // namespace Common::CTR
