// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Dolphin3DS/GameScreen.h"

#include <utility>

#include "Common/CTR/Cores.h"
#include "Common/CommonTypes.h"
#include "Common/Logging/Log.h"
#include "Dolphin3DS/Display.h"
#include "Dolphin3DS/Messages.h"

namespace Dolphin3DS
{
namespace
{
constexpr size_t STACK_SIZE = 32 * 1024;
// Everything else on that core is more urgent.
constexpr int PRIORITY = 0x35;

void Draw(const GameScreen::Contents& contents)
{
  Display::Picture picture(Display::Screen::Bottom);
  if (contents.menu)
  {
    UI::DrawRows(picture.GetCanvas(),
                 {.title = "Paused",
                  .note = UI::Shorten(contents.status.title, UI::Font::Text, 216),
                  .buttons = GameMenu::GetButtons()},
                 contents.menu->GetRows(), contents.menu->GetList());
  }
  else if (contents.numbers.empty())
  {
    UI::DrawGameStatus(picture.GetCanvas(), contents.status);
  }
  else
  {
    UI::DrawGameDetails(picture.GetCanvas(), contents.status, contents.numbers,
                        Messages::GetLines());
  }
}
}  // namespace

GameScreen::GameScreen()
{
  m_thread = threadCreate([](void* screen) { static_cast<GameScreen*>(screen)->Run(); }, this,
                          STACK_SIZE, PRIORITY, Common::CTR::GetHelperCore(), false);
  if (!m_thread)
    WARN_LOG_FMT(COMMON, "The thread for the bottom screen didn't start");
}

GameScreen::~GameScreen()
{
  if (!m_thread)
    return;
  {
    std::lock_guard lk(m_lock);
    m_is_stopping = true;
  }
  m_changed.Set();
  threadJoin(m_thread, U64_MAX);
  threadFree(m_thread);
}

void GameScreen::Show(Contents contents)
{
  if (!m_thread)
  {
    Draw(contents);
    return;
  }
  {
    std::lock_guard lk(m_lock);
    m_next = std::move(contents);
  }
  m_changed.Set();
}

void GameScreen::Run()
{
  while (true)
  {
    std::optional<Contents> contents;
    {
      std::lock_guard lk(m_lock);
      contents = std::exchange(m_next, std::nullopt);
      if (!contents && m_is_stopping)
        return;
    }
    if (contents)
      Draw(*contents);
    else
      m_changed.Wait();
  }
}
}  // namespace Dolphin3DS
