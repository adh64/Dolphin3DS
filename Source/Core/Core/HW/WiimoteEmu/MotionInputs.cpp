// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/HW/WiimoteEmu/MotionInputs.h"

#include <algorithm>
#include <limits>

#include "InputCommon/ControlReference/ControlReference.h"
#include "InputCommon/ControlReference/ExpressionParser.h"
#include "InputCommon/ControllerEmu/Control/Control.h"
#include "InputCommon/ControllerEmu/ControlGroup/ControlGroup.h"
#include "InputCommon/ControllerEmu/Setting/NumericSetting.h"

namespace WiimoteEmu
{
void MotionInputs::Reset(std::initializer_list<const ControllerEmu::ControlGroup*> groups)
{
  m_groups = groups;
  m_expressions.reset();
}

void MotionInputs::FindControls()
{
  m_controls.clear();
  m_has_changing_settings = false;
  for (const auto* group : m_groups)
  {
    for (const auto& control : group->controls)
    {
      ControlReference* const reference = control->control_ref.get();
      // (Not equal to anything.)
      if (!reference->GetExpression().empty())
        m_controls.push_back({reference, std::numeric_limits<ControlState>::quiet_NaN()});
    }
    m_has_changing_settings |=
        !group->enabled.IsSimpleValue() ||
        std::ranges::any_of(group->numeric_settings,
                            [](const auto& setting) { return !setting->IsSimpleValue(); });
  }
}

bool MotionInputs::AreUnchanged(const u32 other_inputs)
{
  bool are_unchanged = other_inputs == m_other_inputs;
  m_other_inputs = other_inputs;

  const u32 expressions = ciface::ExpressionParser::GetChangeCount();
  if (m_expressions != expressions)
  {
    m_expressions = expressions;
    FindControls();
    are_unchanged = false;
  }
  if (m_has_changing_settings)
    return false;

  for (Control& control : m_controls)
  {
    const ControlState state = control.reference->GetState<ControlState>();
    are_unchanged &= state == control.state;
    control.state = state;
  }
  return are_unchanged;
}
}  // namespace WiimoteEmu
