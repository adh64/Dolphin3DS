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

// What Dolphin3DS's own screens look like, which is like those of Cemu3DS: the bottom screen has
// everything that can be pressed, and the top screen explains it. Each function draws a whole
// screen. The top screen has 400x240 pixels, the bottom screen 320x240.
namespace Dolphin3DS::UI
{
constexpr int TOP_WIDTH = 400;
constexpr int BOTTOM_WIDTH = 320;
constexpr int SCREEN_HEIGHT = 240;

// All lists are between the line with the title and the buttons, with five rows in view.
constexpr int ROW_HEIGHT = 34;
constexpr Rect LIST_AREA{0, 30, BOTTOM_WIDTH, 5 * ROW_HEIGHT};

// Along the lower edge of the bottom screen, for the buttons and for a finger.
struct Button
{
  int x;
  int width;
  std::string_view text;
};
std::optional<size_t> FindButton(std::span<const Button> buttons, int x, int y);

// A page with a list: its title, a note at the right, and the buttons below it.
struct ListPage
{
  std::string_view title;
  std::string_view note;
  std::span<const Button> buttons;
};

// --- Before a game starts ---

// Top: the selected game. `path` is how the user knows the file.
void DrawGamePage(Canvas& canvas, const GameList::Entry& game, std::string_view path);
// Top: how to get games. `folder` is where they belong.
void DrawNoGamesPage(Canvas& canvas, std::string_view folder);
// Top: nothing but what this is, while Dolphin3DS starts.
void DrawWelcome(Canvas& canvas);
// Top: between the list and the game.
void DrawLoading(Canvas& canvas, std::string_view name);
// Bottom.
void DrawGameList(Canvas& canvas, const ListPage& page, std::span<const GameList::Entry> games,
                  const ScrollList& list);

// A row of the settings, or of the menu during a game.
struct Row
{
  std::string name;
  std::string value;
};
// Bottom.
void DrawRows(Canvas& canvas, const ListPage& page, std::span<const Row> rows,
              const ScrollList& list);
// Top: what the selected setting does. `note` tells where the settings are.
void DrawSettingPage(Canvas& canvas, std::string_view name, std::string_view description,
                     std::string_view note);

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
// In one or two words, and in a short sentence.
std::string_view GetBoostName(Boost boost);
std::string DescribeBoost(Boost boost, int percent);

struct GameStatus
{
  std::string title;
  std::string platform;  // as in GameList::Entry

  // What Dolphin does instead of running the game, if anything ("Loading ..."), and more about it.
  std::string activity;
  std::string activity_text;

  std::optional<int> speed;       // percent
  std::vector<u8> speed_history;  // one per second, oldest first
  int frames_per_second = 0;      // that are shown

  Boost boost = Boost::Off;
  int boost_percent = 0;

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

struct Message
{
  std::string_view title;
  std::string_view text;
  // For people who want to find out what has happened.
  std::string_view details;
};

// Either screen. None of these allocate memory.
void DrawMessage(Canvas& canvas, const Message& message);
// Bottom: what can be done about it. With a message it goes below that.
void DrawButtons(Canvas& canvas, std::span<const Button> buttons, std::string_view hint);
void DrawButtonsBelow(Canvas& canvas, std::span<const Button> buttons);
// Either screen: that something goes on. `time_ms` tells where the bar is.
void DrawBusyMessage(Canvas& canvas, const Message& message, u64 time_ms);
}  // namespace Dolphin3DS::UI
