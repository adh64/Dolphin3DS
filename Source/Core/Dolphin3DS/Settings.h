// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>

// Where Dolphin3DS keeps its files, and the defaults it writes on first run.
//
// Dolphin3DS ships as a CIA. Dolphin's support files (Data/Sys) are embedded in its RomFS and read
// in place from romfs:/Sys/. The SD card folder holds only the user's data:
//
//   sdmc:/3ds/Dolphin/Games/            .iso/.gcm/.rvz/.gcz/.ciso/.wia/.wbfs/.dol/.elf files
//   sdmc:/3ds/Dolphin/Config/           Dolphin.ini, controller settings, GameSettings/
//   sdmc:/3ds/Dolphin/Saves/            GC/ (memory cards), Wii/ (NAND), States/ (save states)
//   sdmc:/3ds/Dolphin/Cache/            rebuilt when needed, safe to delete
//   sdmc:/3ds/Dolphin/Load/             mods: Riivolution/, Textures/, GraphicMods/ ...
namespace Dolphin3DS::Settings
{
std::string RootDir();
// romfs:/Sys/ normally; sdmc:/3ds/Dolphin/Sys/ if the CIA was built without RomFS.
std::string SysDir();
bool SysIsBundled();
std::string UserDir();
std::string GamesDir();
std::string ConfigDir();
std::string SavesDir();
std::string CacheDir();
std::string LoadDir();

// Call right after UICommon::SetUserDirectory(UserDir()). Points Dolphin's user folders at the
// layout above.
void ApplyUserLayout();

// Starts a fresh Cache/Logs/dolphin.log. Call before UICommon::Init(), which opens it.
void PrepareLogFile();
// Call after UICommon::Init(): Dolphin's warnings and errors, panic alerts included, go to the log
// file, so a crash can be reported with the messages that led up to it.
void EnableLogFile();

// Creates the folders above. Returns false (with a message) if the Sys files can't be found.
bool EnsureDirectories(std::string* error);

// Call after UICommon::Init(). Writes 3DS-appropriate settings the first time Dolphin3DS runs
// (interpreter CPU core, HLE audio, software renderer, NDSP audio, a 3DS GameCube pad profile).
void ApplyFirstRunDefaults();

// Switches the configured CPU core: JIT -> JIT that doesn't rely on how games use registers
// (slower, in case a game misbehaves) -> cached interpreter -> interpreter -> JIT.
void CycleCPUCore();
const char* CPUCoreName();

// Switches the renderer: 3DS GPU -> 3DS GPU with the vertices on the CPU (slower, in case something
// looks wrong) -> software -> 3DS GPU.
void CycleRenderer();
const char* RendererName();

// Switches how the game and the video thread share the two cores: at the same time for all games,
// and the game may start its next frame while the last one is still being drawn -> it waits for the
// video thread at the end of each frame -> at the same time only for the games that Dolphin's own
// game settings allow it for.
void CycleDualCore();
const char* DualCoreName();
}  // namespace Dolphin3DS::Settings
