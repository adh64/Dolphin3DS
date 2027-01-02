// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <vector>

#include "Dolphin3DS/UI/Screens.h"
#include "Dolphin3DS/UI/ScrollList.h"

namespace Dolphin3DS
{
// The menu that HOME opens while a game runs. What it changes in the settings counts at once, but
// Settings::Save() has to write it to the SD card.
class GameMenu
{
public:
  // What can be changed in it. That counts when the game goes on.
  struct Options
  {
    bool boost;
    bool details;
  };
  enum class Action
  {
    None,
    Continue,
    Close,
  };

  GameMenu(const Options& options, bool can_boost);

  // Once per frame, after hidScanInput().
  Action Update();
  const Options& GetOptions() const { return m_options; }
  bool HasChangedSettings() const { return m_has_changed_settings; }

  // Whether it has to be drawn again since the last time this was asked.
  bool TakeChange();
  std::vector<UI::Row> GetRows() const;
  const UI::ScrollList& GetList() const { return m_list; }
  static std::span<const UI::Button> GetButtons();

private:
  enum class Item;

  // Changes the row by this many steps, or does what it stands for.
  Action Choose(int step);

  std::vector<Item> m_items;

  Options m_options;
  bool m_can_boost;
  UI::ScrollList m_list;
  bool m_has_changed = true;
  bool m_has_changed_settings = false;
};
}  // namespace Dolphin3DS
