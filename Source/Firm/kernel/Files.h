// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Files on the SD card, which the ARM9 reads and writes for us (see Mailbox.h), and the 3DS's
// service for them.

#pragma once

#include "Cpu.h"

namespace Firm
{
struct Session;

// Waits for the ARM9's program. Before that, there's nothing that interrupts could tell.
void ConnectToArm9();
// From here on with interrupts, so there have to be threads.
bool MountCard();

// The RomFS image: where it is in physical memory.
void SetRomFs(u32 physical_address, u32 size);

// fs:USER
void HandleFileSystem(Session* session, u32* command);

// For the kernel itself.
bool WriteWholeFile(const char* path, const void* data, u32 size);
// Nothing can be read or written any more after this.
void CloseAllFiles();
}  // namespace Firm
