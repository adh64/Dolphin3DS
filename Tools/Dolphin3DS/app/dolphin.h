// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Stand-ins for the parts of Dolphin that run a game.

#pragma once

#include <array>
#include <functional>
#include <string>

#include "Common/CommonTypes.h"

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

// What the app has asked for: the light of the top and the bottom screen, and whether the game's
// picture fills the whole top screen.
inline std::array<u32, 2> s_brightness{};
inline bool s_is_stretched = false;
}  // namespace Emulator
