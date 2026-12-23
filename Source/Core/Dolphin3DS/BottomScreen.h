// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>

#include "Common/CTR/CTRInclude.h"

// The bottom screen's text console, shared by the menus, Dolphin's log messages and the error
// screen. Dolphin logs from many threads, so every write goes through here.
//
// While a game runs the screen is split: a fixed panel at the top (game, speed, memory) and
// Dolphin's warnings and errors scrolling underneath, so log messages can't push the speed
// readout off the screen.
namespace Dolphin3DS::BottomScreen
{
constexpr int COLUMNS = 40;
constexpr int PANEL_ROWS = 11;

// `console` is the full-screen bottom console, already set up with consoleInit().
void Initialize(PrintConsole* console);

// Replaces Dolphin's console log listener. Lines are shortened to fit (no time stamp or source
// file), the game's own debug output (OSREPORT) is left out, and repeats are counted instead of
// printed. Everything still goes to Cache/Logs/dolphin.log.
void InstallLogListener();

// Text for the message area: the lower part of the screen in a game, the whole screen otherwise.
void Print(const std::string& text);

void EnterGameLayout();
void LeaveGameLayout();
// row: 0 to PANEL_ROWS - 1, cut to one line. `color` is an ANSI color sequence or null. Only
// shown in the game layout.
void SetPanelLine(int row, const std::string& text, const char* color = nullptr);

// Clears the whole screen, shows `text` and ignores all later output, so nothing draws over it.
void ShowFinalScreen(const std::string& text);
}  // namespace Dolphin3DS::BottomScreen
