// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Stand-ins for the parts of Dolphin that run a game.

#pragma once

#include <functional>
#include <string>

namespace Emulator
{
// Something that happens on the app's main thread while Dolphin starts, before the first game.
void SetStartUpWork(std::function<void()> work);

// Games whose file has one of these in its name are special.
constexpr char DOES_NOT_START[] = "no start";
constexpr char STOPS_BY_ITSELF[] = "stops";
constexpr char FREEZES[] = "freezes";
constexpr char RUNS_OUT_OF_MEMORY[] = "out of memory";

// The path of the game that's running, or that ran last.
std::string GetGame();
bool IsRunning();
bool IsPaused();
int GetNumStarts();
}  // namespace Emulator
