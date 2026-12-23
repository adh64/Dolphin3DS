// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Common/CTR/Supervisor.h"

#include "Common/CTR/CTRInclude.h"

namespace Common::CTR
{
bool HasSupervisor()
{
  static const bool s_has_supervisor = [] {
    // Luma3DS answers with its version; stock kernels and emulators fail.
    s64 version = 0;
    return R_SUCCEEDED(svcGetSystemInfo(&version, 0x10000, 0)) && version != 0;
  }();
  return s_has_supervisor;
}
}  // namespace Common::CTR
