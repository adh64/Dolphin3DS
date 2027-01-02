// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "Common/CTR/CTRInclude.h"
#include "Common/Event.h"
#include "Dolphin3DS/GameMenu.h"
#include "Dolphin3DS/UI/Screens.h"

namespace Dolphin3DS
{
// The bottom screen while a game runs. It's drawn by a thread of its own, on the core that also
// does the sound, so that the game doesn't have to wait for it.
class GameScreen
{
public:
  struct Contents
  {
    UI::GameStatus status;
    // What takes the time, for UI::DrawGameDetails(). The simple page is shown if there's nothing.
    std::vector<std::string> numbers;
    // The menu that HOME opens, if it's open.
    std::optional<GameMenu> menu;
  };

  GameScreen();
  ~GameScreen();
  GameScreen(const GameScreen&) = delete;
  GameScreen(GameScreen&&) = delete;
  GameScreen& operator=(const GameScreen&) = delete;
  GameScreen& operator=(GameScreen&&) = delete;

  void Show(Contents contents);

private:
  void Run();

  Thread m_thread;
  std::mutex m_lock;
  std::optional<Contents> m_next;
  bool m_is_stopping = false;
  Common::Event m_changed;
};
}  // namespace Dolphin3DS
