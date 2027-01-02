// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <mutex>

#include "Dolphin3DS/UI/Canvas.h"

// The 3DS's two screens, for the pages in UI/Screens.h. While a game runs, the top screen is the
// game's (see Present.h).
namespace Dolphin3DS::Display
{
enum class Screen
{
  Top,
  Bottom,
};

void Initialize();
void Shutdown();

// Sets the light of both screens as in the settings. One that's off in the settings is only off
// while a game runs: everywhere else, and in the HOME menu, it gets the lowest step.
void UpdateBrightness();
void SetGameIsRunning(bool is_running);

// The next picture of a screen, which is shown when this object goes away. So usually:
//   UI::DrawNoGames(Display::Picture(Display::Screen::Bottom).GetCanvas(), folder);
// Threads take turns with drawing.
class Picture
{
public:
  explicit Picture(Screen screen);
  ~Picture();
  Picture(const Picture&) = delete;
  Picture(Picture&&) = delete;
  Picture& operator=(const Picture&) = delete;
  Picture& operator=(Picture&&) = delete;

  UI::Canvas& GetCanvas() { return m_canvas; }

private:
  // Recursive: when memory runs out while something is drawn, the same thread draws the error
  // screen.
  std::lock_guard<std::recursive_mutex> m_lock;
  Screen m_screen;
  UI::Canvas m_canvas;
};

// For the error screen: other threads that want to draw wait forever from now on.
void TakeOver();
}  // namespace Dolphin3DS::Display
