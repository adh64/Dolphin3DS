// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// A stand-in for the console: the functions of libctru that Dolphin3DS's own screens use, and a
// script that presses the buttons.

#pragma once

#include <functional>
#include <string>
#include <vector>

#include "Common/CTR/CTRInclude.h"
#include "Common/CommonTypes.h"

namespace Console
{
// How much memory the console has for the app.
void SetMemory(u32 megabytes);
// Whether the CIA has Dolphin's own files inside. It does unless this is called.
void SetBundledFiles(bool exist);
// Whether there's enough memory for more threads.
void SetMemoryForThreads(bool exists);

// The script runs on its own thread, but always in turn with the app: whenever the app reads the
// buttons, it waits until the script knows what happens in the next frame.
void Start(std::function<void()> script);

// These are for the script.

// Goes on as if the app ran without the 3DS's own system. (The screens stay as they are.)
void SetBareMetal(bool is_bare_metal);
bool IsBareMetal();

// Lets the app go on for some frames with these buttons held down.
void Hold(u32 keys, int frames);
void Wait(int frames);
// Presses buttons for a moment, or touches the bottom screen.
void Press(u32 keys);
void Touch(int x, int y);
// The HOME button: goes to the HOME Menu, unless the app has it for itself.
void PressHome(int frames = 3);
// Goes to the HOME Menu and back, which leaves nothing on the screens.
void GoHome();
// Closes the app in the HOME Menu.
void Close();

// Saves both screens as FOLDER/NAME.bmp, if there's a folder for it.
void SetPictureFolder(std::string folder);
void SavePicture(const std::string& name);
// The pixels that are on a screen now, as 0xRRGGBB, row by row.
std::vector<u32> GetPixels(gfxScreen_t screen);

// Counts a failure, such as pixels that weren't flushed from the data cache. That also works in the
// processes of the app.
void Fail(const std::string& text);
int GetNumFailures();
}  // namespace Console
