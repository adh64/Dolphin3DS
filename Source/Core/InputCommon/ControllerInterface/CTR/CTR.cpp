// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "InputCommon/ControllerInterface/CTR/CTR.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <string>

#include "Common/CTR/CTRInclude.h"
#include "Common/CTR/InputDebug.h"

#include "Common/CommonTypes.h"
#include "Common/Logging/Log.h"
#include "InputCommon/ControllerInterface/ControllerInterface.h"

namespace ciface::CTR
{
namespace
{
// Usable deflection of the Circle Pad and the New 3DS C-Stick, in hid units.
constexpr ControlState CIRCLE_PAD_RANGE = 150.0;
constexpr ControlState C_STICK_RANGE = 140.0;
// Touch screen position relative to its centre (320x240 pixels), used as a pointer (Wii Remote IR).
constexpr ControlState TOUCH_RANGE_X = 160.0;
constexpr ControlState TOUCH_RANGE_Y = 120.0;

struct State
{
  bool operator==(const State&) const = default;

  u32 held = 0;
  s16 circle_x = 0;
  s16 circle_y = 0;
  s16 cstick_x = 0;
  s16 cstick_y = 0;
  s16 touch_x = 0;
  s16 touch_y = 0;
};

class Button final : public Core::Device::Input
{
public:
  Button(const char* name, const State& state, u32 mask)
      : m_name(name), m_state(state), m_mask(mask)
  {
  }
  std::string GetName() const override { return m_name; }
  ControlState GetState() const override { return (m_state.held & m_mask) != 0; }

private:
  const char* const m_name;
  const State& m_state;
  const u32 m_mask;
};

class Axis final : public Core::Device::Input
{
public:
  Axis(const char* name, const s16& value, ControlState range)
      : m_name(name), m_value(value), m_range(range)
  {
  }
  std::string GetName() const override { return m_name; }
  ControlState GetState() const override
  {
    return std::clamp(ControlState(m_value) / m_range, 0.0, 1.0);
  }

private:
  const char* const m_name;
  const s16& m_value;
  const ControlState m_range;
};

class Device final : public Core::Device
{
public:
  Device()
  {
    // clang-format off
    AddInput(new Button("A",           m_state, KEY_A));
    AddInput(new Button("B",           m_state, KEY_B));
    AddInput(new Button("X",           m_state, KEY_X));
    AddInput(new Button("Y",           m_state, KEY_Y));
    AddInput(new Button("L",           m_state, KEY_L));
    AddInput(new Button("R",           m_state, KEY_R));
    AddInput(new Button("ZL",          m_state, KEY_ZL));
    AddInput(new Button("ZR",          m_state, KEY_ZR));
    AddInput(new Button("Start",       m_state, KEY_START));
    AddInput(new Button("Select",      m_state, KEY_SELECT));
    AddInput(new Button("D-Pad Up",    m_state, KEY_DUP));
    AddInput(new Button("D-Pad Down",  m_state, KEY_DDOWN));
    AddInput(new Button("D-Pad Left",  m_state, KEY_DLEFT));
    AddInput(new Button("D-Pad Right", m_state, KEY_DRIGHT));
    AddInput(new Button("Touch",       m_state, KEY_TOUCH));

    AddInput(new Axis("Circle Pad Left",  m_neg.circle_x, CIRCLE_PAD_RANGE));
    AddInput(new Axis("Circle Pad Right", m_state.circle_x, CIRCLE_PAD_RANGE));
    AddInput(new Axis("Circle Pad Down",  m_neg.circle_y, CIRCLE_PAD_RANGE));
    AddInput(new Axis("Circle Pad Up",    m_state.circle_y, CIRCLE_PAD_RANGE));
    AddInput(new Axis("C-Stick Left",     m_neg.cstick_x, C_STICK_RANGE));
    AddInput(new Axis("C-Stick Right",    m_state.cstick_x, C_STICK_RANGE));
    AddInput(new Axis("C-Stick Down",     m_neg.cstick_y, C_STICK_RANGE));
    AddInput(new Axis("C-Stick Up",       m_state.cstick_y, C_STICK_RANGE));
    AddInput(new Axis("Touch Left",       m_neg.touch_x, TOUCH_RANGE_X));
    AddInput(new Axis("Touch Right",      m_state.touch_x, TOUCH_RANGE_X));
    AddInput(new Axis("Touch Down",       m_neg.touch_y, TOUCH_RANGE_Y));
    AddInput(new Axis("Touch Up",         m_state.touch_y, TOUCH_RANGE_Y));
    // clang-format on
  }

  std::string GetName() const override { return DEVICE_NAME; }
  std::string GetSource() const override { return SOURCE_NAME; }
  int GetSortPriority() const override { return 10; }

  Core::DeviceRemoval UpdateInput() override
  {
    // The frontend calls hidScanInput() once per frame on the main thread; here we only read the
    // latest snapshot from HID shared memory.
    State state;
    state.held = static_cast<u32>(hidKeysHeld());
    Common::CTR::InputDebug::s_keys_held.store(state.held, std::memory_order_relaxed);
    Common::CTR::InputDebug::s_device_reads.fetch_add(1, std::memory_order_relaxed);

    circlePosition circle;
    hidCircleRead(&circle);
    state.circle_x = WithoutNoise(circle.dx, m_state.circle_x);
    state.circle_y = WithoutNoise(circle.dy, m_state.circle_y);

    circlePosition cstick{};
    hidCstickRead(&cstick);  // Reads as zero on an Old 3DS without a Circle Pad Pro.
    state.cstick_x = WithoutNoise(cstick.dx, m_state.cstick_x);
    state.cstick_y = WithoutNoise(cstick.dy, m_state.cstick_y);

    if (state.held & KEY_TOUCH)
    {
      touchPosition touch;
      hidTouchRead(&touch);
      state.touch_x = static_cast<s16>(touch.px - 160);
      state.touch_y = static_cast<s16>(120 - touch.py);
    }

    // A game asks far more often than somebody presses a button.
    m_has_changed_inputs = state != m_state;
    if (!m_has_changed_inputs)
      return Core::DeviceRemoval::Keep;

    m_state = state;
    m_neg.circle_x = static_cast<s16>(-m_state.circle_x);
    m_neg.circle_y = static_cast<s16>(-m_state.circle_y);
    m_neg.cstick_x = static_cast<s16>(-m_state.cstick_x);
    m_neg.cstick_y = static_cast<s16>(-m_state.cstick_y);
    m_neg.touch_x = static_cast<s16>(-m_state.touch_x);
    m_neg.touch_y = static_cast<s16>(-m_state.touch_y);

    return Core::DeviceRemoval::Keep;
  }
  bool MayHaveChangedInputs() const override { return m_has_changed_inputs; }

private:
  // The position of a stick is never quite still. Without these small changes, an emulated Wii
  // Remote can be at rest (see WiimoteEmu::MotionInputs) while nobody touches the C-Stick.
  static s16 WithoutNoise(s16 position, s16 last_position)
  {
    constexpr int CENTER = 8;
    constexpr int NOISE = 2;
    if (std::abs(position) <= CENTER)
      return 0;
    return std::abs(position - last_position) <= NOISE ? last_position : position;
  }

  State m_state;
  State m_neg;  // Negated axes, so each direction is a separate 0..1 input.
  bool m_has_changed_inputs = false;
};

class InputBackend final : public ciface::InputBackend
{
public:
  using ciface::InputBackend::InputBackend;

  void PopulateDevices() override
  {
    GetControllerInterface().RemoveDevice(
        [](const auto* dev) { return dev->GetSource() == SOURCE_NAME; });
    GetControllerInterface().AddDevice(std::make_shared<Device>());
  }
};
}  // namespace

std::unique_ptr<ciface::InputBackend> CreateInputBackend(ControllerInterface* controller_interface)
{
  return std::make_unique<InputBackend>(controller_interface);
}
}  // namespace ciface::CTR
