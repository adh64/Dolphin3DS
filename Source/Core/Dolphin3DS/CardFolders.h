// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Nintendo 3DS: remembers what's in Dolphin's folders on the SD card. Dolphin asks again and again
// whether the same files and folders exist and how large they are, and the SD card takes a few
// milliseconds for each answer.
//
// For the C library, this is a device that stands in front of the SD card's one. There are two more
// differences:
// - Small files come from the SD card as a whole. The C library reads 1 KB at a time.
// - A folder on the SD card isn't open any more when a program goes through it, so it's never
//   deleted while it's open. (The 3DS may take very long for that.)

#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include <sys/iosupport.h>

#include "Common/CommonTypes.h"

namespace Dolphin3DS::CardFolders
{
struct Entry
{
  std::string name;
  bool is_folder = false;
  // Of a file.
  u64 size = 0;
};

// Lists the folder `path`, which starts with a slash. If there's more in it than `max_entries`, the
// list can end anywhere after that. Returns 0, ENOENT if there's no such folder, or another error
// number if it doesn't know. `r` is the one that the device's functions get.
using ListFunction = int (*)(struct _reent* r, const std::string& path, size_t max_entries,
                             std::vector<Entry>* entries);

// Returns a device that asks `card`, and that remembers what's in the folder `root` and in the
// folders below it. All changes in there have to go through the new device, and nobody may rename
// the folders above it. `card` has to stay.
// There can only be one at a time, and no file may be open when it starts to be used.
devoptab_t MakeDevice(const devoptab_t* card, std::string_view root, ListFunction list);
}  // namespace Dolphin3DS::CardFolders
