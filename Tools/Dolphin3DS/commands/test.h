// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once
#include <array>
#include <initializer_list>
#include <vector>
#include "Common/CommonTypes.h"
enum : u32
{
  EVENT_DRAW = 1,
  EVENT_COPY,
  EVENT_CLEAR,
  EVENT_FORMAT,
  EVENT_FINISH,
  EVENT_TOKEN,
  EVENT_BBOX,
  EVENT_RESET_QUERY,
  EVENT_UNKNOWN,
  EVENT_ALERT,
};
// With a hash of the whole state at that time.
void Record(std::initializer_list<u32> values);
// Interrupts come some time after the start of what is being read.
u32 EventTime(int cycles);
