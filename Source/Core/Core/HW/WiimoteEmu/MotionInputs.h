// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <initializer_list>
#include <optional>
#include <vector>

#include "Common/CommonTypes.h"
#include "InputCommon/ControllerInterface/CoreDevice.h"

class ControlReference;

namespace ControllerEmu
{
class ControlGroup;
}

namespace WiimoteEmu
{
// The controls that move an emulated controller. Simulating its movements takes a lot of maths, 200
// times per second. While these controls stay as they are and the last movement has ended, the
// controller is at rest: it all comes to the same result again.
class MotionInputs
{
public:
  void Reset(std::initializer_list<const ControllerEmu::ControlGroup*> groups);

  // Reads the controls. Returns whether all of them, and the other inputs that the caller knows,
  // are the same as the last time.
  bool AreUnchanged(u32 other_inputs);

private:
  void FindControls();

  std::vector<const ControllerEmu::ControlGroup*> m_groups;
  struct Control
  {
    ControlReference* reference;
    ControlState state;
  };
  // Without those that aren't set to anything, which is most of them.
  std::vector<Control> m_controls;
  // The expressions that m_controls is about (see ciface::ExpressionParser::GetChangeCount).
  std::optional<u32> m_expressions;
  u32 m_other_inputs = 0;
  // Settings may be expressions that read controls too. That is rare: such a controller never
  // rests.
  bool m_has_changing_settings = true;
};
}  // namespace WiimoteEmu
