// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once
enum class GameQuirk
{
  UsesAXInitialTimeDelay,
  UsesAXWiimoteBiquad,
  UsesAXWiimoteLowPass
};
struct DolphinAnalytics
{
  static DolphinAnalytics& Instance()
  {
    static DolphinAnalytics a;
    return a;
  }
  void ReportGameQuirk(GameQuirk) {}
};
