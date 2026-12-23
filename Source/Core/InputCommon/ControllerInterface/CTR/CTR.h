// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>

#include "InputCommon/ControllerInterface/InputBackend.h"

// Nintendo 3DS built-in controls (buttons, Circle Pad, New 3DS C-Stick and ZL/ZR, touch screen).
namespace ciface::CTR
{
constexpr const char* SOURCE_NAME = "CTR";
constexpr const char* DEVICE_NAME = "Nintendo 3DS";

std::unique_ptr<ciface::InputBackend> CreateInputBackend(ControllerInterface* controller_interface);
}  // namespace ciface::CTR
