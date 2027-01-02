// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Goes through Dolphin3DS's own screens like a user would, with made-up games.
//
//   app FOLDER             makes this folder, which stands for the SD card
//   app FOLDER PICTURES    also saves what's on the screens as .bmp files

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <set>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include <fmt/format.h>

#include "Common/Config/Config.h"
#include "Common/Logging/Log.h"
#include "Core/Config/GraphicsSettings.h"
#include "Core/Config/MainSettings.h"
#include "Core/PowerPC/DrawCode/Skipper.h"
#include "Dolphin3DS/Display.h"
#include "Dolphin3DS/Messages.h"
#include "Dolphin3DS/Settings.h"
#include "app/console.h"
#include "app/discs.h"
#include "app/dolphin.h"

// Main3DS.cpp's main()
int RunApp();

namespace
{
namespace fs = std::filesystem;
namespace Settings = Dolphin3DS::Settings;
using Dolphin3DS::Display::Screen;
using namespace Console;

const std::string ROOT = "sdmc:/3ds/Dolphin/";
const std::string LOG_FILE = ROOT + "Cache/Logs/dolphin.log";

void Check(bool is_right, const std::string& what)
{
  if (!is_right)
    Fail(what);
}

// Everything in a folder. The names of folders end with a slash.
std::set<std::string> List(const std::string& folder)
{
  std::set<std::string> result;
  if (!fs::exists(folder))
    return result;
  for (const fs::directory_entry& entry : fs::recursive_directory_iterator(folder))
    result.insert(fs::relative(entry.path(), folder).string() + (entry.is_directory() ? "/" : ""));
  return result;
}

std::string Read(const std::string& path)
{
  std::ifstream file(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(file), {}};
}

void Write(const std::string& path, std::string_view text)
{
  fs::create_directories(fs::path(path).parent_path());
  std::ofstream(path, std::ios::binary) << text;
}

// Starts the app in a process of its own, as it can only run once in one. The script goes through
// it, and has to end it.
void Run(const std::string& name, const std::function<void()>& script, int expected_exit_code = 0)
{
  std::printf("%s\n", name.c_str());
  std::fflush(stdout);
  const pid_t child = fork();
  if (child == 0)
  {
    alarm(30);
    SetMemory(178);
    Start(script);
    const int exit_code = RunApp();
    std::fflush(stdout);
    std::_Exit(exit_code);
  }
  int status = 0;
  waitpid(child, &status, 0);
  if (WIFSIGNALED(status))
    Fail("The app was stopped by signal " + std::to_string(WTERMSIG(status)));
  else if (WEXITSTATUS(status) != expected_exit_code)
    Fail("The app's exit code is " + std::to_string(WEXITSTATUS(status)));
}

const Discs::Info SONIC{.game_id = "GSNE8P",
                        .internal_name = "SONIC ADVENTURE 2 BATTLE",
                        .title = "SONIC ADVENTURE 2 BATTLE",
                        .maker = "SONICTEAM/SEGA",
                        .hue = 2};
const Discs::Info GALAXY{.game_id = "SB4E01",
                         .internal_name = "SUPER MARIO GALAXY MORE",
                         .title = "Super Mario Galaxy 2",
                         .maker = "",
                         .hue = 4};

void MakeGames()
{
  const std::string games = ROOT + "Games/";
  Discs::MakeGameCubeDisc(games + "sonic.iso", SONIC);
  Discs::MakeWiiDisc(games + "Wii/galaxy.iso", GALAXY);
  Discs::MakeWiiBanner(ROOT + "Saves/Wii/title/00010000/53423445/data/banner.bin", GALAXY);
  // One that Dolphin's list of names doesn't have, with a name that's too long for the screen.
  Discs::MakeGameCubeDisc(games + "stops.gcm",
                          {.game_id = "ZZZE99",
                           .internal_name = "made up",
                           .title = "A game with a name that is so long that it needs two lines",
                           .maker = "Nobody",
                           .hue = 0});
  Write(games + "no start.dol", "");
  Write(games + "freezes.elf", "");
  Write(games + "out of memory.dol", "");
  Write(games + "zz broken.iso", std::string(5000, 'x'));
  Write(games + "readme.txt", "This isn't a game");
  Write(ROOT + "Config/TimePlayed.ini", "[TimePlayed]\nGSNE8P = 8100000\n");
}

// Their order in the list of games, which is sorted by title.
enum Game
{
  STOPS,
  FREEZES,
  NO_START,
  OUT_OF_MEMORY,
  SONIC_ADVENTURE,
  MARIO_GALAXY,
  BROKEN,
};

void StartGame(int from, int to)
{
  for (; from < to; ++from)
    Press(KEY_DOWN);
  Press(KEY_A);
}

// The rows of the menu that HOME opens.
enum GameMenuRow
{
  CONTINUE,
  BOOST,
  STRETCH,
  // Only on bare metal:
  TOP_BRIGHTNESS,
  BOTTOM_BRIGHTNESS,
  // (Two rows higher without those.)
  DETAILS,
  CLOSE,
};

// Opens the menu, and chooses a row.
void ChooseInGame(GameMenuRow row)
{
  PressHome();
  Wait(5);
  const int index = row >= DETAILS && !Console::IsBareMetal() ? row - 2 : row;
  for (int i = 0; i < index; ++i)
    Press(KEY_DOWN);
  Press(KEY_A);
}

void StopGame()
{
  ChooseInGame(CLOSE);
  Wait(5);
  Check(!Emulator::IsRunning(), "The menu has to close the game");
}

void CheckHomeMenu()
{
  const std::vector<u32> top = GetPixels(GFX_TOP);
  const std::vector<u32> bottom = GetPixels(GFX_BOTTOM);
  GoHome();
  Check(top == GetPixels(GFX_TOP) && bottom == GetPixels(GFX_BOTTOM),
        "The same pictures have to be on the screens after the HOME Menu");
}

void TestFirstStart()
{
  Run("The first start", [] {
    Wait(2);
    Check(List(ROOT) == std::set<std::string>{"Cache/", "Config/", "Config/Dolphin.ini",
                                              "Config/GCPadNew.ini", "Config/GFX.ini",
                                              "Config/WiimoteNew.ini", "Games/", "Saves/"},
          "What's on the SD card after the first start");
    SavePicture("no-games");
    CheckHomeMenu();

    // No game to start.
    Press(KEY_A);
    Press(KEY_DOWN);
    MakeGames();
    Press(KEY_Y);
    SavePicture("games-top");
    Press(KEY_START);
  });
  const std::string ini = Read(ROOT + "Config/Dolphin.ini");
  Check(ini.contains("CPUThread = True") && ini.contains("DefaultsVersion = 2"),
        "The first start has to write the defaults into Dolphin.ini");
  Check(Read(ROOT + "Config/GCPadNew.ini").contains("Buttons/A = A\n") &&
            Read(ROOT + "Config/WiimoteNew.ini").contains("Nunchuk/Buttons/C = R\n"),
        "The first start has to write the controls");
  Check(fs::exists(ROOT + "Cache/GameList.bin"), "The list of games has to be kept");
}

void TestSlowStart()
{
  Emulator::SetStartUpWork([] {
    const std::vector<u32> nothing = GetPixels(GFX_BOTTOM);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    Check(nothing == GetPixels(GFX_BOTTOM), "Nothing may flash up if the start is quick");
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    const std::vector<u32> picture = GetPixels(GFX_BOTTOM);
    Check(picture != nothing, "The screen has to say that Dolphin3DS starts");
    svcSleepThread(500'000'000);
    SavePicture("starting");
    const std::vector<u32> next_picture = GetPixels(GFX_BOTTOM);
    Check(picture != next_picture, "Something has to move while Dolphin3DS starts");
    // Compare a part of the screen without the bar that moves.
    const auto get_message = [](const std::vector<u32>& pixels) {
      return std::vector<u32>(pixels.begin(), pixels.begin() + 200 * 320);
    };
    Check(get_message(picture) == get_message(next_picture), "Only the bar has to move at first");
    svcSleepThread(13'000'000'000);
    SavePicture("starting-slowly");
    Check(get_message(picture) != get_message(GetPixels(GFX_BOTTOM)),
          "If the start takes too long, the screen has to say more about it");
  });
  Run("A start that takes long", [] {
    Wait(2);
    Press(KEY_START);
  });
  Emulator::SetStartUpWork(nullptr);
}

void TestGameList()
{
  Run("The list of games", [] {
    Wait(2);
    for (int i = 0; i < 4; ++i)
      Press(KEY_DOWN);
    SavePicture("games-sonic");
    Press(KEY_DOWN);
    SavePicture("games-galaxy");
    // To the end, and around to the start.
    Press(KEY_DOWN);
    SavePicture("games-end");
    Press(KEY_DOWN);
    Press(KEY_UP);
    Press(KEY_A);
    SavePicture("unreadable");
    Check(!Emulator::IsRunning() && Emulator::GetNumStarts() == 0, "The broken file can't start");
    // By touch: the third row in view, once to select it, once more to start it.
    Press(KEY_L);
    Press(KEY_L);
    Touch(150, 110);
    SavePicture("games-touched");
    Check(Emulator::GetNumStarts() == 0, "The first touch only selects a game");
    Touch(150, 110);
    SavePicture("no-start");
    Check(Emulator::GetNumStarts() == 1 && Emulator::GetGame().ends_with("no start.dol"),
          "The second touch has to start it");
    Press(KEY_A);
    // The file is gone by now.
    fs::rename(ROOT + "Games/freezes.elf", "freezes.elf");
    Press(KEY_UP);
    Press(KEY_A);
    SavePicture("gone");
    Check(Emulator::GetNumStarts() == 1, "A file that's gone can't start");
    Press(KEY_A);
    fs::rename("freezes.elf", ROOT + "Games/freezes.elf");
    Press(KEY_START);
  });
  Check(Read(LOG_FILE).contains("This made-up game doesn't start"),
        "The log has to say why a game didn't start");
}

// A thread writes the log, so it can take a moment until something is in there.
std::string WaitForLog(std::string_view text)
{
  std::string log;
  for (int i = 0; i < 2000 && !(log = Read(LOG_FILE)).contains(text); ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  return log;
}

bool WaitUntilLogIsGone()
{
  for (int i = 0; i < 2000 && fs::exists(LOG_FILE); ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  return !fs::exists(LOG_FILE);
}

// The file only has this session, from the first game or error on.
void TestLog()
{
  Write(LOG_FILE, "The last session");
  Run("A session without a game", [] {
    Wait(2);
    Check(WaitUntilLogIsGone(), "The start has to delete the log of the last session");
    Press(KEY_DOWN);
    Press(KEY_X);
    Press(KEY_B);
    Press(KEY_START);
  });
  Check(!fs::exists(LOG_FILE), "Without a game or an error, there's no log");
  Write(LOG_FILE, "The last session");
  Run("A session that ends at once", [] { Press(KEY_START); });
  Check(!fs::exists(LOG_FILE), "Even the shortest session has to delete the log of the last one");
  Write(LOG_FILE, "The last session");
  Run("A session with a game", [] {
    Wait(2);
    StartGame(0, SONIC_ADVENTURE);
    const std::string log = WaitForLog("Getting ready for games took");
    const size_t start = log.find("The start of Dolphin3DS took");
    Check(!log.contains("The last session") && start < log.find("Dolphin3DS, code") &&
              log.contains("Getting ready for games took"),
          "The log has to have everything since the start, but nothing of the last session");
    StopGame();
    Press(KEY_START);
  });
  Run("An error before the first game", [] {
    Wait(2);
    ERROR_LOG_FMT(COMMON, "This is an error");
    const std::string log = WaitForLog("This is an error");
    Check(log.contains("The start of Dolphin3DS took") && log.contains("This is an error"),
          "An error has to be in the log at once, with what came before");
    Press(KEY_START);
  });
  Check(fs::exists(LOG_FILE), "The log has to stay until the next start");
  SetMemoryForThreads(false);
  Run("An error when there's no memory for the log's thread", [] {
    Wait(2);
    Check(Read(LOG_FILE).contains("This is an error"), "Nothing can delete the log yet");
    ERROR_LOG_FMT(COMMON, "This is the first error");
    SetMemoryForThreads(true);
    ERROR_LOG_FMT(COMMON, "This is another error");
    const std::string log = WaitForLog("This is another error");
    Check(log.contains("This is the first error") && !log.contains("This is an error"),
          "The first error has to be in the log as soon as there's memory");
    Press(KEY_START);
  });
  SetMemoryForThreads(true);

  constexpr int NUM_THREADS = 4;
  constexpr int NUM_MESSAGES = 500;
  Run("Many messages from several threads", [] {
    Wait(2);
    std::vector<std::thread> threads;
    for (int thread = 0; thread < NUM_THREADS; ++thread)
    {
      threads.emplace_back([thread] {
        for (int i = 0; i < NUM_MESSAGES; ++i)
          ERROR_LOG_FMT(COMMON, "Message {} of thread {}!", i, thread);
      });
    }
    for (std::thread& thread : threads)
      thread.join();
    Press(KEY_START);
  });
  const std::string log = Read(LOG_FILE);
  bool has_all = true;
  for (int thread = 0; thread < NUM_THREADS; ++thread)
  {
    size_t position = 0;
    for (int i = 0; i < NUM_MESSAGES && has_all; ++i)
    {
      position = log.find(fmt::format("Message {} of thread {}!\n", i, thread), position);
      has_all = position != log.npos;
    }
  }
  Check(has_all, "The log has to have all messages, those of each thread in their order");
}

void TestSettings()
{
  Console::SetBareMetal(true);
  Run("The settings", [] {
    Wait(2);
    const std::array<u32, 2>& brightness = Emulator::s_brightness;
    Check(brightness[0] == 6 && brightness[1] == 6, "The screens have to be as bright as possible");
    Press(KEY_X);
    SavePicture("settings");
    Press(KEY_RIGHT);
    Check(Settings::GetResolution() == Settings::Resolution::Wide, "Resolution by button");
    Press(KEY_DOWN);
    Press(KEY_A);
    Check(Settings::StretchesPicture() && Emulator::s_is_stretched, "Stretching by button");
    Press(KEY_DOWN);
    Press(KEY_RIGHT);
    Check(Settings::GetBrightness(Screen::Top) == 0 && brightness[0] == 1,
          "A screen that's off in games has to be a bit bright in the settings");
    SavePicture("settings-brightness");
    Press(KEY_DOWN);
    Press(KEY_LEFT);
    Press(KEY_LEFT);
    Check(Settings::GetBrightness(Screen::Bottom) == 4 && brightness[1] == 4,
          "Brightness of the bottom screen by button");
    Press(KEY_DOWN);
    // Once around, and one further.
    for (int i = 0; i < 5; ++i)
      Press(KEY_RIGHT);
    Check(Settings::GetGameCode() == Settings::GameCode::CompatibleJit, "Game code by button");
    Press(KEY_DOWN);
    Press(KEY_LEFT);
    Check(Settings::GetGraphics() == Settings::Graphics::Software, "Graphics by button");
    Press(KEY_DOWN);
    Press(KEY_A);
    Check(Settings::GetTwoCores() == Settings::TwoCores::InStep, "Two cores by button");
    SavePicture("settings-changed");
    Press(KEY_DOWN);
    Press(KEY_A);
    Check(!Settings::ReadsVerticesFaster(), "Reading vertices by button");
    SavePicture("settings-vertices");
    Press(KEY_DOWN);
    Check(!Settings::KeepsSoundInPace(), "The new sound has to be off at first");
    Press(KEY_A);
    Check(Settings::KeepsSoundInPace(), "Smooth sound by button");
    SavePicture("settings-sound");
    Press(KEY_DOWN);
    Touch(60, 220);
    Check(Settings::ShowsDetails(), "Details by touch");
    Check(!Read(ROOT + "Config/Dolphin.ini").contains("ShowDetails = True"),
          "The settings are only saved at the end");
    Press(KEY_B);
    Check(Read(ROOT + "Config/Dolphin.ini").contains("ShowDetails = True"),
          "The settings have to be saved");
    Press(KEY_START);
  });
  Run("The settings after another start", [] {
    Wait(2);
    Check(Settings::GetGameCode() == Settings::GameCode::CompatibleJit &&
              Settings::GetGraphics() == Settings::Graphics::Software &&
              Settings::GetTwoCores() == Settings::TwoCores::InStep &&
              !Settings::ReadsVerticesFaster() && Settings::ShowsDetails() &&
              Settings::GetResolution() == Settings::Resolution::Wide &&
              Settings::StretchesPicture() && Emulator::s_is_stretched &&
              Settings::GetBrightness(Screen::Top) == 0 &&
              Settings::GetBrightness(Screen::Bottom) == 4,
          "The settings have to be the same again");
    Check(Emulator::s_brightness == std::array<u32, 2>{1, 4},
          "The brightness has to be set at the start");
    Press(KEY_X);
    Press(KEY_UP);
    SavePicture("about");
    Press(KEY_A);
    Press(KEY_UP);
    Press(KEY_A);
    SavePicture("defaults");
    CheckHomeMenu();
    Press(KEY_B);
    Check(Settings::ShowsDetails(), "B has to leave the settings as they are");
    Press(KEY_A);
    Press(KEY_A);
    Check(Settings::GetGameCode() == Settings::GameCode::Jit &&
              Settings::GetGraphics() == Settings::Graphics::Gpu &&
              Settings::GetTwoCores() == Settings::TwoCores::Always &&
              Settings::ReadsVerticesFaster() && !Settings::ShowsDetails() &&
              Settings::GetResolution() == Settings::Resolution::Normal &&
              !Settings::StretchesPicture() && Emulator::s_brightness == std::array<u32, 2>{6, 6},
          "The settings have to be the defaults again");
    Press(KEY_B);
    Close();
  });
  Run("Screen settings in a game", [] {
    Wait(2);
    Press(KEY_X);
    Press(KEY_A);
    Press(KEY_DOWN);
    Press(KEY_DOWN);
    Press(KEY_RIGHT);
    Press(KEY_B);
    const std::array<u32, 2>& brightness = Emulator::s_brightness;
    StartGame(0, SONIC_ADVENTURE);
    Wait(60);
    Check(gfxIsWide(), "The top screen has to show 800 pixels in a line");
    Check(brightness[0] == 0 && brightness[1] == 6, "The top screen has to be off in the game");
    SavePicture("playing-wide");
    ChooseInGame(TOP_BRIGHTNESS);
    Check(brightness[0] == 1, "The menu has to light up the screen");
    Press(KEY_RIGHT);
    Press(KEY_LEFT);
    Press(KEY_LEFT);
    Press(KEY_LEFT);
    Check(Settings::GetBrightness(Screen::Top) == 6, "Left and right have to go through the steps");
    Press(KEY_LEFT);
    SavePicture("home-menu-brightness");
    Press(KEY_B);
    Wait(5);
    Check(brightness[0] == 5, "The brightness has to stay when the game goes on");
    ChooseInGame(STRETCH);
    Press(KEY_B);
    Check(Emulator::s_is_stretched, "The menu has to stretch the picture");
    StopGame();
    Check(!gfxIsWide(), "The list of games needs the top screen as usual");
    const std::string file = Read(ROOT + "Config/Dolphin.ini");
    Check(file.contains("TopBrightness = 5") && file.contains("StretchTopScreen = True"),
          "What the menu has changed has to be saved after the game");
    Press(KEY_X);
    for (int i = 0; i < 2; ++i)
      Press(KEY_UP);
    Press(KEY_A);
    Press(KEY_A);
    Press(KEY_B);
    Press(KEY_START);
  });
  Console::SetBareMetal(false);
}

void TestPlaying(bool is_bare_metal)
{
  Run(is_bare_metal ? "Playing on bare metal" : "Playing", [is_bare_metal] {
    using DrawCode::Skipper;
    using DrawCode::State;
    Wait(2);
    Console::SetBareMetal(is_bare_metal);
    StartGame(0, SONIC_ADVENTURE);
    Check(Emulator::IsRunning() && Emulator::GetGame().ends_with("sonic.iso"),
          "A has to start the selected game");
    SavePicture("playing-start");
    Wait(400);
    SavePicture("playing");
    PressHome();
    Wait(5);
    Check(Emulator::IsPaused(), "HOME has to pause the game");
    SavePicture("home-menu");
    Press(KEY_DOWN);
    Press(KEY_A);
    SavePicture("home-menu-boost");
    Check(Emulator::IsPaused() && Skipper::GetState() == State::Off,
          "Boost only changes when the game goes on");
    PressHome();
    Wait(60);
    Check(!Emulator::IsPaused() && Skipper::GetState() == State::Recording,
          "The menu has to switch Boost on");
    SavePicture("playing-learning");
    ChooseInGame(CONTINUE);
    Check(!Emulator::IsPaused() && Skipper::GetState() == State::Recording,
          "Looking at the menu doesn't change Boost");
    Wait(300);
    Check(Skipper::GetState() == State::On, "Boost has to be on");
    SavePicture("playing-boost");
    ChooseInGame(BOOST);
    Press(KEY_B);
    Wait(60);
    Check(!Emulator::IsPaused() && Skipper::GetState() == State::Off,
          "The menu has to switch Boost off");
    ChooseInGame(DETAILS);
    Touch(240, 220);
    Wait(70);
    Check(!Emulator::IsPaused(), "The touch screen has to work in the menu");
    SavePicture("playing-lines");
    ChooseInGame(DETAILS);
    Press(KEY_B);
    // Other buttons are for the game.
    Hold(KEY_START | KEY_A | KEY_B | KEY_X | KEY_SELECT, 100);
    Check(Emulator::IsRunning() && Skipper::GetState() == State::Off,
          "Other buttons are for the game");
    const std::vector<u32> top = GetPixels(GFX_TOP);
    GoHome();
    Check(top == GetPixels(GFX_TOP), "The top screen has to be the game's again");
    Wait(70);
    SavePicture("playing-after-home");
    StopGame();
    SavePicture("after-playing");
    Press(KEY_A);
    Check(Emulator::GetNumStarts() == 2 && Emulator::GetGame().ends_with("sonic.iso"),
          "The game that ran last has to be selected again");
    StopGame();

    StartGame(SONIC_ADVENTURE, MARIO_GALAXY);
    Wait(1500);
    SavePicture("playing-wii");
    // Closed in the HOME Menu while the game is running.
    Close();
  });
  const std::string log = Read(LOG_FILE);
  Check(log.contains("% speed for"), "The log has to say how fast the games were");
  Check(!log.contains("Profile: -"), "The time of the last game mustn't count for the next one");
  Run("Playing with details", [] {
    Wait(2);
    Press(KEY_X);
    for (int i = 0; i < 6; ++i)
      Press(KEY_DOWN);
    Press(KEY_A);
    Press(KEY_X);
    StartGame(0, SONIC_ADVENTURE);
    Wait(1500);
    SavePicture("playing-details");
    StopGame();
    Press(KEY_X);
    for (int i = 0; i < 6; ++i)
      Press(KEY_DOWN);
    Press(KEY_A);
    Press(KEY_B);
    Press(KEY_START);
  });
}

void TestProblems()
{
  SetBundledFiles(false);
  Run("A CIA without Dolphin's own files", [] {
    Wait(2);
    StartGame(0, SONIC_ADVENTURE);
    SavePicture("no-bundled-files");
    Check(Emulator::GetNumStarts() == 0, "No game can start without Dolphin's own files");
    Press(KEY_A);
    Press(KEY_START);
  });
  SetBundledFiles(true);
  Check(Read(LOG_FILE).contains("Dolphin's own files are missing"),
        "The log has to say that Dolphin's own files are missing");
  Run("A game that stops by itself", [] {
    Wait(2);
    StartGame(0, STOPS);
    Wait(300);
    SavePicture("stopped");
    Press(KEY_A);
    SavePicture("after-stopped");
    Press(KEY_START);
  });
  Run("A game that freezes", [] {
    Wait(2);
    StartGame(0, FREEZES);
    Wait(1500);
    SavePicture("frozen");
    StopGame();
    Press(KEY_START);
  });
  Run(
      "No more memory",
      [] {
        Wait(2);
        StartGame(0, OUT_OF_MEMORY);
        Wait(200);
        SavePicture("out-of-memory");
        Hold(KEY_START, 5);
      },
      EXIT_FAILURE);
}

// The SD card as builds from before the new screens have left it.
void TestOldSdCard()
{
  fs::remove_all("sdmc:");
  const std::set<std::string> files{
      "Cache/Boost/GSNE8P.bin",
      "Cache/GameList.txt",
      "Cache/JIT/GSNE8P.bin",
      "Cache/Logs/dolphin.log",
      "Config/Dolphin.ini",
      "Config/Dolphin3DS.defaults-v2",
      "Config/Dolphin3DS.input-v3",
      "Config/Dolphin3DS.jit-v1",
      "Config/Dolphin3DS.speed-v1",
      "Config/Dolphin3DS.speed-v2",
      "Config/GCPadNew.ini",
      "Games/sonic.iso",
      "Load/Textures/GSNE8P/tex1.png",
      "Saves/GC/MemoryCardA.USA.raw",
      "Saves/Wii/shared2/sys/SYSCONF",
  };
  for (const std::string& file : files)
    Write(ROOT + file, "Something");
  Write(ROOT + "Config/Dolphin.ini", "[Core]\nCPUThread = True\nFastDiscSpeed = False\n"
                                     "JITCallingConvention = False\n[Unknown]\nKey = Value\n");
  Write(ROOT + "Config/GCPadNew.ini", "[GCPad1]\nDevice = CTR/0/Nintendo 3DS\nButtons/A = B\n");
  const std::vector<std::string> unused_folders{
      "Cache/Backup",       "Cache/Dump/Audio",    "Cache/Dump/Textures", "Cache/GameCovers",
      "Cache/Maps",         "Cache/Pipes",         "Cache/Redump",        "Cache/SavedAssembly",
      "Cache/ScreenShots",  "Cache/Shaders",       "Cache/Styles",        "Cache/Themes",
      "Config/GraphicMods", "Config/GameSettings", "GBA/Saves",           "Load/DynamicInput",
      "Load/GraphicMods",   "Load/Riivolution",    "Load/WiiSDSync",      "ResourcePacks",
      "Saves/States",       "Saves/Triforce",      "Saves/WFS",
  };
  for (const std::string& folder : unused_folders)
    fs::create_directories(ROOT + folder);
  // The Wii's memory has folders that are meant to be empty.
  fs::create_directories(ROOT + "Saves/Wii/tmp");
  Discs::MakeGameCubeDisc(ROOT + "Games/sonic.iso", SONIC);

  Run("An SD card of an earlier build", [] {
    Wait(2);
    Check(Settings::GetGameCode() == Settings::GameCode::CompatibleJit &&
              !Config::Get(Config::MAIN_FAST_DISC_SPEED),
          "The settings of the earlier build have to stay");
    // (Unused folders go when the app ends after a game.)
    StartGame(0, 0);
    StopGame();
    Press(KEY_START);
  });
  const std::set<std::string> left = List(ROOT);
  for (const std::string& file : files)
  {
    const bool should_be_there =
        !file.starts_with("Config/Dolphin3DS.") && file != "Cache/GameList.txt";
    Check(left.contains(file) == should_be_there,
          file + (should_be_there ? " is gone" : " is still there"));
  }
  for (const std::string& folder : unused_folders)
    Check(!left.contains(folder + "/"), folder + " is still there");
  Check(left.contains("Saves/Wii/tmp/"), "An empty folder of the Wii's memory is gone");
  Check(Read(ROOT + "Config/GCPadNew.ini").contains("Buttons/A = B"),
        "The controls of the earlier build have to stay");
  Check(Read(ROOT + "Config/Dolphin.ini").contains("Key = Value"),
        "Settings that Dolphin3DS doesn't know have to stay");
}

// Since version 2 of the defaults, SELECT is the Wii Remote's minus button, too.
void TestMinusButton()
{
  const std::string dolphin_ini = "[Core]\nCPUThread = True\nFastDiscSpeed = False\n"
                                  "[Dolphin3DS]\nDefaultsVersion = 1\n";
  for (const auto& [before, after] :
       {std::pair{"Buttons/- = ZL", "Buttons/- = Select | ZL"}, {"Buttons/- = X", "Buttons/- = X"}})
  {
    Write(ROOT + "Config/Dolphin.ini", dolphin_ini);
    Write(ROOT + "Config/WiimoteNew.ini",
          fmt::format("[Wiimote1]\nDevice = CTR/0/Nintendo 3DS\nButtons/A = B\n{}\n", before));
    Run("Controls of an earlier build", [] {
      Wait(2);
      Check(!Config::Get(Config::MAIN_FAST_DISC_SPEED), "The settings have to stay");
      Press(KEY_START);
    });
    const std::string controls = Read(ROOT + "Config/WiimoteNew.ini");
    Check(controls.contains(after) && controls.contains("Buttons/A = B"),
          "The minus button has to be updated, and nothing else");
    Check(Read(ROOT + "Config/Dolphin.ini").contains("DefaultsVersion = 2"),
          "The new version has to be in Dolphin.ini");
  }
}

// The SD card as the very first builds have left it.
void TestVeryOldSdCard()
{
  fs::remove_all("sdmc:");
  Write(ROOT + "Dolphin3DS.3dsx", "Something");
  Write(ROOT + "Sys/.dolphin3ds-version", "1");
  Write(ROOT + "Sys/GameSettings/GSN.ini", "Something");
  Write(ROOT + "User/Config/GCPadNew.ini",
        "[GCPad1]\nDevice = CTR/0/Nintendo 3DS\nButtons/A = Y\n");
  Write(ROOT + "User/GC/MemoryCardA.USA.raw", "Something");
  Write(ROOT + "User/Wii/title/00010000/53423445/data/save.bin", "Something");
  fs::create_directories(ROOT + "User/Dump/Audio");
  Run("An SD card of a very early build", [] {
    Wait(2);
    SavePicture("very-old-card");
    Press(KEY_START);
  });
  const std::set<std::string> left = List(ROOT);
  Check(left.contains("Saves/GC/MemoryCardA.USA.raw") &&
            left.contains("Saves/Wii/title/00010000/53423445/data/save.bin"),
        "The saves have to move to Saves");
  for (const char* const name : {"Dolphin3DS.3dsx", "Sys/", "User/"})
    Check(!left.contains(name), std::string(name) + " is still there");
}
}  // namespace

int main(int argc, char** argv)
{
  if (argc < 2)
  {
    std::printf("Usage: app FOLDER [PICTURES]\n");
    return 1;
  }
  if (argc >= 3)
  {
    fs::create_directories(argv[2]);
    SetPictureFolder(fs::absolute(argv[2]).string());
  }
  // "sdmc:" and "romfs:" are folders here.
  if (fs::exists(argv[1]) && !fs::is_symlink(fs::path(argv[1]) / "romfs:"))
  {
    std::printf("%s is something else already\n", argv[1]);
    return 1;
  }
  fs::remove_all(argv[1]);
  fs::create_directories(argv[1]);
  fs::current_path(argv[1]);
  fs::create_directory_symlink(ROMFS_DIRECTORY, "romfs:");

  TestFirstStart();
  TestSlowStart();
  TestGameList();
  TestLog();
  TestSettings();
  TestPlaying(false);
  TestPlaying(true);
  TestProblems();
  TestOldSdCard();
  TestMinusButton();
  TestVeryOldSdCard();
  std::printf("%d failures\n", GetNumFailures());
  return GetNumFailures() == 0 ? 0 : 1;
}
