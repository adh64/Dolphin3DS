// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// Cache/Logs/dolphin.log: Dolphin's warnings and errors, message boxes included, and reports about
// games, so that problems can be reported along with what led up to them.
//
// The file has only one session. It's made when the first game starts, or when there's an error
// before that, with everything that has been logged until then. So the log of a session with a
// problem is still there after the app was opened again.
//
// A thread on another core writes it, as the SD card takes about a hundredth of a second for each
// message, and up to half a second for a long one.
namespace Dolphin3DS::LogFile
{
// Call while Dolphin's LogManager is there, that is, between UICommon::Init() and Shutdown().
void ListenToLog();
// Starts to write the file, unless this session already has one. Call after ListenToLog().
void Open();
}  // namespace Dolphin3DS::LogFile
