# The app

Everything that makes an app for the 3DS out of Dolphin's libraries: what DolphinQt is on a PC.
[docs/How-It-Works.md](../../../docs/How-It-Works.md) describes the whole port, and the
[main readme](../../../README.md) how to build it.

| File | What it does |
| --- | --- |
| `Main3DS.cpp` | Starts everything, shows the game list, and runs a game |
| `GameList.cpp` | Finds the games and reads their names |
| `Settings.cpp` | The folders on the SD card, the default settings and controls, and the choices in the game list |
| `Storage.cpp` | Mounts the RomFS with Dolphin's `Sys` folder, and tidies up what older versions left behind |
| `BottomScreen.cpp` | The panel and the messages on the bottom screen |
| `Present.cpp` | Shows the software renderer's picture on the top screen |
| `TraceReport.cpp` | The `Trace:` lines in the log |
| `CpuBenchmark.cpp` | The `CPU speed` lines in the log |
| `ThreadHooks.cpp` | Which core each thread runs on, with which priority and how much stack |
| `HeapCTR.cpp` | The heap, which grows as needed and shares the memory with everything else |
| `HeapCensus.cpp` | Lists what holds the memory when there isn't any left |
| `MemoryMode.cpp` | How much memory the 3DS has given to the app |
| `Fatal.cpp` | The screen with the reason if Dolphin3DS has to stop |
| `Host.cpp` | What Dolphin's core wants to know from its frontend |
| `MbedtlsCTR.cpp` | Random numbers and the time for the bundled mbedtls |
| `resources/` | The CIA's settings (`Dolphin3DS.rsf`), icon and banner, and how its RomFS is made |
