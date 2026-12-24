// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Dolphin3DS/BusyScreen.h"

#include <chrono>
#include <utility>

#include <fmt/format.h>

#include "Common/CTR/Cores.h"
#include "Common/Logging/Log.h"
#include "Dolphin3DS/CodeInfo.h"
#include "Dolphin3DS/Display.h"
#include "Dolphin3DS/Messages.h"
#include "Dolphin3DS/Storage.h"
#include "Dolphin3DS/UI/Screens.h"
#include "Dolphin3DS/UI/Theme.h"

namespace Dolphin3DS
{
namespace
{
constexpr size_t STACK_SIZE = 32 * 1024;
// Everything else on that core is more urgent.
constexpr int PRIORITY = 0x35;
constexpr std::chrono::milliseconds TIME_PER_PICTURE(50);
// What's done by then doesn't need a screen.
constexpr std::chrono::milliseconds SHORT_TIME(500);
// No step takes this long if everything is all right.
constexpr u64 SLOW_STEP_MS = 10'000;

// What the main thread is waiting for, with a line for somebody who has the source code.
std::string DescribeMainThread(u64 now)
{
  const u32 checksum = CodeInfo::GetChecksum();
  const Storage::CardAccess access = Storage::GetLastCardAccess();
  if (!access.stack)
    return fmt::format("For the developers: build {:08x}\n", checksum);
  const u64 seconds = (now - access.time) / 1000;
  return fmt::format("{}: {}.\nFor the developers: build {:08x}, {}\n", access.what,
                     access.is_waiting ?
                         fmt::format("the SD card hasn't answered for {} seconds", seconds) :
                         fmt::format("the SD card was done with that {} seconds ago", seconds),
                     checksum, CodeInfo::DescribeCalls(access.stack));
}
}  // namespace

BusyScreen::BusyScreen(std::string title, Appears appears)
    : m_title(std::move(title)), m_appears(appears), m_step_start(osGetTime())
{
  m_thread = threadCreate([](void* screen) { static_cast<BusyScreen*>(screen)->Run(); }, this,
                          STACK_SIZE, PRIORITY, Common::CTR::GetHelperCore(), false);
  if (m_thread)
    return;
  WARN_LOG_FMT(COMMON, "The thread for the bottom screen didn't start");
  Draw();
}

BusyScreen::~BusyScreen()
{
  if (!m_thread)
    return;
  m_is_done.Set();
  threadJoin(m_thread, U64_MAX);
  threadFree(m_thread);
}

void BusyScreen::SetStep(std::string step)
{
  {
    std::lock_guard lk(m_lock);
    m_step = std::move(step);
    m_step_start = osGetTime();
  }
  if (!m_thread)
    Draw();
}

void BusyScreen::Run()
{
  if (m_appears == Appears::Later && m_is_done.WaitFor(SHORT_TIME))
    return;
  do
  {
    Draw();
  } while (!m_is_done.WaitFor(TIME_PER_PICTURE));
}

void BusyScreen::Draw()
{
  const u64 now = osGetTime();
  std::string text;
  u64 step_start;
  {
    std::lock_guard lk(m_lock);
    text = m_step;
    step_start = m_step_start;
  }
  std::string details;
  if (now - step_start >= SLOW_STEP_MS)
  {
    if (!text.empty())
      text += '\n';
    text += "This takes longer than usual. If it doesn't go on, a photo of this screen would help.";
    // (What doesn't fit on the screen is left out.)
    details = DescribeMainThread(now) + Messages::GetAlerts();
  }
  UI::DrawBusyMessage(Display::Picture(Display::Screen::Bottom).GetCanvas(),
                      {.icon = UI::Icon::Wait,
                       .color = UI::Theme::ACCENT,
                       .title = m_title,
                       .text = text,
                       .details = details,
                       .buttons = {}},
                      now);
}
}  // namespace Dolphin3DS
