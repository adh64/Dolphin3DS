// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>
#include <string>
#include <string_view>

#include "Common/CommonTypes.h"

// Dolphin3DS's RomFS and the SD card folder (layout in Settings.h).
namespace Dolphin3DS::Storage
{
// How to call a file on the SD card on the screen: without the name of the device.
std::string_view GetVisiblePath(std::string_view path);

// Comes between the C library and the SD card, for the functions below, and so that a write that
// stores nothing counts as an error. Call before anything else uses the SD card.
void WatchCard();

// What the main thread has asked the SD card for last, in case the app doesn't get any further.
struct CardAccess
{
  std::string what;  // "Opening 3ds/Dolphin/Config/Dolphin.ini"
  u64 time;          // when that was, as osGetTime() says it
  bool is_waiting;   // whether there's no answer yet
  const u32* stack;  // the main thread's stack at that moment, null if there was no request
};
CardAccess GetLastCardAccess();

// How often the SD card has answered the main thread, and how long the main thread waited for that.
struct CardUse
{
  u32 num_answers;
  u64 time_ms;
};
CardUse GetCardUse();

// Whether something couldn't be saved since the last call, as there's no space left.
bool WasCardFull();

// Mounts the CIA's RomFS as romfs:/ so that Dolphin reads romfs:/Sys/ in place.
// Call before anything asks for File::GetSysDirectory(). Returns false if there is none.
bool MountBundledFiles();
void UnmountBundledFiles();

// Earlier builds unpacked Sys/ (and a .3dsx) to sdmc:/3ds/Dolphin and kept the user's data in
// sdmc:/3ds/Dolphin/User/. This moves the user's data to the current layout and deletes the
// unpacked copies and the old .3dsx. Does nothing on an up-to-date SD card. `status` gets a text
// for each step.
void MigrateOldLayout(const std::function<void(const std::string&)>& status);

// Deletes folders that Dolphin or earlier builds created and that nothing uses, unless there's a
// file in them. This isn't urgent, so it's not done while the app starts.
void RemoveUnusedFolders();
}  // namespace Dolphin3DS::Storage
