# The app

Everything that makes an app for the 3DS out of Dolphin's libraries: what DolphinQt is on a PC.
[docs/How-It-Works.md](../../../docs/How-It-Works.md) describes the whole port, and the
[main readme](../../../README.md) how to build it.

| File | What it does |
| --- | --- |
| `Main3DS.cpp` | Starts everything, runs a game, and measures what takes the time |
| `Menu.cpp` | What there is to do without a game: the list of games, the settings, questions and errors |
| `GameList.cpp` | Finds the games, and reads their names and banners |
| `BusyScreen.cpp` | The bottom screen while the app itself is busy. If a step takes too long, it tells which file it's waiting for |
| `GameScreen.cpp` | The bottom screen while a game runs. It's drawn on the helper core, so that the game doesn't have to wait for it |
| `GameMenu.cpp` | The menu that HOME opens in a game |
| `UI/Screens.cpp` | Draws each page |
| `UI/ScrollList.cpp` | Lists for buttons and touch |
| `UI/Canvas.cpp` | Draws text, shapes and pictures into the pixels of a screen |
| `UI/Theme.h` | The colours |
| `Display.cpp` | Both screens, and whose turn it is to draw on them |
| `Messages.cpp` | Dolphin's log and message boxes, for the screens |
| `LogFile.cpp` | Deletes the last session's `dolphin.log`, and writes a new one from the first game or error on, both on another core |
| `Settings.cpp` | The folders on the SD card, the default settings and controls, and what the settings page changes |
| `Storage.cpp` | Mounts the RomFS with Dolphin's `Sys` folder, watches what the app asks the SD card for, and tidies up what older versions left behind |
| `CardFolders.cpp` | Remembers what's in Dolphin's folders on the SD card, which takes long to answer |
| `Present.cpp` | Shows the software renderer's picture on the top screen |
| `TraceReport.cpp` | The `Trace:` lines in the log |
| `ThreadHooks.cpp` | Which core each thread runs on, with which priority and how much stack |
| `HeapCTR.cpp` | The heap, which grows as needed and shares the memory with everything else |
| `HeapCensus.cpp` | Lists what holds the memory when there isn't any left |
| `MemoryMode.cpp` | How much memory the 3DS has given to the app |
| `Fatal.cpp` | The screen with the reason if Dolphin3DS has to stop |
| `CodeInfo.cpp` | The checksum that tells builds apart, and which functions a thread is in |
| `Host.cpp` | What Dolphin's core wants to know from its frontend |
| `MbedtlsCTR.cpp` | Random numbers and the time for the bundled mbedtls |
| `resources/` | The CIA's settings (`Dolphin3DS.rsf`), icon and banner, how its RomFS is made, and the letters for the screens (`ui-fonts.bin`) |

[`Tools/Dolphin3DS`](../../../Tools/Dolphin3DS) has a test that goes through all of these screens on a PC and
can save pictures of them (`app`), and scripts that make `ui-fonts.bin`, `icon.png` and `banner.png`.
