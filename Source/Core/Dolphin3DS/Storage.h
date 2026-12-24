// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>
#include <string>
#include <string_view>

// Dolphin3DS's RomFS and the SD card folder (layout in Settings.h).
namespace Dolphin3DS::Storage
{
// How to call a file on the SD card on the screen: without the name of the device.
std::string_view GetVisiblePath(std::string_view path);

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
// file in them.
void RemoveUnusedFolders();
}  // namespace Dolphin3DS::Storage
