// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Dolphin3DS/Menu.h"

#include <array>
#include <ctime>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "Common/CTR/CTRInclude.h"
#include "Dolphin3DS/Display.h"
#include "Dolphin3DS/Fatal.h"
#include "Dolphin3DS/Settings.h"
#include "Dolphin3DS/Storage.h"
#include "Dolphin3DS/UI/ScrollList.h"
#include "Dolphin3DS/UI/Theme.h"

namespace Dolphin3DS::Menu
{
namespace
{
using Display::Screen;

// The path of the game that was started last, to select it again.
std::string s_last_game;

// The user's settings, in the order of the list.
enum class Row
{
  GameCode,
  Graphics,
  TwoCores,
  Details,
  Defaults,
  About,
};

std::vector<UI::Setting> MakeSettings(std::string_view about)
{
  return {
      {.icon = UI::Icon::Cpu,
       .name = "Game code",
       .description = "How Dolphin runs the code of a game.",
       .choices = {{"JIT", "Fastest"},
                   {"JIT, compatible", "If a game freezes or crashes"},
                   {"Cached interpreter", "Very slow"},
                   {"Interpreter", "Slowest, only for tests"}},
       .current = static_cast<size_t>(Settings::GetGameCode())},
      {.icon = UI::Icon::Monitor,
       .name = "Graphics",
       .description = "What draws the picture of a game.",
       .choices = {{"3DS GPU", "Fastest"},
                   {"3DS GPU, compatible", "If models look wrong"},
                   {"Software", "Very slow"}},
       .current = static_cast<size_t>(Settings::GetGraphics())},
      {.icon = UI::Icon::Columns,
       .name = "Two cores",
       .description = "Whether a game and its graphics run at the same time.",
       .choices = {{"Always", "Fastest"},
                   {"Always, in step", "If the picture flickers or a game hangs"},
                   {"If stable", "Only games that Dolphin knows to work"}},
       .current = static_cast<size_t>(Settings::GetTwoCores())},
      {.icon = UI::Icon::Gauge,
       .name = "Details in games",
       .description = "Shows what takes the time while you play, and Dolphin's messages.",
       .choices = {{"Off", ""}, {"On", ""}},
       .current = Settings::ShowsDetails() ? size_t{1} : size_t{0}},
      {.icon = UI::Icon::Reset,
       .name = "Default settings",
       .description = "Resets all settings and the controls. Your games and saves stay.",
       .action = "Reset"},
      {.icon = UI::Icon::Info,
       .name = "About Dolphin3DS",
       .description = std::string(about),
       .action = ""},
  };
}

void Apply(Row row, size_t choice)
{
  switch (row)
  {
  case Row::GameCode:
    return Settings::SetGameCode(static_cast<Settings::GameCode>(choice));
  case Row::Graphics:
    return Settings::SetGraphics(static_cast<Settings::Graphics>(choice));
  case Row::TwoCores:
    return Settings::SetTwoCores(static_cast<Settings::TwoCores>(choice));
  case Row::Details:
    return Settings::SetShowsDetails(choice != 0);
  case Row::Defaults:
  case Row::About:
    return;
  }
}

// The time of day. The 3DS's clock runs in local time.
std::string GetClock()
{
  const std::time_t now = std::time(nullptr);
  const std::tm* const time = std::gmtime(&now);
  return time ? fmt::format("{}:{:02}", time->tm_hour, time->tm_min) : std::string();
}

std::optional<UI::Input::Point> GetTouch()
{
  if ((hidKeysHeld() & KEY_TOUCH) == 0)
    return std::nullopt;
  touchPosition touch;
  hidTouchRead(&touch);
  return UI::Input::Point{touch.px, touch.py};
}

UI::Input GetListInput()
{
  const u32 keys = hidKeysDownRepeat();
  return {.up = (keys & KEY_UP) != 0,
          .down = (keys & KEY_DOWN) != 0,
          .is_held = (hidKeysDown() & (KEY_UP | KEY_DOWN)) == 0,
          .page_up = (keys & KEY_L) != 0,
          .page_down = (keys & KEY_R) != 0,
          .choose = (hidKeysDown() & KEY_A) != 0,
          .touch = GetTouch()};
}

// Waits for the next frame, and reads the buttons. Returns false if Dolphin3DS has to end.
bool WaitForInput()
{
  while (aptMainLoop())
  {
    gspWaitForVBlank();
    // (The error screen is up, and waits for START itself.)
    if (Fatal::InProgress())
      continue;
    hidScanInput();
    return true;
  }
  return false;
}

class MainMenu
{
public:
  explicit MainMenu(std::string_view about)
      : m_about(about), m_game_list(UI::LIST_AREA, UI::GAME_ROW_HEIGHT),
        m_setting_list(UI::LIST_AREA, UI::SETTING_ROW_HEIGHT)
  {
  }

  std::optional<GameList::Entry> Run()
  {
    // (It was closed while a game was running.)
    if (aptShouldClose())
      return std::nullopt;

    hidSetRepeatParameters(18, 5);
    FindGames();
    while (WaitForInput())
    {
      if (std::string clock = GetClock(); clock != m_clock)
      {
        m_clock = std::move(clock);
        m_top_changed = true;
      }

      switch (m_page == Page::Games ? UpdateGames() : UpdateSettings())
      {
      case Result::Start:
        s_last_game = m_games[m_game_list.GetSelected()].path;
        return std::move(m_games[m_game_list.GetSelected()]);
      case Result::Exit:
        return std::nullopt;
      case Result::Continue:
        break;
      }
      Draw();
    }
    return std::nullopt;
  }

private:
  enum class Page
  {
    Games,
    Settings,
  };
  enum class Result
  {
    Continue,
    Start,
    Exit,
  };

  void FindGames()
  {
    const std::string selected =
        m_games.empty() ? s_last_game : m_games[m_game_list.GetSelected()].path;
    m_games.clear();
    ShowWelcome();
    ShowBusy("Looking for games", "");
    m_games = GameList::Scan(m_games_folder,
                             [](const std::string& name) { ShowBusy("Looking for games", name); });
    size_t row = 0;
    while (row < m_games.size() && m_games[row].path != selected)
      ++row;
    m_game_list.Select(row < m_games.size() ? row : 0);
    m_game_list.SetSize(m_games.size());
    m_top_changed = m_bottom_changed = true;
  }

  Result UpdateGames()
  {
    const u32 keys = hidKeysDown();
    std::optional<UI::ListButton> button;
    if ((keys & KEY_X) != 0)
      button = UI::ListButton::Settings;
    else if ((keys & KEY_Y) != 0)
      button = UI::ListButton::LookAgain;
    else if ((keys & KEY_START) != 0)
      button = UI::ListButton::Exit;
    else if ((keys & KEY_TOUCH) != 0 && m_games.empty())
      button = UI::FindNoGamesButton(GetTouch()->x, GetTouch()->y);
    else if ((keys & KEY_TOUCH) != 0)
      button = UI::FindGameListButton(GetTouch()->x, GetTouch()->y);

    if (button == UI::ListButton::Settings)
    {
      m_settings = MakeSettings(m_about);
      m_setting_list.SetSize(m_settings.size());
      m_page = Page::Settings;
      m_top_changed = m_bottom_changed = true;
      return Result::Continue;
    }
    if (button == UI::ListButton::LookAgain)
    {
      FindGames();
      return Result::Continue;
    }
    if (button == UI::ListButton::Exit)
      return Result::Exit;

    const UI::ScrollList::Event event = UpdateList(&m_game_list);
    if (m_games.empty())
      return Result::Continue;
    if (button != UI::ListButton::Start && event != UI::ScrollList::Event::Chosen)
      return Result::Continue;
    if (m_games[m_game_list.GetSelected()].platform != "?")
      return Result::Start;
    ShowError("This file can't be read",
              "Dolphin doesn't know its format, or a part of it is missing.", {"B", "Back"}, KEY_B);
    m_bottom_changed = true;
    return Result::Continue;
  }

  Result UpdateSettings()
  {
    const u32 keys = hidKeysDown();
    std::optional<UI::ListButton> button;
    if ((keys & (KEY_B | KEY_X)) != 0)
      button = UI::ListButton::Back;
    else if ((keys & KEY_TOUCH) != 0)
      button = UI::FindSettingsButton(m_settings[m_setting_list.GetSelected()], GetTouch()->x,
                                      GetTouch()->y);
    if (button == UI::ListButton::Back)
    {
      if (std::exchange(m_settings_changed, false))
        Settings::Save();
      m_page = Page::Games;
      m_top_changed = m_bottom_changed = true;
      return Result::Continue;
    }

    const UI::ScrollList::Event event = UpdateList(&m_setting_list);
    const Row row = static_cast<Row>(m_setting_list.GetSelected());
    UI::Setting& setting = m_settings[m_setting_list.GetSelected()];
    const bool is_chosen =
        button == UI::ListButton::Change || event == UI::ScrollList::Event::Chosen;
    if (is_chosen && row == Row::Defaults)
      return AskForDefaults();
    if (setting.choices.empty())
      return Result::Continue;

    const u32 repeated_keys = hidKeysDownRepeat();
    size_t choice = setting.current;
    if (is_chosen || (repeated_keys & KEY_RIGHT) != 0)
      choice = (choice + 1) % setting.choices.size();
    else if ((repeated_keys & KEY_LEFT) != 0)
      choice = (choice + setting.choices.size() - 1) % setting.choices.size();
    if (choice != setting.current)
    {
      setting.current = choice;
      Apply(row, choice);
      m_settings_changed = m_top_changed = m_bottom_changed = true;
    }
    return Result::Continue;
  }

  Result AskForDefaults()
  {
    constexpr std::array BUTTONS{UI::ButtonName{"A", "Reset"}, UI::ButtonName{"B", "Back"}};
    constexpr std::array<u32, 2> KEYS{KEY_A, KEY_B};
    if (Ask({.icon = UI::Icon::Reset,
             .color = UI::Theme::ACCENT,
             .title = "Reset the settings?",
             .text = "All settings and the controls go back to how they were at first. Your games "
                     "and saves stay.",
             .details = {},
             .buttons = BUTTONS},
            KEYS) == size_t{0})
    {
      ShowBusy("Resetting the settings", "");
      Settings::RestoreDefaults();
      m_settings = MakeSettings(m_about);
    }
    m_top_changed = m_bottom_changed = true;
    return Result::Continue;
  }

  // Finds out what has to be drawn again, too.
  UI::ScrollList::Event UpdateList(UI::ScrollList* list)
  {
    const size_t selected = list->GetSelected();
    const UI::ScrollList::Event event = list->Update(GetListInput());
    m_top_changed |= list->GetSelected() != selected;
    m_bottom_changed |= event != UI::ScrollList::Event::None;
    return event;
  }

  void Draw()
  {
    if (std::exchange(m_bottom_changed, false))
    {
      Display::Picture picture(Screen::Bottom);
      if (m_page == Page::Settings)
        UI::DrawSettings(picture.GetCanvas(), m_settings, m_setting_list);
      else if (m_games.empty())
        UI::DrawNoGames(picture.GetCanvas(), Storage::GetVisiblePath(m_games_folder));
      else
        UI::DrawGameList(picture.GetCanvas(), m_games, m_game_list);
    }
    if (std::exchange(m_top_changed, false))
    {
      Display::Picture picture(Screen::Top);
      if (m_page == Page::Settings)
        UI::DrawSettingPage(picture.GetCanvas(), m_settings[m_setting_list.GetSelected()]);
      else if (m_games.empty())
        UI::DrawWelcome(picture.GetCanvas(), m_clock);
      else
        UI::DrawGamePage(picture.GetCanvas(), m_games[m_game_list.GetSelected()], m_clock);
    }
  }

  std::string_view m_about;
  std::string m_games_folder = Settings::GamesDir();
  Page m_page = Page::Games;
  std::vector<GameList::Entry> m_games;
  std::vector<UI::Setting> m_settings;
  UI::ScrollList m_game_list;
  UI::ScrollList m_setting_list;
  std::string m_clock;
  bool m_settings_changed = false;
  bool m_top_changed = true;
  bool m_bottom_changed = true;
};
}  // namespace

std::optional<GameList::Entry> ChooseGame(std::string_view about)
{
  return MainMenu(about).Run();
}

void ShowWelcome()
{
  UI::DrawWelcome(Display::Picture(Screen::Top).GetCanvas(), GetClock());
}

void ShowGame(const GameList::Entry& game)
{
  UI::DrawGamePage(Display::Picture(Screen::Top).GetCanvas(), game, GetClock());
}

void ShowBusy(std::string_view title, std::string_view text)
{
  UI::DrawMessage(Display::Picture(Screen::Bottom).GetCanvas(), {.icon = UI::Icon::Wait,
                                                                 .color = UI::Theme::ACCENT,
                                                                 .title = title,
                                                                 .text = text,
                                                                 .details = {},
                                                                 .buttons = {}});
}

std::optional<size_t> Ask(const UI::Message& message, std::span<const u32> keys)
{
  UI::DrawMessage(Display::Picture(Screen::Bottom).GetCanvas(), message);
  while (WaitForInput())
  {
    const u32 keys_down = hidKeysDown();
    for (size_t i = 0; i < keys.size(); ++i)
    {
      if ((keys_down & keys[i]) != 0)
        return i;
    }
    if ((keys_down & KEY_TOUCH) == 0)
      continue;
    const UI::Input::Point touch = *GetTouch();
    if (const std::optional<size_t> button = UI::FindMessageButton(message, touch.x, touch.y))
      return button;
  }
  return std::nullopt;
}

void ShowError(std::string_view title, std::string_view text, UI::ButtonName button, u32 key)
{
  Ask({.icon = UI::Icon::Warning,
       .color = UI::Theme::WARNING,
       .title = title,
       .text = text,
       .details = {},
       .buttons = {&button, 1}},
      {&key, 1});
}
}  // namespace Dolphin3DS::Menu
