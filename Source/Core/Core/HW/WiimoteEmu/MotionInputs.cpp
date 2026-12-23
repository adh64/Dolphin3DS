// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/HW/WiimoteEmu/MotionInputs.h"

#include <algorithm>
#include <cstddef>
#include <limits>

#include "InputCommon/ControllerEmu/Control/Control.h"
#include "InputCommon/ControllerEmu/ControlGroup/ControlGroup.h"
#include "InputCommon/ControllerEmu/Setting/NumericSetting.h"

namespace WiimoteEmu
{
void MotionInputs::Reset(std::initializer_list<const ControllerEmu::ControlGroup*> groups)
{
  m_groups = groups;

  size_t control_count = 0;
  m_has_changing_settings = false;
  for (const auto* group : m_groups)
  {
    control_count += group->controls.size();
    m_has_changing_settings |=
        !group->enabled.IsSimpleValue() ||
        std::ranges::any_of(group->numeric_settings,
                            [](const auto& setting) { return !setting->IsSimpleValue(); });
  }
  // Not equal to anything.
  m_states.assign(control_count, std::numeric_limits<ControlState>::quiet_NaN());
}

bool MotionInputs::AreUnchanged(const u32 other_inputs)
{
  if (m_has_changing_settings)
    return false;

  bool are_unchanged = other_inputs == m_other_inputs;
  m_other_inputs = other_inputs;

  auto last_state = m_states.begin();
  for (const auto* group : m_groups)
  {
    for (const auto& control : group->controls)
    {
      const auto state = control->GetState<ControlState>();
      are_unchanged &= state == *last_state;
      *last_state++ = state;
    }
  }
  return are_unchanged;
}
}  // namespace WiimoteEmu
