// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "Common/CommonTypes.h"
#include "Dolphin3DS/GameList.h"
#include "Dolphin3DS/UI/Screens.h"

// What the user sees when no game is running: the list of games, the settings, and messages.
namespace Dolphin3DS::Menu
{
// Shows the games and the settings until the user starts a game, which is returned, or leaves
// Dolphin3DS. `about` is a text about this build.
std::optional<GameList::Entry> ChooseGame(std::string_view about);

// The top screen, without a game and with one.
void ShowWelcome();
void ShowGame(const GameList::Entry& game);
// The bottom screen while Dolphin3DS is busy.
void ShowBusy(std::string_view title, std::string_view text);
// Shows a message on the bottom screen until one of its buttons is pressed or tapped. `keys` has
// the key for each of them. Returns which one it was, or nothing if the user closes Dolphin3DS.
std::optional<size_t> Ask(const UI::Message& message, std::span<const u32> keys);
// A message about something that went wrong, with only one button.
void ShowError(std::string_view title, std::string_view text, UI::ButtonName button, u32 key);
}  // namespace Dolphin3DS::Menu
