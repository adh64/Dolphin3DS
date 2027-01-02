// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Dolphin3DS/Menu.h"

#include <array>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "Common/CTR/CTRInclude.h"
#include "Common/CTR/Firm.h"
#include "Dolphin3DS/BusyScreen.h"
#include "Dolphin3DS/CodeInfo.h"
#include "Dolphin3DS/Display.h"
#include "Dolphin3DS/Fatal.h"
#include "Dolphin3DS/LogFile.h"
#include "Dolphin3DS/MemoryMode.h"
#include "Dolphin3DS/Settings.h"
#include "Dolphin3DS/Storage.h"
#include "Dolphin3DS/UI/ScrollList.h"

namespace Dolphin3DS::Menu
{
namespace
{
using Display::Screen;

// The path of the game that was started last, to select it again.
std::string s_last_game;

constexpr std::array GAME_BUTTONS{UI::Button{6, 66, "A Start"}, UI::Button{78, 78, "X Settings"},
                                  UI::Button{162, 66, "Y Search"},
                                  UI::Button{234, 80, "START Exit"}};
constexpr std::array SETTING_BUTTONS{UI::Button{6, 148, "A Change"},
                                     UI::Button{166, 148, "B Back"}};
constexpr std::array OK_BUTTON{UI::Button{110, 100, "A OK"}};

// A row of the settings.
struct Option
{
  std::string_view name;
  std::string_view help;
  // What it can be, in the order of the setting's enum. None for a row that does something else.
  std::vector<std::string_view> values;
  size_t (*get)() = nullptr;
  void (*set)(size_t value) = nullptr;
};

constexpr std::string_view RESET = "Reset the settings";
constexpr std::string_view ABOUT = "About Dolphin3DS";

std::vector<Option> MakeOptions()
{
  std::vector<Option> options{
      {"Resolution",
       "How many pixels the top screen shows in a line while a game runs. With 800px a picture is "
       "twice as sharp from left to right, and the graphics chip has twice as much to fill. 400px "
       "is "
       "the fastest. It counts from the next game on, and only if the graphics chip draws.",
       {"400px", "800px"},
       [] { return static_cast<size_t>(Settings::GetResolution()); },
       [](size_t value) { Settings::SetResolution(static_cast<Settings::Resolution>(value)); }},
      {"Stretch the top screen",
       "Pictures of games usually keep their shape, with black bars at the sides or above and "
       "below. "
       "This fills the whole screen instead, so everything looks a bit wider or taller. The HOME "
       "menu can switch it on and off as well.",
       {"off", "on"},
       [] { return static_cast<size_t>(Settings::StretchesPicture()); },
       [](size_t value) { Settings::SetStretchesPicture(value != 0); }}};
  // The 3DS's own system looks after this itself.
  if (Common::CTR::Firm::IsBareMetal())
  {
    options.push_back(
        {"Top screen brightness",
         "How bright the top screen is. 1 to 5 are the steps of the HOME Menu, and max is brighter "
         "than those. With \"off\" the screen only goes dark while a game runs. Less light makes "
         "the battery last longer. The HOME menu in a game can change it as well.",
         {BRIGHTNESS_NAMES.begin(), BRIGHTNESS_NAMES.end()},
         [] { return static_cast<size_t>(Settings::GetBrightness(Screen::Top)); },
         [](size_t value) { Settings::SetBrightness(Screen::Top, static_cast<u32>(value)); }});
    options.push_back(
        {"Bottom screen brightness",
         "How bright the bottom screen is, with the same steps. Touching it works with \"off\" as "
         "well. The HOME menu in a game can change it, too.",
         {BRIGHTNESS_NAMES.begin(), BRIGHTNESS_NAMES.end()},
         [] { return static_cast<size_t>(Settings::GetBrightness(Screen::Bottom)); },
         [](size_t value) { Settings::SetBrightness(Screen::Bottom, static_cast<u32>(value)); }});
  }
  const std::vector<Option> others{
      {"Translate PowerPC code",
       "Turns the code of a game into code for the CPU of the 3DS. This is many times faster than "
       "working through it step by step. \"careful\" is a little slower. Use it if a game freezes "
       "or "
       "crashes. \"cached\" and \"off\" do without the translation, to find out if a problem comes "
       "from it. It counts from the next game on.",
       {"on", "careful", "cached", "off"},
       [] { return static_cast<size_t>(Settings::GetGameCode()); },
       [](size_t value) { Settings::SetGameCode(static_cast<Settings::GameCode>(value)); }},
      {"Draw with the graphics chip",
       "The graphics chip of the 3DS draws the picture of a game. With \"careful\" the CPU works "
       "out "
       "where the corners of all models are, which takes longer. Use it if models look wrong. With "
       "\"off\" the CPU draws everything, which is very slow. It counts from the next game on.",
       {"on", "careful", "off"},
       [] { return static_cast<size_t>(Settings::GetGraphics()); },
       [](size_t value) { Settings::SetGraphics(static_cast<Settings::Graphics>(value)); }},
      {"Draw on the second core",
       "One core of the processor runs the game while another one draws for it. With \"in step\" "
       "the "
       "game waits for the drawing at the end of each picture. Use it if the picture flickers or a "
       "game hangs. \"known games\" only does it for games that Dolphin knows to work that way. It "
       "counts from the next game on.",
       {"on", "in step", "known games"},
       [] { return static_cast<size_t>(Settings::GetTwoCores()); },
       [](size_t value) { Settings::SetTwoCores(static_cast<Settings::TwoCores>(value)); }},
      {"Read vertices faster",
       "The graphics chip has a hidden setting for how it reads the corners of models. Dolphin3DS "
       "tries it before the first game and only uses it if that takes less time and the pictures "
       "stay "
       "the same. Switch it off if models flicker or have holes. It counts from the next game on.",
       {"off", "on"},
       [] { return static_cast<size_t>(Settings::ReadsVerticesFaster()); },
       [](size_t value) { Settings::SetReadsVerticesFaster(value != 0); }},
      {"Smooth sound (new)",
       "Games below full speed make too little sound. Usually, short pieces of it play twice, "
       "which "
       "sounds rough. With \"on\" the sound gets as slow as the game instead and keeps its pitch. "
       "Switch it off if games don't start. It counts from the next game on.",
       {"off", "on"},
       [] { return static_cast<size_t>(Settings::KeepsSoundInPace()); },
       [](size_t value) { Settings::SetKeepsSoundInPace(value != 0); }},
      {"Speed and memory lines",
       "Shows what takes the time while a game runs, how the memory is used, and the newest lines "
       "of "
       "the log on the bottom screen. The HOME menu can switch it on and off as well.",
       {"off", "on"},
       [] { return static_cast<size_t>(Settings::ShowsDetails()); },
       [](size_t value) { Settings::SetShowsDetails(value != 0); }},
      {RESET,
       "All settings and the controls go back to how they were at first. Your games and saves "
       "stay.",
       {}},
      {ABOUT, {}, {}},
  };
  options.insert(options.end(), others.begin(), others.end());
  return options;
}

const std::vector<Option>& GetOptions()
{
  static const std::vector<Option> s_options = MakeOptions();
  return s_options;
}

std::string DescribeBuild()
{
  return fmt::format(
      "GameCube and Wii emulator for the New 3DS, made from Dolphin. It has {} MB of "
      "memory here.\n\nSource code: github.com/adh64/Dolphin3DS\n"
      "Discord: discord.gg/BSwpVhjmMV\n\nBuild {:08x}",
      MemoryMode::Query().app_region_size >> 20, CodeInfo::GetChecksum());
}

std::vector<UI::Row> GetRows()
{
  std::vector<UI::Row> rows;
  for (const Option& option : GetOptions())
  {
    rows.push_back({std::string(option.name),
                    std::string(option.get ? option.values[option.get()] : std::string_view())});
  }
  return rows;
}

std::optional<UI::Input::Point> GetTouch()
{
  if ((hidKeysHeld() & KEY_TOUCH) == 0)
    return std::nullopt;
  touchPosition touch;
  hidTouchRead(&touch);
  return UI::Input::Point{touch.px, touch.py};
}

std::optional<size_t> GetTappedButton(std::span<const UI::Button> buttons)
{
  const std::optional<UI::Input::Point> tap = GetTap();
  return tap ? UI::FindButton(buttons, tap->x, tap->y) : std::nullopt;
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
  MainMenu()
      : m_game_list(UI::LIST_AREA, UI::ROW_HEIGHT), m_option_list(UI::LIST_AREA, UI::ROW_HEIGHT)
  {
    m_option_list.SetSize(GetOptions().size());
  }

  std::optional<GameList::Entry> Run()
  {
    // (It was closed while a game was running.)
    if (aptShouldClose())
      return std::nullopt;

    hidSetRepeatParameters(18, 5);
    FindGames();
    LogFile::DeleteOldFile();
    while (WaitForInput())
    {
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
    {
      BusyScreen screen("Looking for games", BusyScreen::Appears::Later);
      m_games = GameList::Scan(m_games_folder,
                               [&screen](const std::string& name) { screen.SetStep(name); });
    }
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
    const std::optional<size_t> button = GetTappedButton(GAME_BUTTONS);
    if ((keys & KEY_X) != 0 || button == size_t{1})
    {
      m_page = Page::Settings;
      m_top_changed = m_bottom_changed = true;
      return Result::Continue;
    }
    if ((keys & KEY_Y) != 0 || button == size_t{2})
    {
      FindGames();
      return Result::Continue;
    }
    if ((keys & KEY_START) != 0 || button == size_t{3})
      return Result::Exit;

    const UI::ScrollList::Event event = UpdateList(&m_game_list, GetListInput());
    const bool is_chosen = button == size_t{0} || event == UI::ScrollList::Event::Chosen;
    // (The top screen says what's wrong with a file that can't be read.)
    return is_chosen && !m_games.empty() && m_games[m_game_list.GetSelected()].platform != "?" ?
               Result::Start :
               Result::Continue;
  }

  Result UpdateSettings()
  {
    const u32 keys = hidKeysDown();
    const std::optional<size_t> button = GetTappedButton(SETTING_BUTTONS);
    if ((keys & (KEY_B | KEY_X)) != 0 || button == size_t{1})
    {
      if (std::exchange(m_settings_changed, false))
        Settings::Save();
      m_page = Page::Games;
      m_top_changed = m_bottom_changed = true;
      return Result::Continue;
    }

    const UI::Input input = GetListInput();
    const UI::ScrollList::Event event = UpdateList(&m_option_list, input);
    const Option& option = GetOptions()[m_option_list.GetSelected()];
    const bool is_chosen = button == size_t{0} || event == UI::ScrollList::Event::Chosen;
    if (is_chosen && option.name == RESET)
      AskForReset();
    if (!option.set)
      return Result::Continue;

    size_t step = 0;
    if (is_chosen || input.right)
      step = 1;
    else if (input.left)
      step = option.values.size() - 1;
    if (step != 0)
    {
      option.set((option.get() + step) % option.values.size());
      m_settings_changed = m_bottom_changed = true;
    }
    return Result::Continue;
  }

  void AskForReset()
  {
    constexpr std::array BUTTONS{UI::Button{6, 100, "A Reset"}, UI::Button{214, 100, "B Back"}};
    constexpr std::array<u32, 2> KEYS{KEY_A, KEY_B};
    if (Ask({.title = "Reset the settings?",
             .text = "All settings and the controls go back to how they were at first. Your games "
                     "and saves stay.",
             .details = {}},
            BUTTONS, KEYS) == size_t{0})
    {
      const BusyScreen screen("Resetting ...");
      Settings::RestoreDefaults();
    }
    m_top_changed = m_bottom_changed = true;
  }

  // Finds out what has to be drawn again, too.
  UI::ScrollList::Event UpdateList(UI::ScrollList* list, const UI::Input& input)
  {
    const size_t selected = list->GetSelected();
    const UI::ScrollList::Event event = list->Update(input);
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
      {
        UI::DrawRows(picture.GetCanvas(),
                     {.title = "Settings", .note = {}, .buttons = SETTING_BUTTONS}, GetRows(),
                     m_option_list);
      }
      else
      {
        const std::string note = fmt::format("{} found", m_games.size());
        UI::DrawGameList(picture.GetCanvas(),
                         {.title = "Games", .note = note, .buttons = GAME_BUTTONS}, m_games,
                         m_game_list);
      }
    }
    if (std::exchange(m_top_changed, false))
    {
      Display::Picture picture(Screen::Top);
      const Option& option = GetOptions()[m_option_list.GetSelected()];
      if (m_page == Page::Settings)
      {
        UI::DrawSettingPage(picture.GetCanvas(), option.name,
                            option.name == ABOUT ? DescribeBuild() : std::string(option.help),
                            Storage::GetVisiblePath(Settings::ConfigDir()));
      }
      else if (m_games.empty())
      {
        UI::DrawNoGamesPage(picture.GetCanvas(), Storage::GetVisiblePath(m_games_folder));
      }
      else
      {
        const GameList::Entry& game = m_games[m_game_list.GetSelected()];
        UI::DrawGamePage(picture.GetCanvas(), game, Storage::GetVisiblePath(game.path));
      }
    }
  }

  std::string m_games_folder = Settings::GamesDir();
  Page m_page = Page::Games;
  std::vector<GameList::Entry> m_games;
  UI::ScrollList m_game_list;
  UI::ScrollList m_option_list;
  bool m_settings_changed = false;
  bool m_top_changed = true;
  bool m_bottom_changed = true;
};
}  // namespace

std::optional<GameList::Entry> ChooseGame()
{
  return MainMenu().Run();
}

void ShowWelcome()
{
  UI::DrawWelcome(Display::Picture(Screen::Top).GetCanvas());
}

void ShowGame(const GameList::Entry& game)
{
  UI::DrawGamePage(Display::Picture(Screen::Top).GetCanvas(), game,
                   Storage::GetVisiblePath(game.path));
}

std::optional<size_t> Ask(const UI::Message& message, std::span<const UI::Button> buttons,
                          std::span<const u32> keys)
{
  UI::DrawMessage(Display::Picture(Screen::Top).GetCanvas(), message);
  UI::DrawButtons(Display::Picture(Screen::Bottom).GetCanvas(), buttons,
                  buttons.size() == 1 ? "Press A or tap the button to go on." :
                                        "Press a button or tap it.");
  while (WaitForInput())
  {
    const u32 keys_down = hidKeysDown();
    for (size_t i = 0; i < keys.size(); ++i)
    {
      if ((keys_down & keys[i]) != 0)
        return i;
    }
    if (const std::optional<size_t> button = GetTappedButton(buttons))
      return button;
  }
  return std::nullopt;
}

void ShowMessage(std::string_view title, std::string_view text)
{
  constexpr std::array<u32, 1> KEYS{KEY_A};
  Ask({.title = title, .text = text, .details = {}}, OK_BUTTON, KEYS);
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
          .left = (keys & KEY_LEFT) != 0,
          .right = (keys & KEY_RIGHT) != 0,
          .touch = GetTouch()};
}

std::optional<UI::Input::Point> GetTap()
{
  return (hidKeysDown() & KEY_TOUCH) != 0 ? GetTouch() : std::nullopt;
}

std::string_view OnOff(bool is_on)
{
  return is_on ? "on" : "off";
}
}  // namespace Dolphin3DS::Menu
