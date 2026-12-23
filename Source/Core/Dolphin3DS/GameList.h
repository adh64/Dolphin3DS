// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <vector>

#include "Common/CommonTypes.h"

namespace Dolphin3DS::GameList
{
struct Entry
{
  std::string path;
  std::string title;     // internal name from the disc header, or the file name
  std::string game_id;   // e.g. GALE01
  std::string platform;  // "GC", "Wii", "DOL", ...
  u64 size = 0;
};

// Lists games in `directory` using Dolphin's DiscIO to read disc headers.
std::vector<Entry> Scan(const std::string& directory);
}  // namespace Dolphin3DS::GameList
