// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "Common/CommonTypes.h"
#include "Dolphin3DS/GameList.h"
#include "Dolphin3DS/UI/Canvas.h"
#include "Dolphin3DS/UI/ScrollList.h"

// What Dolphin3DS's own screens look like. Each function draws a whole screen. The top screen has
// 400x240 pixels, the bottom screen 320x240.
namespace Dolphin3DS::UI
{
constexpr int TOP_WIDTH = 400;
constexpr int BOTTOM_WIDTH = 320;
constexpr int SCREEN_HEIGHT = 240;

// The part of the bottom screen that the games or settings are in, above the buttons' names.
constexpr Rect LIST_AREA{0, 6, BOTTOM_WIDTH, 202};
constexpr int GAME_ROW_HEIGHT = 44;
constexpr int SETTING_ROW_HEIGHT = 33;
// Of GameList::Entry::small_banner.
constexpr int SMALL_BANNER_WIDTH = 84;
constexpr int SMALL_BANNER_HEIGHT = 28;

// --- Before a game starts ---

// Top: the selected game. `note` is for the corner: the time, or what Dolphin3DS does.
void DrawGamePage(Canvas& canvas, const GameList::Entry& game, std::string_view note);
// Top: nothing but the logo.
void DrawWelcome(Canvas& canvas, std::string_view note);
// Bottom.
void DrawGameList(Canvas& canvas, std::span<const GameList::Entry> games, const ScrollList& list);
void DrawNoGames(Canvas& canvas, std::string_view folder);

struct Choice
{
  std::string name;
  std::string description;
};

struct Setting
{
  Icon icon;
  std::string name;
  std::string description;
  std::vector<Choice> choices;  // none for a row that does something else
  size_t current = 0;
  std::string_view action = "Change";  // the name of the A button, empty if there's nothing to do
};

// Top: what the selected setting does, and its choices.
void DrawSettingPage(Canvas& canvas, const Setting& setting);
// Bottom.
void DrawSettings(Canvas& canvas, std::span<const Setting> settings, const ScrollList& list);

// The names of the buttons at the bottom can be tapped, too.
enum class ListButton
{
  Start,
  Settings,
  LookAgain,
  Exit,
  Change,
  Back,
};
std::optional<ListButton> FindGameListButton(int x, int y);
std::optional<ListButton> FindNoGamesButton(int x, int y);
std::optional<ListButton> FindSettingsButton(const Setting& selected, int x, int y);

// --- While a game runs ---

enum class Boost
{
  Off,
  Watching,  // The game stands still.
  On,
  NothingFound,
  Failed,
  NeedsJit,
};

struct GameStatus
{
  std::string title;
  std::string platform;  // as in GameList::Entry

  // What Dolphin does instead of running the game, if anything ("Starting…").
  std::string activity;

  std::optional<int> speed;       // percent
  std::vector<u8> speed_history;  // one per second, oldest first
  int frames_per_second = 0;      // that are shown

  Boost boost = Boost::Off;
  int boost_percent = 0;

  // Whether the game stops when HOME is held down, and not when it's pressed twice.
  bool can_hold_home = false;

  // The last thing that went wrong, if it's worth a look.
  std::string warning;
};
constexpr size_t SPEED_HISTORY_SIZE = 60;

// Bottom.
void DrawGameStatus(Canvas& canvas, const GameStatus& status);

struct LogLine
{
  enum class Kind
  {
    Note,
    Warning,
    Error,
  };
  Kind kind;
  std::string text;
};

// Bottom: the same for people who want to know what takes the time. The newest line of the log is
// the last one.
void DrawGameDetails(Canvas& canvas, const GameStatus& status, std::span<const std::string> numbers,
                     std::span<const LogLine> log);

// --- Messages ---

struct ButtonName
{
  std::string_view button;
  std::string_view name;
};

struct Message
{
  Icon icon;
  Color color;  // of the icon
  std::string_view title;
  std::string_view text;
  // In small print, for people who want to find out what has happened.
  std::string_view details;
  std::span<const ButtonName> buttons;
};

// Either screen. Doesn't allocate memory.
void DrawMessage(Canvas& canvas, const Message& message);
// The same with a bar that shows that something goes on. `time_ms` tells where it is.
void DrawBusyMessage(Canvas& canvas, const Message& message, u64 time_ms);
// Which of the message's buttons is there.
std::optional<size_t> FindMessageButton(const Message& message, int x, int y);
}  // namespace Dolphin3DS::UI
