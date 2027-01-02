// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Dolphin3DS/GameMenu.h"

#include <array>
#include <utility>

#include "Common/CTR/CTRInclude.h"
#include "Dolphin3DS/Menu.h"

namespace Dolphin3DS
{
namespace
{
// In the order of the list.
enum class Item
{
  Continue,
  Boost,
  Details,
  Close,
  Count,
};

constexpr std::array BUTTONS{UI::Button{6, 148, "A Choose"}, UI::Button{166, 148, "B Continue"}};
}  // namespace

GameMenu::GameMenu(const Options& options, bool can_boost)
    : m_options(options), m_can_boost(can_boost), m_list(UI::LIST_AREA, UI::ROW_HEIGHT)
{
  m_list.SetSize(static_cast<size_t>(Item::Count));
}

GameMenu::Action GameMenu::Update()
{
  const u32 keys = hidKeysDown();
  const std::optional<UI::Input::Point> tap = Menu::GetTap();
  const std::optional<size_t> button = tap ? UI::FindButton(BUTTONS, tap->x, tap->y) : std::nullopt;
  if ((keys & KEY_B) != 0 || button == size_t{1})
    return Action::Continue;

  const UI::ScrollList::Event event = m_list.Update(Menu::GetListInput());
  m_has_changed |= event != UI::ScrollList::Event::None;
  if (event == UI::ScrollList::Event::Chosen || button == size_t{0})
    return Choose();
  return Action::None;
}

GameMenu::Action GameMenu::Choose()
{
  m_has_changed = true;
  switch (static_cast<Item>(m_list.GetSelected()))
  {
  case Item::Continue:
    return Action::Continue;
  case Item::Close:
    return Action::Close;
  case Item::Boost:
    m_options.boost = m_can_boost && !m_options.boost;
    break;
  case Item::Details:
    m_options.details = !m_options.details;
    break;
  case Item::Count:
    break;
  }
  return Action::None;
}

bool GameMenu::TakeChange()
{
  return std::exchange(m_has_changed, false);
}

std::vector<UI::Row> GameMenu::GetRows() const
{
  return {
      {"Continue", ""},
      {"Boost", m_can_boost ? std::string(Menu::OnOff(m_options.boost)) : "needs translation"},
      {"Speed and memory lines", std::string(Menu::OnOff(m_options.details))},
      {"Close the game", ""},
  };
}

std::span<const UI::Button> GameMenu::GetButtons()
{
  return BUTTONS;
}
}  // namespace Dolphin3DS
