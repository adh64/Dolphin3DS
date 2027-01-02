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
// Dolphin3DS.
std::optional<GameList::Entry> ChooseGame();

// The top screen while Dolphin3DS starts, and after a game.
void ShowWelcome();
void ShowGame(const GameList::Entry& game);
// Shows a message on the top screen until one of its buttons is pressed or tapped. `keys` has the
// key for each of them. Returns which one it was, or nothing if the user closes Dolphin3DS.
std::optional<size_t> Ask(const UI::Message& message, std::span<const UI::Button> buttons,
                          std::span<const u32> keys);
// A message that there's nothing to choose about.
void ShowMessage(std::string_view title, std::string_view text);

// What all menus have in common. After hidScanInput().
UI::Input GetListInput();
// Where a finger has just touched the bottom screen.
std::optional<UI::Input::Point> GetTap();
std::string_view OnOff(bool is_on);
}  // namespace Dolphin3DS::Menu
