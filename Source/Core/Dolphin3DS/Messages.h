// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "Dolphin3DS/UI/Screens.h"

// What Dolphin has reported lately, for the screens. Everything also goes to
// Cache/Logs/dolphin.log.
namespace Dolphin3DS::Messages
{
// Call after UICommon::Init(). Replaces Dolphin's own listener that prints the log. The game's own
// debug output and the reports for dolphin.log are left out.
void ListenToLog();

// For Dolphin's message boxes, which nobody can answer here.
void AddAlert(std::string text);

// The newest lines of the log, oldest first.
std::vector<UI::LogLine> GetLines();
// The newest message box of the last seconds, or a serious error. Empty if there's none.
std::string GetNewestProblem();
// The last message boxes, oldest first, one per line.
std::string GetAlerts();

void Clear();
}  // namespace Dolphin3DS::Messages
