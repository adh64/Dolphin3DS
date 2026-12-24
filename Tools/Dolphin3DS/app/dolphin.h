// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Stand-ins for the parts of Dolphin that run a game.

#pragma once

#include <string>

namespace Emulator
{
// Games whose file has one of these in its name are special.
constexpr char DOES_NOT_START[] = "no start";
constexpr char STOPS_BY_ITSELF[] = "stops";
constexpr char FREEZES[] = "freezes";
constexpr char RUNS_OUT_OF_MEMORY[] = "out of memory";

// The path of the game that's running, or that ran last.
std::string GetGame();
bool IsRunning();
int GetNumStarts();
}  // namespace Emulator
