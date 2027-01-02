// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>

#include "Common/CommonTypes.h"

// Where Dolphin3DS keeps its files, and its settings.
//
// Dolphin's own files (Data/Sys) are in the CIA's RomFS and are read from there, romfs:/Sys/. The
// folder on the SD card only has the user's data:
//
//   sdmc:/3ds/Dolphin/Games/   .iso/.gcm/.rvz/.gcz/.ciso/.wia/.wbfs/.dol/.elf files
//   sdmc:/3ds/Dolphin/Config/  Dolphin.ini and the controls. The user can add GameSettings/ with
//                              other settings for single games.
//   sdmc:/3ds/Dolphin/Saves/   GC/ (memory cards), Wii/ (the Wii's memory)
//   sdmc:/3ds/Dolphin/Cache/   made again when needed, safe to delete
//
// Dolphin has more folders than that, which it would only use for things that Dolphin3DS can't do
// (yet). They have a place in here as well, but aren't created (see also
// Storage::RemoveUnusedFolders()).
namespace Dolphin3DS::Display
{
enum class Screen;
}

namespace Dolphin3DS::Settings
{
std::string RootDir();
std::string UserDir();
std::string GamesDir();
std::string ConfigDir();
std::string SavesDir();
std::string CacheDir();
std::string LoadDir();

// Call right after UICommon::SetUserDirectory(UserDir()). Points Dolphin's user folders at the
// layout above.
void ApplyUserLayout();

// Creates the folders above. Returns false (with a message) if one can't be created.
bool EnsureDirectories(std::string* error);

// Call after UICommon::Init(). Writes settings that suit the 3DS, and the controls, when Dolphin3DS
// runs for the first time.
void ApplyDefaultsOnce();
// The same again, for the user.
void RestoreDefaults();

// The settings on the settings page. They only get written to the SD card by Save(), as that takes
// a moment.
void Save();

enum class GameCode
{
  Jit,
  CompatibleJit,  // Doesn't rely on how games use registers: slower, in case a game misbehaves.
  CachedInterpreter,
  Interpreter,
};
GameCode GetGameCode();
void SetGameCode(GameCode game_code);

enum class Graphics
{
  Gpu,
  CompatibleGpu,  // The CPU does the work for the vertices: slower, in case something looks wrong.
  Software,
};
Graphics GetGraphics();
void SetGraphics(Graphics graphics);

// Whether the game and the video thread run at the same time, each on a core.
enum class TwoCores
{
  Always,    // The game may start its next frame while the last one is still being drawn.
  InStep,    // It waits for the video thread at the end of each frame.
  IfStable,  // Only for the games that Dolphin's own game settings allow it for.
};
TwoCores GetTwoCores();
void SetTwoCores(TwoCores two_cores);

// Whether the GPU may read vertices in a way that's faster if this console's GPU can do it.
bool ReadsVerticesFaster();
void SetReadsVerticesFaster(bool reads_faster);

// Whether the sound of a game that's too slow gets as slow as the game, in its usual pitch.
// Otherwise, short pieces of it play twice.
bool KeepsSoundInPace();
void SetKeepsSoundInPace(bool keeps_pace);

// How many pixels the top screen shows in a line while a game runs.
enum class Resolution
{
  Normal,  // 400
  Wide,    // 800, with the 3DS GPU's renderer
};
Resolution GetResolution();
void SetResolution(Resolution resolution);

// Whether a game's picture fills the whole top screen, whatever its shape is. Counts at once.
bool StretchesPicture();
void SetStretchesPicture(bool stretches);

// The light of a screen: 0 is off, 6 is the brightest (see Display::UpdateBrightness()).
u32 GetBrightness(Display::Screen screen);
void SetBrightness(Display::Screen screen, u32 level);

// Whether the bottom screen says what takes the time while a game runs.
bool ShowsDetails();
void SetShowsDetails(bool shows_details);
}  // namespace Dolphin3DS::Settings
