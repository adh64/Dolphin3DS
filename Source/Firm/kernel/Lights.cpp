// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "Lights.h"

#include <algorithm>
#include <iterator>

#include "arm11/drivers/hw_cal.h"
#include "arm11/drivers/lcd.h"
#include "arm11/drivers/mcu.h"

namespace Firm
{
struct Light
{
  u32 screen;
  u8 turn_on;
  u8 turn_off;
  u32 is_off_event;
  // Whatever has started this .firm has turned it on.
  bool is_on;
  u32 level;  // 0xFF: still as it was at the start
  volatile u32 requested;
};
constexpr u32 UNCHANGED = 0xFF;

static Light s_lights[] = {
    {0, MCU_LCD_PWR_TOP_BL_ON, MCU_LCD_PWR_TOP_BL_OFF, MCU_IRQ_TOP_BL_OFF, true, UNCHANGED,
     UNCHANGED},
    {1, MCU_LCD_PWR_BOT_BL_ON, MCU_LCD_PWR_BOT_BL_OFF, MCU_IRQ_BOT_BL_OFF, true, UNCHANGED,
     UNCHANGED},
};

static Abl& GetRegisters(u32 screen)
{
  return screen == 0 ? getLcdRegs()->abl0 : getLcdRegs()->abl1;
}

// For which part of the time the light is on. The calibration has a curve for each screen, from the
// light in candela per square metre to that.
static void SetDuty(u32 screen, u32 level)
{
  const BacklightPwmCalBase& calibration = g_blPwmCal;
  const float light = calibration.lumLevels[std::clamp<u32>(level, 1, BRIGHTEST) - 1];
  // The top screen has a stronger light if it can show 3D pictures. The curves are: bottom, top
  // with flat pictures, top in 3D.
  const u32 model = MCU_getSystemModel();
  const bool has_3d = model != SYS_MODEL_2DS && model != SYS_MODEL_N2DS_XL;
  const float* const curve = calibration.coeffs[screen == 0 && has_3d ? 1 : 0];
  const float value = (curve[0] * light + curve[1]) * light + curve[2];

  Abl& registers = GetRegisters(screen);
  const u32 control = registers.bl_pwm_cnt;
  const u32 steps = ((control & BL_PWM_EN) != 0 ? control & BL_PWM_DENOMINATOR_MASK : 511) + 1;
  const float duty =
      std::max<float>(value, calibration.hwBrightnessMin) * steps / calibration.hwBrightnessBase;
  registers.bl_pwm_duty = static_cast<u32>(duty + 0.5f);
}

static void TurnOn(const Light& light)
{
  // First the signal, then the power: the power chip takes a light without a signal for broken.
  GetRegisters(light.screen).bl_pwm_cnt =
      BL_PWM_EN | BL_PWM_PRESCALER(0) | BL_PWM_DENOMINATOR(0x23E);
  MCU_setLcdPower(light.turn_on);
}

bool SetBrightness(u32 screen, u32 level)
{
  if (screen >= std::size(s_lights) || level > BRIGHTEST)
    return false;
  s_lights[screen].requested = level;
  return true;
}

void UpdateLights(u32 events)
{
  for (Light& light : s_lights)
  {
    // The signal ends when the power is off. (By now, it may be wanted again.)
    if ((events & light.is_off_event) != 0 && !light.is_on)
      GetRegisters(light.screen).bl_pwm_cnt = 0;

    const u32 requested = light.requested;
    if (requested == light.level)
      continue;
    light.level = requested;
    if (requested == 0)
    {
      light.is_on = false;
      MCU_setLcdPower(light.turn_off);
      continue;
    }
    if (!light.is_on)
    {
      light.is_on = true;
      TurnOn(light);
    }
    SetDuty(light.screen, requested);
  }
}

void TurnOnLightForCrash()
{
  Light& light = s_lights[1];
  if (light.is_on)
    return;
  light.is_on = true;
  TurnOn(light);
  SetDuty(light.screen, 3);
}
}  // namespace Firm
