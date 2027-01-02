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
[Controls](#controls) •
[Boost](#boost) •
[Settings](#settings) •
[Troubleshooting](#troubleshooting) •
[Building](#build) •
[How it works](#how-it-works)

</div>

---

Dolphin3DS runs GameCube and Wii games on the 3DS itself. It is an unofficial port of Dolphin to the **New** Nintendo 3DS,
3DS XL and 2DS XL, and does not run on the older models. Nothing is streamed from a PC.

There are two versions. `Dolphin3DS.cia` is an app for the HOME Menu. `Dolphin3DS.firm` is started instead of the system
software and has the console to itself. Both are the same program and share their games, saves and settings.

* GameCube and Wii games in one list, with their names, banners and sizes
* PowerPC code is translated to ARM code while a game runs, and stays on the SD card for the next time
* The graphics chip of the 3DS draws the games: animated models, lighting, reflections and the GameCube's texture combiners
* All 256 MB of the console's main memory, all four cores and the extra memory of the New 3DS are put to use by the `.firm`
* Wii Remote and Nunchuk on the 3DS: the touch screen is the pointer, and a flick of the C-Stick shakes
* Saves in the same format as Dolphin's on a PC, so they can be copied over
* Nothing to set up: copy one file and your games to the SD card

No games, keys or system files come with it.

## Contents

For players: [State](#state) · [Requirements](#requirements) · [Install](#install) · [Games](#games) ·
[Controls](#controls) · [Boost](#boost) · [Settings](#settings) · [Files on the SD card](#files-on-the-sd-card) ·
[Troubleshooting](#troubleshooting) · [Questions](#questions)

For developers: [How it works](#how-it-works) · [Build](#build) · [Source code](#source-code) · [Tests](#tests) ·
[Credits](#credits) · [Licence](#licence)

## State

| | |
| --- | --- |
| Game list, settings, HOME menu | work |
| GameCube and Wii discs as files, `.dol` and `.elf` programs | load. See [Games](#games) |
| GameCube memory cards and Wii saves | work |
| GameCube controller, Wii Remote and Nunchuk | work, for one player |
| Sound | works. The CIA needs a file for it, see [Requirements](#requirements) |
| 3D graphics | work, except for fog, indirect textures (heat haze, water), and materials with more than three textures at once |
| Save states, cheats, texture packs and other mods | are not supported yet |
| Playing online, or with more than one player | is not supported yet |
| The `.firm` version | is new. Expect problems, and keep the CIA |

## Requirements

* A **New** Nintendo 3DS, New 3DS XL or New 2DS XL. Dolphin3DS needs their extra memory and cores.
* Custom firmware with a current [Luma3DS](https://github.com/LumaTeam/Luma3DS). [This guide](https://3ds.hacks.guide) shows
  how to install it.
* Your own GameCube and Wii games as files. [Dolphin's guide](https://dolphin-emu.org/docs/guides/ripping-games/) shows how to
  get them from your discs.
* For sound in the CIA: the sound firmware of the 3DS, `dspfirm.cdc`, which [DSP1](https://github.com/zoogie/DSP1/releases)
  copies from your console. The `.firm` does not need it.

## Install

The two versions can be installed next to each other.

**The CIA**

1. Get `Dolphin3DS.cia` from the [releases](https://github.com/adh64/Dolphin3DS/releases).
2. Install it with FBI, and start Dolphin3DS from the HOME Menu:
   <img src="docs/images/icon.png" width="24" height="24" align="top" alt="its icon">. It makes the folder `3ds/Dolphin` on
   the SD card when it runs for the first time.
3. Copy your games to `3ds/Dolphin/Games`, see below.
4. If you do not have it yet, run DSP1 once. It puts `dspfirm.cdc` into `3ds/`.

**The .firm**

1. Copy `Dolphin3DS.firm` into the folder `luma/payloads` on the SD card.
2. Switch the console off. Hold **START** while you switch it on. If Luma3DS asks what to start, choose Dolphin3DS.
3. The top screen shows each step of the start, and then the list of games.

There is no HOME Menu, no sleep mode and no Rosalina menu below the `.firm`. It never writes to the console's internal
storage, only to the SD card. To leave, press START in the list of games, or switch the console off. The next normal start
brings back the HOME Menu.

For an update, install the new CIA over the old one, or put the new `.firm` over the old one. Games, saves and settings stay.

## Games

Only use games that you own. Copy them to `3ds/Dolphin/Games`, also in folders of their own if you like. These files work:

    .iso  .gcm  .ciso  .gcz  .rvz  .wia  .wbfs  .tgc  .dol  .elf

Press Y in the list to look for new ones.

## Controls

In a game:

| 3DS | GameCube | Wii Remote and Nunchuk |
| --- | --- | --- |
| A | A | A |
| B | B | B |
| X | X | 1 |
| Y | Y | 2 |
| L | L | Z |
| R | R | C |
| ZL | Z | − |
| ZR | Z | HOME |
| SELECT | | − |
| START | START | + |
| D-Pad | D-Pad | D-Pad |
| Circle Pad | Control Stick | Nunchuk stick |
| C-Stick | C-Stick | flick it to shake |
| Touch screen | | pointer |

HOME opens a menu while a game runs:

| | |
| --- | --- |
| Continue | goes back to the game, like B |
| Boost | See [Boost](#boost) |
| Stretch the top screen, and the brightness of both screens | See [Screens](#screens) |
| Speed and memory lines | shows on the bottom screen what the cores are doing, the free memory and the newest lines of the log. [How It Works](docs/How-It-Works.md#the-bottom-screen) explains them |
| Close the game | goes back to the list of games |

Close the game before you switch the console off. What Dolphin3DS has learned about the game goes to the SD
card then.

In the list of games:

| Button | |
| --- | --- |
| Up / Down, or L / R for a whole page | choose a game |
| A | start it |
| X | [settings](#settings) |
| Y | look for new games |
| START | leave Dolphin3DS |

Everything works by touch, too: tap a game to choose it, and tap it again to start it. In the list of the CIA, HOME opens the
HOME Menu as usual.

The controls of a game can be changed in `Config/GCPadNew.ini` and `Config/WiimoteNew.ini`.

## Boost

A game puts together each picture down to the last polygon, also the pictures that Dolphin3DS does not show. Boost saves
that work. To switch it on, press HOME while a game runs, and choose **Boost**:

1. The game stands still for some seconds, while Dolphin3DS watches what each of its functions does.
2. After that, the functions that only draw are left out in every picture that is not shown.

Each part of a game has drawing code of its own, so Boost watches again when it notices something new. That is why the game
stands still a few more times at first. Boost remembers what it has learned about each game, and that it is on.

## Settings

<img src="docs/images/settings.png" width="400" alt="Both screens with the settings: the list below, and what the selected one does above">

Press **X** in the list of games. Each setting is explained on the top screen, and Dolphin3DS remembers what you choose.

| Setting | |
| --- | --- |
| Resolution | How many columns the games' pictures have on the top screen: `400px` or `800px`. It counts from the next game on |
| Stretch the top screen | fills the whole screen instead of keeping the shape of the picture |
| Top screen brightness, Bottom screen brightness | `off`, `1` to `5` or `max`. Only in the `.firm` |
| Translate PowerPC code | `on` is the usual choice. `careful` leaves out the riskier parts of the translation. Use it if a game freezes or crashes. `cached` and `off` do without the translation, to find out if a problem comes from it |
| Draw with the graphics chip | `on` is the usual choice. With `careful`, the CPU works out where the corners of all models are. Use it if models look wrong. With `off`, the CPU draws everything, to find out if a problem comes from the graphics chip |
| Draw on the second core | `on` is the usual choice. With `in step`, the game waits for the drawing at the end of each picture. Use it if the picture flickers or a game hangs. `known games` only does it for games that Dolphin knows to work that way |
| Smooth sound (new) | fills gaps in the sound more smoothly and keeps its pitch. Off at first, as it's new. Switch it off again if games don't start |
| Read vertices faster | uses a hidden setting of the graphics chip, if a test before the first game shows that it works. Switch it off if models flicker or have holes |
| Speed and memory lines | the same as in the HOME menu |
| Reset the settings | sets all settings and the controls back. Games and saves stay |
| About Dolphin3DS | says which build it is |

## Screens

Press X in the list of games to find these settings. The HOME menu has the ones for brightness and stretching, too.

**Brightness** goes from 1 to 5, like in the HOME Menu of the 3DS, and to "max", the most light that the 3DS itself ever gives
its screens. With less, the battery lasts longer. "off" switches the light of that screen off while a game runs. The list of
games and the HOME menu use 1 instead, so that they can always be read. Below the CIA, the 3DS has its own setting for this.

**Resolution** counts for the top screen. "400px" is one column for each column of a normal 3DS picture, and "800px" uses all
800 columns that the top screen has, so a picture is twice as sharp from left to right. The graphics chip then has twice as
much to fill. It needs "Draw with the graphics chip".

**Stretching** fills the screen up to every corner. Without it, a picture keeps its shape, with black bars where it does not
fit: wide ones at the sides of GameCube games, and narrow ones all around Wii games that are made for wide televisions.

## Files on the SD card

    3ds/Dolphin/Games     your GameCube and Wii games
    3ds/Dolphin/Saves     GC (memory cards) and Wii (the memory of the Wii with its saves)
    3ds/Dolphin/Config    settings and controls
    3ds/Dolphin/Cache     made again when needed: what Boost knows about your games, their translated
                          code, the order in which they read their files, and the log

Settings for a single game can go into `Config/GameSettings`, as with Dolphin on a PC. Make that folder if you need it.

## Troubleshooting

| Problem | What to do |
| --- | --- |
| A game crashes, freezes or behaves strangely | Set **Translate PowerPC code** to `careful` in the [settings](#settings) |
| A game goes wrong every time, but it did not before | Delete the folder `3ds/Dolphin/Cache/JIT`. Dolphin3DS translates the game again |
| Something goes wrong with Boost | Switch it off in the HOME menu. If the game does not get that far any more, delete the folder `3ds/Dolphin/Cache/Boost` |
| Something looks wrong | Set **Draw with the graphics chip** to `careful`. If it is still wrong, `off` shows whether it comes from the graphics chip |
| A game hangs, or its picture flickers | Set **Draw on the second core** to `in step` |
| There is no sound in the CIA | `3ds/dspfirm.cdc` is missing. Run DSP1 |
| A short press of a button gets lost | Hold it a little longer. A quick tap can fall between two of the game's looks at the controller |
| It says that there is not enough memory | It only runs on a **New** 3DS, New 3DS XL or New 2DS XL |
| The `.firm` stops while it starts, or shows a crash | Take a photo of the top screen for your report. Hold the POWER button to switch the console off |

**Reporting a problem:** close the game with the HOME menu while you can see the problem. Dolphin3DS then writes into
`3ds/Dolphin/Cache/Logs/dolphin.log` what the game and the console were doing, and after a crash or a freeze, in which part of
the game's code it happened. Copy that file before you start Dolphin3DS again, because each start deletes the old one. Then open
an [issue](https://github.com/adh64/Dolphin3DS/issues) with it, the name of the game, and a photo if something looks wrong.

Please do not report problems with this port to the Dolphin team, and do not send them its code. They have nothing to do with it,
and they [don't accept code written by an AI](AGENTS.md).

## Questions

**CIA or `.firm`?** The CIA starts from the HOME Menu like any other app. The `.firm` has more memory and one more core for the
game, but it is newer. You can have both, and they use the same saves.

**Can it damage the console?** It writes only to the SD card, never to the internal storage. Still, it comes without any warranty.

**Does it work with older 3DS models?** No. They lack the extra memory and the two extra cores.

**Can I copy my saves from Dolphin on a PC?** Yes. `Saves/GC` and `Saves/Wii` are laid out like the folders `GC` and `Wii` there.
Make a copy before you try it.

**Is there a `.3dsx`?** No. The Homebrew Launcher can't give it enough memory.

**Where do I get games?** Not here. Use games that you own.

**Something else?** Ask on the [Discord server](https://discord.gg/BSwpVhjmMV).

## How it works

[docs/How-It-Works.md](docs/How-It-Works.md) describes it all in detail: the JIT, the GPU renderer, where
the memory goes, and how the cores share the work.

## Build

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

The CIA ends up at `build-3ds/Dolphin3DS.cia`, and `Dolphin3DS.firm` next to it. A full build
takes a while, as it is all of Dolphin.

## Source code

The parts that are new or very different from Dolphin's:

| Where | What |
| --- | --- |
| [`Source/Core/Dolphin3DS`](Source/Core/Dolphin3DS) | The app: its screens, the settings, memory and threads |
| [`Source/Firm`](Source/Firm) | The small system of the `.firm` version |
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

## Tests

[`Tools/Dolphin3DS`](Tools/Dolphin3DS) has programs that check the JIT, the GPU renderer, the sound, the
work on several cores and the app's screens on a PC, mostly by comparing them with Dolphin's own code. They
need no 3DS and no game. There are also tools for reading crash dumps and logs. [Its readme](Tools/Dolphin3DS/README.md) says
how to use them.

## Credits

- [The Dolphin team](https://github.com/dolphin-emu/dolphin/graphs/contributors), whose emulator this is
- [devkitPro](https://devkitpro.org) for devkitARM, libctru and citro3d
- [Luma3DS](https://github.com/LumaTeam/Luma3DS), without which none of this could run on a 3DS
- [libn3ds](https://github.com/profi200/libn3ds) by derrek and profi200, whose drivers the `.firm` version uses
- [Project_CTR](https://github.com/3DSGuy/Project_CTR) for makerom, and
  [3ds-bannertool](https://github.com/carstene1ns/3ds-bannertool) for the banner
- [JetBrains Mono](https://www.jetbrains.com/lp/mono/), the font of the app's screens
- [Cemu3DS](https://github.com/adh64/Cemu3DS), which has measured how the New 3DS's caches, processor and graphics chip behave
- [ctr64](https://github.com/gl91306/ctr64) for showing which of the 3DS's CPU cores to use for what
- [3dbrew](https://www.3dbrew.org) for the documentation of the 3DS

## Licence

Dolphin3DS is licensed under the GNU General Public License, version 2 or later, like Dolphin. See
[COPYING](COPYING) and the [LICENSES](LICENSES) folder. The font JetBrains Mono is
under the [SIL Open Font License](LICENSES/OFL-1.1.txt).

The system of the `.firm` version and its drivers are under version 3 or later, and so is `Dolphin3DS.firm` as a
whole: see [Source/Firm](Source/Firm/README.md#license).

It comes without any games, firmware or other files from Nintendo. This project isn't affiliated with
Nintendo or the Dolphin team.
