// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// Cache/Logs/dolphin.log: Dolphin's warnings and errors, message boxes included, and reports about
// games, so that problems can be reported along with what led up to them.
//
// The file has only one session. The one of the last session is deleted as soon as the app has
// started. A new one is made when the first game starts, or when there's an error before that, with
// everything that has been logged until then.
//
// A thread on another core writes it, as the SD card takes about a hundredth of a second for each
// message, and up to half a second for a long one.
namespace Dolphin3DS::LogFile
{
// Call while Dolphin's LogManager is there, that is, between UICommon::Init() and Shutdown().
void ListenToLog();
// These have to come after ListenToLog(), and only do something once.
// Deletes the file of the last session. Call when nobody waits for the SD card any more.
void DeleteOldFile();
// Starts to write the file.
void Open();
}  // namespace Dolphin3DS::LogFile
