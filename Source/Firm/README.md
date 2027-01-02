# Dolphin3DS without the 3DS's system

The code in this folder makes `Dolphin3DS.firm` out of the same program that's in the CIA. A `.firm` starts
instead of the 3DS's own system, so Dolphin gets everything that the system keeps for itself otherwise:

| | CIA | `.firm` |
| --- | --- | --- |
| CPU cores | 3 | 4. The sound has one of its own |
| Memory | 178 MB | 256 MB, of which the system in this folder takes less than 1 MB |
| HOME Menu, sleep mode, Rosalina menu | yes | no. Leaving the app restarts the 3DS |
| Sound | DSP, needs `dspfirm.cdc` | The ARM11's own sound channels (CSND), needs nothing |

Nothing in here can write to the 3DS's internal memory (NAND): there's no driver for it. It only uses the SD
card.

[The main readme](../../README.md#install) says how to start it.

## How it works

Dolphin itself doesn't know much about it. It's a normal program for the 3DS's system, built with libctru, and
the small kernel in [`kernel/`](kernel) answers the system calls and the requests to services that it uses.
That's why one build is enough for both, and why an improvement of one is there for the other, too.

A few places in Dolphin do ask, with `Common::CTR::Firm::IsBareMetal()`:

- Which core the sound gets, and which sound output there is.
- Who compiles the game's code: here, the fourth core does most of that, while the game goes on.
- How much memory there is for compiled code. Its file in `Cache/JIT-firm` is a separate one, as it only fits this.
- Where the compiled code that runs most is. The New 3DS has 4 MB of extra memory next to the CPU's own, which its
  system uses to find the player's face. Nothing else reads from there, not even the GPU or the screens. The start
  measures how quick it is, and if it's slower than the main memory, it stays empty. `dolphin.log` has the times:
  `Time to read from memory`.
- Where compiled code sees the emulated console's memory: at the same addresses as on the console
  (`MemoryManager::MapForCode()`). It's the same memory twice, at the same place within 1 MiB, so that the CPU's caches
  don't mix it up.
- Where the pictures for the screens are. Here it's video memory: while both displays read from main memory, they got
  parts of each other's picture on a real 3DS.
- What the log says.

| File | What it does |
| --- | --- |
| `kernel/Main.cpp` | The start, step by step. Each step is on the top screen, so that a photo shows where it stopped |
| `kernel/Start.s`, `Vectors.s` | The first instructions of each core, and where exceptions, interrupts and system calls arrive |
| `kernel/Interrupts.cpp` | Wakes up the other three cores, sets the CPU to 804 MHz, and hands out interrupts |
| `kernel/Memory.cpp` | Page tables, free memory, L1 and L2 caches |
| `kernel/Scheduler.cpp` | Threads with priorities on four cores, and everything that they can wait for |
| `kernel/Syscalls.cpp` | The system calls |
| `kernel/Services.cpp` | The requests to services: GPU, buttons, files, and the few others that Dolphin makes |
| `kernel/Files.cpp` | Files on the SD card, through the ARM9, and the RomFS |
| `kernel/Graphics.cpp`, `Screen.cpp` | The GPU's command queue and interrupts, the two screens, and the text of the start |
| `kernel/Input.cpp` | Buttons, sticks, touch screen, battery |
| `kernel/Lights.cpp` | The brightness of both screens |
| `kernel/Sound.cpp` | Two sound channels that play a buffer again and again |
| `kernel/Time.cpp`, `Clock.cpp` | The counter that all times come from, and the date |
| `kernel/CrossCall.cpp` | One core asks the others to do something |
| `kernel/Crash.cpp` | The screen after a crash, and `crash.txt` |
| `kernel/Loader.cpp` | Puts Dolphin and its RomFS where they belong, and starts it |
| `arm9/main.c` | The other CPU. It has the SD card, and does what the kernel asks for in `Mailbox.h` |
| `arm9/Card.c` | The commands of the SD card. Reads and writes of many sectors go in one command |
| `arm9/Disk.c` | What FatFs reads and writes goes through here. It reads ahead, and puts small writes together |
| `arm9/FreeSpace.c` | Looks for free space on the card while there is nothing else to do, as that takes long on large cards |
| `make-firm.py` | Puts both programs, Dolphin and its RomFS into one file |

The drivers for the hardware come from profi200's [libn3ds](https://github.com/profi200/libn3ds), in
[`Externals/libn3ds`](../../Externals/libn3ds).

## The two displays

Whatever starts the `.firm` has turned the screens on already, and they stay on. Each display has a controller that
reads its picture from memory, line by line, and on a real 3DS these two get confused easily: then they show parts of
each other's picture, or one colour. So `Graphics.cpp` keeps to these rules:

- Once the CPU has its final speed, both controllers stop, get reset together with the GPU, and start again.
- After that, a picture's format only changes between two frames.
- The pictures are in video memory.

`dolphin.log` has a line, `Screens:`, with the state of both controllers.

## The GPU's queue

libctru hands over up to three commands at once, such as "draw this list" and "copy the picture to the screen", and
relies on the 3DS's system to run them one after another. Here, `Graphics.cpp` starts each one right away, and a copy
would take whatever has been drawn so far. So in the `.firm`, Dolphin doesn't put the copy into that queue. It copies a
picture when the GPU is done with everything: before the next one starts, or as soon as the main thread notices
(`ShowPicture()` in `Source/Core/VideoBackends/Software/CTRGPU.cpp`). The simulated 3DS counts copies that come too
early, and the `firm` test fails if there are any.

## When a core stops

Cores have to ask each other to clean their caches. If one of them doesn't answer for three seconds, because it's stuck
with its interrupts off, the others would wait forever. Instead, there's a message, "A core doesn't answer". Its number
has the core in the upper half, and the last interrupt that this core has handled in the lower half.

## When a game doesn't start

Until a game has shown its first picture, Dolphin's main thread has to tell the kernel again and again that it still
runs (`SetStillRuns()`). If it doesn't do so for 20 seconds, the top screen shows "Dolphin hangs" and a line for each
thread: its core, whether it's running (R), ready (r) or waiting (W), its priority, where it is, and the newest return
addresses on its stack. The whole list is in `3ds/Dolphin/crash.txt`. `arm-none-eabi-addr2line` finds the places in
`Dolphin3DS.elf`.

## Files that it writes

Besides what [the CIA version](../../README.md#install) has on the SD card, and in the same folder:

- `firm.txt`: the text of the last start that worked.
- `crash.txt`: what the crash screen shows, and more of the stack.

## Testing

`Tools/Dolphin3DS` has a test, `firm`, that starts the whole `.firm` on a PC, goes to the list of games, runs a
small game and crashes on purpose. It simulates four ARM11 cores, the ARM9, the page tables, interrupts and
timers, with stand-ins for the other devices.

It can't show whether the caches, the clock, the GPU, the sound and the SD card of a real 3DS do what this code
expects of them.

## License

The files in this folder and libn3ds are licensed under the GNU General Public License, version 3 or later.
Dolphin's license, version 2 or later, allows that combination, so `Dolphin3DS.firm` as a whole is under
version 3. The CIA has none of this code and stays under version 2 or later.
