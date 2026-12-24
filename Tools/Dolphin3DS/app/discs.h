// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Makes files with just as much of a disc in them as a list of games reads.

#pragma once

#include <string>

namespace Discs
{
struct Info
{
  std::string game_id;
  std::string internal_name;
  std::string title;
  std::string maker;
  int hue;  // of the banner, from 0 to 5
};

void MakeGameCubeDisc(const std::string& path, const Info& info);
void MakeWiiDisc(const std::string& path, const Info& info);
// The part of a Wii game's save data that has its banner.
void MakeWiiBanner(const std::string& path, const Info& info);
}  // namespace Discs
