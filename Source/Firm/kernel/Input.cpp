// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "Input.h"

#include <algorithm>

#include "Clock.h"
#include "Crash.h"
#include "Files.h"
#include "Lights.h"
#include "Scheduler.h"
#include "Services.h"
#include "Time.h"

#include "arm11/drivers/codec.h"
#include "arm11/drivers/hid.h"
#include "arm11/drivers/i2c.h"
#include "arm11/drivers/mcu.h"

namespace Firm
{
constexpr int INPUT_PRIORITY = 0x10;
constexpr u32 INPUT_INTERVAL_US = 4000;
constexpr u32 HEADPHONES_EVERY = 4;
constexpr u32 BATTERY_EVERY = 2500;
constexpr u32 EVENTS_EVERY = 5;
// Programs look at the buttons 60 times a second, and should see every press of HOME.
constexpr u64 MIN_HOME_TIME = 50 * TICKS_PER_MILLISECOND;

// What programs expect from a stick that's pushed all the way.
constexpr s32 STICK_RANGE = 0x9C;
constexpr s32 STICK_THRESHOLD = 40;
constexpr u32 PAD_ENTRIES = 8;

// The bits of the buttons in a program's own numbering.
constexpr u32 BUTTONS = 0xFFF;
constexpr u32 BUTTON_HOME = 1u << 13;  // Common::CTR::Firm::KEY_HOME
constexpr u32 BUTTON_ZL = 1u << 14;
constexpr u32 BUTTON_ZR = 1u << 15;
constexpr u32 STICK_RIGHT = 1u << 28;
constexpr u32 STICK_LEFT = 1u << 29;
constexpr u32 STICK_UP = 1u << 30;
constexpr u32 STICK_DOWN = 1u << 31;
constexpr u32 RIGHT_STICK_SHIFT = 4;  // From those to the ones of the C-stick.

// The pages that programs read. Each part has the ticks of its last two rounds, the newest entry's
// number, and the last entries.
alignas(PAGE_SIZE) static u32 s_page[PAGE_SIZE / sizeof(u32)];
alignas(PAGE_SIZE) static u32 s_right_page[PAGE_SIZE / sizeof(u32)];

constexpr u32 TOUCH = 42;      // Where the touch screen's part starts.
constexpr u32 PAD_FIRST = 10;  // Where the first entries are, from the start of their part.
constexpr u32 TOUCH_FIRST = 8;
constexpr u32 RIGHT_FIRST = 6;

static volatile u32 s_is_ready;
static u32 s_battery;

struct Position
{
  s32 x;
  s32 y;
};

// A new entry in one of the parts. Returns where it is.
static u32* NextEntry(u32* part, u32 first, u32 words, u32* index)
{
  *index = (part[4] + 1) % PAD_ENTRIES;
  if (*index == 0)
  {
    part[2] = part[0];
    part[3] = part[1];
    const u64 now = GetTicks();
    part[0] = static_cast<u32>(now);
    part[1] = static_cast<u32>(now >> 32);
  }
  return &part[first + *index * words];
}

static void FinishEntry(u32* part, u32 index)
{
  MemoryBarrier();
  part[4] = index;
}

static u32 Pack(const Position& position)
{
  return (static_cast<u32>(position.x) & 0xFFFF) | static_cast<u32>(position.y) << 16;
}

static u32 GetDirections(const Position& position)
{
  u32 directions = 0;
  if (position.x >= STICK_THRESHOLD)
    directions |= STICK_RIGHT;
  if (position.x <= -STICK_THRESHOLD)
    directions |= STICK_LEFT;
  if (position.y >= STICK_THRESHOLD)
    directions |= STICK_UP;
  if (position.y <= -STICK_THRESHOLD)
    directions |= STICK_DOWN;
  return directions;
}

// Turns what a stick's sensor says into what programs expect. Every stick rests at a slightly
// different place and goes to a slightly different one, and the 3DS's own calibration is in its
// internal memory, which this program never touches. So the first values count as the middle, and
// the range grows when the stick goes further.
class StickCalibration
{
public:
  StickCalibration(s32 usual_range, s32 max_center) : m_range(usual_range), m_max_center(max_center)
  {
  }

  Position Apply(Position raw)
  {
    constexpr u32 ROUNDS = 16;
    if (m_rounds < ROUNDS)
    {
      ++m_rounds;
      m_sum.x += raw.x;
      m_sum.y += raw.y;
      if (m_rounds == ROUNDS)
      {
        m_center = {m_sum.x / static_cast<s32>(ROUNDS), m_sum.y / static_cast<s32>(ROUNDS)};
        // Somebody already moves it.
        if (std::abs(m_center.x) > m_max_center || std::abs(m_center.y) > m_max_center)
          m_center = {0, 0};
      }
      return {0, 0};
    }
    raw.x -= m_center.x;
    raw.y -= m_center.y;
    m_range = std::max({m_range, std::abs(raw.x), std::abs(raw.y)});
    return {raw.x * STICK_RANGE / m_range, raw.y * STICK_RANGE / m_range};
  }

private:
  s32 m_range;
  s32 m_max_center;
  u32 m_rounds = 0;
  Position m_sum{};
  Position m_center{};
};

static void ReadPadAndTouch(Position* pad, u32* touch, bool* touched)
{
  static StickCalibration s_calibration(1250, 300);
  alignas(4) CdcAdcData data;
  if (!CODEC_getRawAdcData(&data))
    return;
  const u32 x = __builtin_bswap16(data.touchX[0]);
  const u32 y = __builtin_bswap16(data.touchY[0]) & 0xFFF;
  *touched = (x & 0x1000) == 0;
  *touch = (x & 0xFFF) * 320 / 4096 | (y * 240 / 4096) << 16;
  // X is the other way round.
  const Position raw = {2048 - static_cast<s32>(__builtin_bswap16(data.cpadX[0]) & 0xFFF),
                        static_cast<s32>(__builtin_bswap16(data.cpadY[0]) & 0xFFF) - 2048};
  *pad = s_calibration.Apply(raw);
}

static void ReadRightStick(Position* stick, u32* buttons)
{
  static StickCalibration s_calibration(100, 30);
  constexpr u32 NO_REGISTER = 0x100;
  constexpr u8 ALWAYS_SET = 0x80;
  constexpr u8 DEVICE_ZR = 0x02;
  constexpr u8 DEVICE_ZL = 0x04;
  u8 data[7];
  if (!I2C_readArray(I2C_DEV_EXTHID, NO_REGISTER, data, sizeof(data)) ||
      (data[0] & 0xFC) != ALWAYS_SET)
  {
    return;
  }
  *buttons =
      ((data[1] & DEVICE_ZL) != 0 ? BUTTON_ZL : 0) | ((data[1] & DEVICE_ZR) != 0 ? BUTTON_ZR : 0);
  *stick = s_calibration.Apply({static_cast<s8>(data[3]), static_cast<s8>(data[2])});
}

static void ReadBattery()
{
  const u32 percent = MCU_getBatteryLevel();
  s_battery = std::min<u32>(percent / 20 + 1, 5);
}

// The power chip (MCU) tells about the POWER and HOME buttons. Reading its events clears them.
static u32 ReadEvents(bool* home, u64* home_since)
{
  u32 events = 0;
  if (!MCU_readRegArray(MCU_REG_IRQ, &events, sizeof(events)))
    return 0;
  if ((events & (MCU_IRQ_POWER_PRESS | MCU_IRQ_POWER_HELD)) != 0)
  {
    CloseAllFiles();
    PowerOff();
  }
  if ((events & MCU_IRQ_HOME_PRESS) != 0)
  {
    *home = true;
    *home_since = GetTicks();
  }
  if ((events & MCU_IRQ_HOME_RELEASE) != 0)
    *home = false;
  return events;
}

static void RunInput(void*)
{
  MCU_init();
  ReadClock();
  CODEC_init();
  ReadBattery();

  Position pad = {};
  Position right_stick = {};
  u32 touch = 0;
  bool touched = false;
  u32 held = 0;
  u32 right_held = 0;
  bool home = false;
  u64 home_since = 0;
  u64 time = GetTicks();
  for (u32 round = 0;; ++round)
  {
    u32 right_buttons = 0;
    ReadPadAndTouch(&pad, &touch, &touched);
    ReadRightStick(&right_stick, &right_buttons);

    if (round % EVENTS_EVERY == 0)
      UpdateLights(ReadEvents(&home, &home_since));
    const bool shows_home = home || (home_since != 0 && GetTicks() - home_since < MIN_HOME_TIME);

    u32 index;
    const u32 new_held = (static_cast<u32>(REG_HID_PAD) & BUTTONS) | GetDirections(pad) |
                         (shows_home ? BUTTON_HOME : 0);
    u32* entry = NextEntry(s_page, PAD_FIRST, 4, &index);
    entry[0] = new_held;
    entry[1] = new_held & ~held;
    entry[2] = held & ~new_held;
    entry[3] = Pack(pad);
    s_page[7] = new_held;
    held = new_held;
    FinishEntry(s_page, index);

    entry = NextEntry(&s_page[TOUCH], TOUCH_FIRST, 2, &index);
    entry[0] = touched ? touch : 0;
    entry[1] = touched ? 1 : 0;
    FinishEntry(&s_page[TOUCH], index);

    const u32 new_right_held = right_buttons | GetDirections(right_stick) >> RIGHT_STICK_SHIFT;
    entry = NextEntry(s_right_page, RIGHT_FIRST, 4, &index);
    entry[0] = new_right_held;
    entry[1] = new_right_held & ~right_held;
    entry[2] = right_held & ~new_right_held;
    entry[3] = Pack(right_stick);
    right_held = new_right_held;
    FinishEntry(s_right_page, index);

    if (round == PAD_ENTRIES * 2)
      s_is_ready = 1;
    if (round % HEADPHONES_EVERY == 0)
      CODEC_runHeadphoneDetection();
    if (round % BATTERY_EVERY == 0)
      ReadBattery();

    time += static_cast<u64>(INPUT_INTERVAL_US) * TICKS_PER_SECOND / 1'000'000;
    const u64 now = GetTicks();
    if (time < now)
      time = now + TICKS_PER_MILLISECOND;
    SleepUntil(time);
  }
}

void StartInput()
{
  CreateKernelThread("input", RunInput, nullptr, INPUT_PRIORITY, GetCore());
}

bool IsInputReady()
{
  return s_is_ready != 0;
}

u32 GetBatteryLevel()
{
  return s_battery;
}

u32 GetSystemModel()
{
  return MCU_getSystemModel();
}

static u32 ShareMemory(const u32* page)
{
  SharedMemory* const memory = CreateObject<SharedMemory>(ObjectType::SharedMemory);
  memory->physical_address = reinterpret_cast<u32>(page);
  memory->size = PAGE_SIZE;
  return CreateHandle(memory);
}

void HandleButtons(Session*, u32* command)
{
  switch (GetCommandId(command))
  {
  case 0xA:  // GetIPCHandles
    Answer(command, RESULT_OK, 8);
    command[2] = 0;
    command[3] = ShareMemory(s_page);
    for (u32 i = 4; i <= 8; ++i)
      command[i] = CreateHandle(CreateEvent(EventType::OneShot));
    return;
  case 0x15:  // GetGyroscopeLowRawToDpsCoefficient
    Answer(command, RESULT_OK, 2);
    command[2] = 0x41660000;  // 14.375
    return;
  case 0x17:  // GetSoundVolume
    Answer(command, RESULT_OK, 2);
    command[2] = 0x3F;
    return;
  default:  // The motion sensors don't exist here.
    Answer(command, RESULT_OK);
    return;
  }
}

void HandleRightStick(Session*, u32* command)
{
  if (GetCommandId(command) == 0x1)  // GetIPCHandles
  {
    Answer(command, RESULT_OK, 4);
    command[2] = 0;
    command[3] = ShareMemory(s_right_page);
    command[4] = CreateHandle(CreateEvent(EventType::OneShot));
    return;
  }
  Answer(command, RESULT_OK);
}
}  // namespace Firm
