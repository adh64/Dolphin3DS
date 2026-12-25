// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>
#include <span>

#include "Common/CommonTypes.h"
#include "Core/HW/DVD/DVDInterface.h"
#include "Core/HW/DVD/DVDThread.h"

// What DVDThread needs of the rest of Dolphin.
namespace Console
{
extern DVD::DVDThread* g_dvd_thread;

// What the drive and the memory get from DVDThread.
extern std::function<void(DVD::ReplyType, DVD::DIInterruptType, std::span<const u8>)> g_on_reply;
extern std::function<void(u32 address, std::span<const u8> data)> g_on_copy;

// Goes on until the next timed event, and does it. Returns false if there's none.
bool RunNextEvent();
// For the end of a game.
void ForgetEvents();
}  // namespace Console
