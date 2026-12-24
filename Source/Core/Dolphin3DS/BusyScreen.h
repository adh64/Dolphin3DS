// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <mutex>
#include <string>

#include "Common/CTR/CTRInclude.h"
#include "Common/CommonTypes.h"
#include "Common/Event.h"

namespace Dolphin3DS
{
// The bottom screen while Dolphin3DS itself is busy, for as long as this object exists. A thread of
// its own draws it, so there's always something moving. If a step takes much longer than it should,
// the screen also tells what the main thread is waiting for, for a photo.
class BusyScreen
{
public:
  enum class Appears
  {
    AtOnce,
    // Not if it would only flash up for a moment.
    Later,
  };
  explicit BusyScreen(std::string title, Appears appears = Appears::AtOnce);
  ~BusyScreen();
  BusyScreen(const BusyScreen&) = delete;
  BusyScreen(BusyScreen&&) = delete;
  BusyScreen& operator=(const BusyScreen&) = delete;
  BusyScreen& operator=(BusyScreen&&) = delete;

  // What's being done now, for the line under the title.
  void SetStep(std::string step);

private:
  void Run();
  void Draw();

  const std::string m_title;
  const Appears m_appears;
  Thread m_thread;
  Common::Event m_is_done;

  std::mutex m_lock;
  std::string m_step;
  u64 m_step_start;
};
}  // namespace Dolphin3DS
