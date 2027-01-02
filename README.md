<div align="center">

<img src="docs/images/banner.png" width="400" alt="Dolphin3DS">

# Dolphin3DS

**A port of the GameCube and Wii emulator [Dolphin](https://github.com/dolphin-emu/dolphin) to the New Nintendo 3DS**

[![Release](https://img.shields.io/github/v/release/adh64/Dolphin3DS?label=release)](https://github.com/adh64/Dolphin3DS/releases)
[![Downloads](https://img.shields.io/github/downloads/adh64/Dolphin3DS/total)](https://github.com/adh64/Dolphin3DS/releases)
[![Discord](https://img.shields.io/badge/Discord-join-5865F2?logo=discord&logoColor=white)](https://discord.gg/BSwpVhjmMV)
![Platform](https://img.shields.io/badge/platform-New%203DS%20%2F%20New%202DS%20XL-red)
[![License](https://img.shields.io/badge/license-GPL--2.0--or--later-blue)](COPYING)

[Download](https://github.com/adh64/Dolphin3DS/releases) •
[Discord](https://discord.gg/BSwpVhjmMV) •
[Install](#install) •
[.firm version](#the-firm-version) •
[Boost](#boost) •
[Controls](#controls) •
[Settings](#settings) •
[Troubleshooting](#troubleshooting) •
[Building](#building-from-source) •
[How it works](docs/How-It-Works.md)

</div>

---

Dolphin3DS runs GameCube and Wii games on the 3DS itself. Nothing is streamed from a PC. It's the
real Dolphin with a new JIT that turns the games' PowerPC code into code for the 3DS's ARM11 CPU, and
a new renderer that draws with the 3DS's GPU.

## Features

- **GameCube and Wii games** in one list, with their names, banners and sizes, and how long you've played
  them. All of it works with the buttons and by touch
- **ARM11 JIT** made for the New 3DS: busy code is compiled again along the path that the game really
  takes
- **Compiles each part of a game once:** the compiled code stays on the SD card for the next time
- **3DS GPU renderer:** animated models, lighting, reflections and the GameCube's texture combiners run on
  the 3DS's PICA200
- **Uses three CPU cores:** the game on one, video on the next, sound and disc reads on the third
- **[A `.firm` version](#the-firm-version)** that starts without the 3DS's system, and has all four CPU cores and
  256 MB of RAM for itself
- **[Boost](#boost):** finds out which of a game's functions only draw, and leaves them out in the frames
  that you don't see anyway
- **178 MB of RAM:** the CIA asks for the New 3DS's largest memory mode by itself
- **Wii Remote and Nunchuk** on the 3DS: the touch screen is the pointer, and flicking the C-Stick
  shakes
- **Saves like on a PC:** memory cards and Wii saves have the same format as Dolphin's on a PC, so you can
  copy them over
- **One CIA, nothing to unzip:** the SD card only gets your games, saves, settings and a cache

## Not supported yet

- **Some effects:** fog, indirect textures (heat haze, water), and materials with more than three textures
  at once
- **Extras:** save states, cheats, texture packs and other mods
- **Playing online** or together with other emulators
- **More than one player:** the 3DS is GameCube controller 1 or Wii Remote 1

## What you need

- A **New** 3DS, New 3DS XL or New 2DS XL. The old models don't have enough memory.
- Custom firmware with a current [Luma3DS](https://github.com/LumaTeam/Luma3DS)
  ([how to install it](https://3ds.hacks.guide))
- Your own GameCube and Wii games as files (`.iso` `.gcm` `.ciso` `.gcz` `.rvz` `.wia` `.wbfs` `.tgc`
  `.dol` `.elf`). [Dolphin's guide](https://dolphin-emu.org/docs/guides/ripping-games/) shows how to
  get them from your discs.
- For sound: the 3DS's sound firmware, `dspfirm.cdc`, which
  [DSP1](https://github.com/zoogie/DSP1/releases) copies from your console

## Install

1. Download `Dolphin3DS.cia` from the [releases](https://github.com/adh64/Dolphin3DS/releases).
2. Install it with FBI, and start Dolphin3DS from the HOME Menu:
   <img src="docs/images/icon.png" width="24" height="24" align="top" alt="its icon">. The first start
   makes its folder on the SD card.
3. Put your games in `sdmc:/3ds/Dolphin/Games/`, also in folders of their own if you like.
4. If you haven't got it yet, run DSP1 once. It puts `dspfirm.cdc` in `sdmc:/3ds/`.

To update, install the new CIA over the old one. Your games, saves and settings stay. Empty folders that
older versions have made and that nothing uses any more disappear.

<details>
<summary><b>What's in the folder on the SD card</b></summary>

```
sdmc:/3ds/Dolphin/
  Games/      your GameCube and Wii games
  Saves/      GC/ (memory cards) and Wii/ (the Wii's memory with its saves)
  Config/     settings and controller mappings
  Cache/      made again when needed: GameList.bin, Boost/ (what Boost knows about your games),
              JIT/ (their compiled code), Disc/ (the order in which they read their files),
              Logs/dolphin.log
```

Settings for a single game can go into `Config/GameSettings/`, as with Dolphin on a PC. That folder isn't
there until you make it.

</details>

## The .firm version

`Dolphin3DS.firm` is the same Dolphin3DS, but it takes the place of the 3DS's own system while it runs. It uses
all four CPU cores and all 256 MB of RAM. It's new, so expect problems, and keep the CIA.

1. Copy `Dolphin3DS.firm` to `sdmc:/luma/payloads/`.
2. Turn the console off. Hold **START** while you turn it on again. If there are more files in that folder, Luma3DS
   shows a list to choose from.
3. The top screen shows each step of the start. After that, it's the app that you know, with the same games,
   saves and settings in `sdmc:/3ds/Dolphin/`.

What's different:

- There's no HOME Menu, no sleep mode and no Rosalina menu. START in the game list restarts the console.
- Sound doesn't need `dspfirm.cdc`.
- It never writes to the console's internal memory, only to the SD card.

If it stops during the start or shows a crash screen, take a photo of the top screen for your
[issue](https://github.com/adh64/Dolphin3DS/issues). Hold the POWER button to turn the console off.
[`Source/Firm`](Source/Firm/README.md) describes how it works.

## Boost

A game prepares every frame down to the last polygon, also those that Dolphin3DS doesn't show. Boost saves
that work. To switch it on, **tap HOME** while a game runs:

1. The game stands still for some seconds, while Dolphin3DS watches what each of its functions does.
2. After that, the functions that only draw are left out in every frame that isn't shown.

Each part of a game has drawing code of its own, so Boost watches again when it notices something new. That's
why the game stands still a few more times at first. Boost remembers what it has learned about each game, and
that it's on.

If something goes wrong with it, tap HOME again to switch it off.

## Controls

| 3DS | GameCube | Wii Remote and Nunchuk |
| --- | --- | --- |
| A | A | A |
| B | B | B |
| X | X | 1 |
| Y | Y | 2 |
| L | L | Z |
| R | R | C |
| ZL | Z | − |
| SELECT | | − |
| ZR | Z | HOME |
| START | START | + |
| D-Pad | D-Pad | D-Pad |
| Circle Pad | Control Stick | Nunchuk stick |
| C-Stick | C-Stick | Flick it to shake |
| Touch screen | | Pointer |
| **HOME, a tap** | **[Boost](#boost)** | **[Boost](#boost)** |
| **HOME, held** (`.firm`) or **pressed twice** (`.cia`) | **Back to the game list** | **Back to the game list** |

Go back to the game list before you turn the console off: that's when the game's compiled code goes to the SD
card, which can take a few seconds. In the game list of the `.cia`, HOME opens the HOME Menu as usual.

You can change the controls in `Config/GCPadNew.ini` and `Config/WiimoteNew.ini`.

In the game list:

| Button | What it does |
| --- | --- |
| Up / Down, or L / R for a whole page | Choose a game |
| A | Start it |
| X | [Settings](#settings) |
| Y | Look for new games |
| START | Exit |

By touch, tap a game to choose it, and tap it again to start it.

## Settings

<img src="docs/images/settings.png" width="400" alt="Both screens with the settings: the list below, and the choices for the selected one above">

Press **X** in the game list. Dolphin3DS remembers your choices.

| Setting | Choices |
| --- | --- |
| Game code | `JIT` is the usual choice. `JIT, compatible` does without the JIT's riskier tricks. The two interpreters are only good for finding out what's wrong |
| Graphics | `3DS GPU` is the usual choice. `3DS GPU, compatible` leaves the vertices to the CPU. `Software` doesn't use the 3DS GPU at all, and is only good for finding out what's wrong |
| Two cores | `Always` runs every game and its graphics at the same time. `Always, in step` lets the game wait for the graphics more often. `If stable` only uses two cores for the games that Dolphin knows to work with them |
| Details in games | While you play, the bottom screen also shows what the CPU cores are doing, the free memory, and Dolphin's messages. [How It Works](docs/How-It-Works.md#the-bottom-screen) explains them |
| Default settings | Resets all settings and the controls |
| About Dolphin3DS | Shows which build it is, and where to find it on GitHub and Discord |

## Troubleshooting

| Problem | What to try |
| --- | --- |
| Something goes wrong with Boost | Tap **HOME** again to switch it off. If the game doesn't get that far any more, delete the folder `sdmc:/3ds/Dolphin/Cache/Boost/`. |
| A game crashes, freezes or behaves strangely | Set **Game code** to `JIT, compatible` in the [settings](#settings). |
| A game goes wrong every time, but it didn't before | Delete the folder `sdmc:/3ds/Dolphin/Cache/JIT/`. Dolphin3DS compiles the game's code again. |
| Something looks wrong | Set **Graphics** to `3DS GPU, compatible`. If it's still wrong, `Software` shows whether the 3DS GPU is to blame. |
| A game hangs, or its picture flickers | Set **Two cores** to `Always, in step`. |
| There's no sound | `sdmc:/3ds/dspfirm.cdc` is missing. Run DSP1. |
| A button press gets lost | Hold it a little longer. A quick tap can fall between two of the game's looks at the controller. |
| It says that there isn't enough memory | It only runs on a **New** 3DS, New 3DS XL or New 2DS XL. |

**Reporting a problem:** stop the game with [HOME](#controls) while you can see it. That also writes a report
into `sdmc:/3ds/Dolphin/Cache/Logs/dolphin.log`: what the game and the 3DS were doing, what Boost
found, and, after a crash or a freeze, in which piece of the game's code it happened. Copy that file
before you open Dolphin3DS again, because each start deletes the old one. Then open an
[issue](https://github.com/adh64/Dolphin3DS/issues) with it, the name of the game, and a photo
if something looks wrong. If the console is stuck, hold the POWER button, and get the file afterwards.

**Questions, or just want to talk about it?** Join the [Discord server](https://discord.gg/BSwpVhjmMV).

Please don't report problems with this port to the Dolphin team, and don't send them its code. They have
nothing to do with it, and they [don't accept code written by an AI](AGENTS.md).

## Building from source

Everything is in this repository, also the libraries. A plain clone or the ZIP file is enough, without
submodules.

1. Install [devkitPro](https://devkitpro.org/wiki/Getting_Started) with these packages:

   ```sh
   sudo dkp-pacman -S 3ds-dev 3ds-cmake 3ds-pkg-config 3ds-curl 3ds-mbedtls 3ds-zlib 3ds-libzstd \
                      3ds-liblzma 3ds-bzip2 3ds-lz4 3ds-libiconv
   ```

2. Put [makerom](https://github.com/3DSGuy/Project_CTR/releases) on your `PATH`. If
   [bannertool](https://github.com/carstene1ns/3ds-bannertool) is there too, the CIA gets its banner for the
   HOME Menu.
3. Build it:

   ```sh
   git clone https://github.com/adh64/Dolphin3DS.git
   cd Dolphin3DS
   ./build-3ds.sh
   ```

The CIA ends up at `build-3ds/Dolphin3DS.cia`, and the [`.firm` version](#the-firm-version) next to it. A full build takes a while, as it's all of Dolphin.

### Tests

[`Tools/Dolphin3DS`](Tools/Dolphin3DS) has programs that check the JIT, the GPU renderer, the sound, the
work on several cores and the app's screens on a PC, mostly by comparing them with Dolphin's own code. They
need no 3DS and no game. There are also tools for reading crash dumps and logs. [Its readme](Tools/Dolphin3DS/README.md) says
how to use them.

## How it works

[docs/How-It-Works.md](docs/How-It-Works.md) describes it all in detail: the JIT, the GPU renderer, where
the memory goes, and how the cores share the work. The parts that are new or very different from Dolphin's:

| Where | What |
| --- | --- |
| [`Source/Core/Dolphin3DS`](Source/Core/Dolphin3DS) | The app: its screens, the settings, memory and threads |
| [`Source/Firm`](Source/Firm) | The small system of the [`.firm` version](#the-firm-version) |
| [`Source/Core/Core/PowerPC/JitArm11`](Source/Core/Core/PowerPC/JitArm11) | The JIT from PowerPC to ARM11 |
| [`Source/Core/Core/PowerPC/DrawCode`](Source/Core/Core/PowerPC/DrawCode) | [Boost](#boost) |
| [`Source/Core/VideoBackends/Software`](Source/Core/VideoBackends/Software) | The 3DS GPU renderer (`CTR*` files), next to Dolphin's software renderer |
| [`Source/Core/Common/CTR`](Source/Core/Common/CTR) | Memory for code, CPU cores, profiler, and what the 3DS's system lacks |
| [`Source/Core/AudioCommon/NDSPStream.cpp`](Source/Core/AudioCommon/NDSPStream.cpp) | Sound output |
| [`Source/Core/InputCommon/ControllerInterface/CTR`](Source/Core/InputCommon/ControllerInterface/CTR) | Buttons, sticks and touch screen |
| [`Tools/Dolphin3DS`](Tools/Dolphin3DS) | Tests that run on a PC, and tools for logs and crash dumps |

The first commit after the initial one is Dolphin as it was
([`ff4754b`](https://github.com/dolphin-emu/dolphin/tree/ff4754bc25541bc47513dd09823c6aee5bc133ac)), so
the commits after it show every change of this port. [Dolphin's own readme](docs/Dolphin-Readme.md) is
still here too.

## Credits

- [The Dolphin team](https://github.com/dolphin-emu/dolphin/graphs/contributors), whose emulator this is
- [devkitPro](https://devkitpro.org) for devkitARM, libctru and citro3d
- [Luma3DS](https://github.com/LumaTeam/Luma3DS), without which none of this could run on a 3DS
- [libn3ds](https://github.com/profi200/libn3ds) by derrek and profi200, whose drivers the `.firm` version uses
- [Project_CTR](https://github.com/3DSGuy/Project_CTR) for makerom, and
  [3ds-bannertool](https://github.com/carstene1ns/3ds-bannertool) for the banner
- [Inter](https://rsms.me/inter/), the font of the app's screens, and [Lucide](https://lucide.dev) for their
  icons
- [ctr64](https://github.com/gl91306/ctr64) for showing which of the 3DS's CPU cores to use for what
- [3dbrew](https://www.3dbrew.org) for the documentation of the 3DS

## License

Dolphin3DS is licensed under the GNU General Public License, version 2 or later, like Dolphin. See
[COPYING](COPYING) and the [LICENSES](LICENSES) folder. The font Inter is under the
[SIL Open Font License](LICENSES/OFL-1.1.txt), and Lucide's icons under the [ISC License](LICENSES/ISC.txt).

The system of the `.firm` version and its drivers are under version 3 or later, and so is `Dolphin3DS.firm` as a
whole: see [Source/Firm](Source/Firm/README.md#license).

It comes without any games, firmware or other files from Nintendo. This project isn't affiliated with
Nintendo or the Dolphin team.
