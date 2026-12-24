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
  u32 num_answers = 0;
  u64 time_ms = 0;
  // The request that took longest.
  u64 longest_ms = 0;
  std::string longest;
};
// Since the last call.
CardUse TakeCardUse();

// Whether something couldn't be saved since the last call, as there's no space left.
bool WasCardFull();

// Mounts the CIA's RomFS as romfs:/, where Dolphin's own files are, unless that's done already.
// Call before anything needs them. Returns false if there is no RomFS.
bool MountBundledFiles();
void UnmountBundledFiles();

// Asks the SD card for everything that is in a folder. After that, nothing needs to ask whether a
// file is there. It takes about as long as trying to open two or three files.
void LookInto(const std::string& folder);

// Earlier builds unpacked Sys/ (and a .3dsx) to sdmc:/3ds/Dolphin and kept the user's data in
// sdmc:/3ds/Dolphin/User/. This moves the user's data to the current layout and deletes the
// unpacked copies and the old .3dsx. Does nothing on an up-to-date SD card. `status` gets a text
// for each step.
void MigrateOldLayout(const std::function<void(const std::string&)>& status);

// Deletes folders that Dolphin or earlier builds created and that nothing uses, unless there's a
// file in them. This isn't urgent, so it's not done while the app starts.
void RemoveUnusedFolders();
}  // namespace Dolphin3DS::Storage
