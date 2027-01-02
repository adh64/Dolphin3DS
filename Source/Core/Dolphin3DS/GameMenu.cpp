// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Dolphin3DS/GameMenu.h"

#include <array>
#include <utility>

#include "Common/CTR/CTRInclude.h"
#include "Common/CTR/Firm.h"
#include "Dolphin3DS/Display.h"
#include "Dolphin3DS/Menu.h"
#include "Dolphin3DS/Settings.h"

namespace Dolphin3DS
{
enum class GameMenu::Item
{
  Continue,
  Boost,
  Stretch,
  TopBrightness,
  BottomBrightness,
  Details,
  Close,
};

namespace
{
constexpr std::array BUTTONS{UI::Button{6, 148, "A Choose"}, UI::Button{166, 148, "B Continue"}};

void ChangeBrightness(Display::Screen screen, int step)
{
  const size_t count = Menu::BRIGHTNESS_NAMES.size();
  Settings::SetBrightness(
      screen, static_cast<u32>((Settings::GetBrightness(screen) + count + step) % count));
}

std::string GetBrightnessName(Display::Screen screen)
{
  return std::string(Menu::BRIGHTNESS_NAMES[Settings::GetBrightness(screen)]);
}
}  // namespace

GameMenu::GameMenu(const Options& options, bool can_boost)
    : m_options(options), m_can_boost(can_boost), m_list(UI::LIST_AREA, UI::ROW_HEIGHT)
{
  m_items = {Item::Continue, Item::Boost, Item::Stretch};
  if (Common::CTR::Firm::IsBareMetal())
    m_items.insert(m_items.end(), {Item::TopBrightness, Item::BottomBrightness});
  m_items.insert(m_items.end(), {Item::Details, Item::Close});
  m_list.SetSize(m_items.size());
}

GameMenu::Action GameMenu::Update()
{
  const u32 keys = hidKeysDown();
  const std::optional<UI::Input::Point> tap = Menu::GetTap();
  const std::optional<size_t> button = tap ? UI::FindButton(BUTTONS, tap->x, tap->y) : std::nullopt;
  if ((keys & KEY_B) != 0 || button == size_t{1})
    return Action::Continue;

  const UI::Input input = Menu::GetListInput();
  const UI::ScrollList::Event event = m_list.Update(input);
  m_has_changed |= event != UI::ScrollList::Event::None;
  if (event == UI::ScrollList::Event::Chosen || button == size_t{0})
    return Choose(1);

  const Item item = m_items[m_list.GetSelected()];
  if ((input.left || input.right) && item != Item::Continue && item != Item::Close)
    return Choose(input.right ? 1 : -1);
  return Action::None;
}

GameMenu::Action GameMenu::Choose(int step)
{
  m_has_changed = true;
  switch (m_items[m_list.GetSelected()])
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
  case Item::Stretch:
    Settings::SetStretchesPicture(!Settings::StretchesPicture());
    m_has_changed_settings = true;
    break;
  case Item::TopBrightness:
    ChangeBrightness(Display::Screen::Top, step);
    m_has_changed_settings = true;
    break;
  case Item::BottomBrightness:
    ChangeBrightness(Display::Screen::Bottom, step);
    m_has_changed_settings = true;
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
  std::vector<UI::Row> rows;
  for (const Item item : m_items)
  {
    switch (item)
    {
    case Item::Continue:
      rows.push_back({"Continue", ""});
      break;
    case Item::Boost:
      rows.push_back(
          {"Boost", m_can_boost ? std::string(Menu::OnOff(m_options.boost)) : "needs translation"});
      break;
    case Item::Stretch:
      rows.push_back(
          {"Stretch the top screen", std::string(Menu::OnOff(Settings::StretchesPicture()))});
      break;
    case Item::TopBrightness:
      rows.push_back({"Top screen brightness", GetBrightnessName(Display::Screen::Top)});
      break;
    case Item::BottomBrightness:
      rows.push_back({"Bottom screen brightness", GetBrightnessName(Display::Screen::Bottom)});
      break;
    case Item::Details:
      rows.push_back({"Speed and memory lines", std::string(Menu::OnOff(m_options.details))});
      break;
    case Item::Close:
      rows.push_back({"Close the game", ""});
      break;
    }
  }
  return rows;
}

std::span<const UI::Button> GameMenu::GetButtons()
{
  return BUTTONS;
}
}  // namespace Dolphin3DS
