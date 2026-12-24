// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>
#include <string>
#include <vector>

#include "Common/CommonTypes.h"
#include "Dolphin3DS/UI/Canvas.h"

namespace Dolphin3DS::GameList
{
struct Entry
{
  std::string path;
  u64 size = 0;

  std::string title;
  std::string maker;
  std::string country;
  std::string game_id;   // e.g. GALE01
  std::string platform;  // "GC", "Wii", "DOL", or "?" if the file can't be read
  // GameCube games have one on the disc, and Wii games in their save data. It may be empty.
  UI::Image banner;
  UI::Image small_banner;  // in the size that the list of games needs

  int minutes_played = 0;
};

// Lists the games in a folder and the folders in it, sorted by title. Each game gets read only
// once: after that, what the list needs to know comes from a file in Cache/. Before each one that
// takes a moment, `on_reading` gets its file's name.
std::vector<Entry> Scan(const std::string& directory,
                        const std::function<void(const std::string&)>& on_reading);
}  // namespace Dolphin3DS::GameList
