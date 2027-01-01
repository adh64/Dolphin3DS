// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Dolphin3DS/MemoryMode.h"

#include <cstdio>

#include <3ds.h>

namespace Dolphin3DS::MemoryMode
{
MemoryInfo Query()
{
  MemoryInfo info;
  bool new_3ds = false;
  APT_CheckNew3DS(&new_3ds);
  info.is_new_3ds = new_3ds;
  info.app_region_size = osGetMemRegionSize(MEMREGION_APPLICATION);
  info.app_region_free = osGetMemRegionFree(MEMREGION_APPLICATION);
  return info;
}

std::string Describe(const MemoryInfo& info)
{
  char buffer[128];
  std::snprintf(buffer, sizeof(buffer), "%s\nApp memory: %lu MiB (%lu MiB free)%s",
                info.is_new_3ds ? "New 3DS" : "Old 3DS",
                static_cast<unsigned long>(info.app_region_size >> 20),
                static_cast<unsigned long>(info.app_region_free >> 20),
                info.app_region_size > DEV1_APP_MEMORY  ? " [bare metal]" :
                info.app_region_size == DEV1_APP_MEMORY ? " [178 MB mode]" :
                HasExtendedMemory(info)                 ? " [124 MB mode]" :
                                                          "");
  return buffer;
}
}  // namespace Dolphin3DS::MemoryMode
