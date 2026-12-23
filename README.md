<div align="center">

<img src="Source/Core/Dolphin3DS/resources/icon.png" width="96" height="96" alt="Dolphin3DS icon">

# Dolphin3DS

**A port of the GameCube and Wii emulator [Dolphin](https://github.com/dolphin-emu/dolphin) to the New Nintendo 3DS**

[![Release](https://img.shields.io/github/v/release/adh64/Dolphin3DS?label=release)](https://github.com/adh64/Dolphin3DS/releases)
[![Downloads](https://img.shields.io/github/downloads/adh64/Dolphin3DS/total)](https://github.com/adh64/Dolphin3DS/releases)
[![Discord](https://img.shields.io/badge/Discord-join-5865F2?logo=discord&logoColor=white)](https://discord.gg/BSwpVhjmMV)
![Platform](https://img.shields.io/badge/platform-New%203DS%20%2F%20New%202DS%20XL-red)
[![License](https://img.shields.io/badge/license-GPL--2.0--or--later-blue)](COPYING)

[Download](https://github.com/adh64/Dolphin3DS/releases) •
[Discord](https://discord.gg/BSwpVhjmMV) •
[Speed](#how-fast-is-it) •
[Install](#install) •
[Boost](#boost) •
[Controls](#controls) •
[Troubleshooting](#troubleshooting) •
[Building](#building-from-source) •
[How it works](docs/How-It-Works.md)

</div>

---

Dolphin3DS runs GameCube and Wii games on the 3DS itself. Nothing is streamed from a PC. It's the
real Dolphin with a new JIT that turns the games' PowerPC code into code for the 3DS's ARM11 CPU, and
a new renderer that draws with the 3DS's GPU.

> [!IMPORTANT]
> **This is an experiment, not a way to play through your library.** Games run at about a quarter to
> three quarters of their real speed, some crash, and some effects look wrong. A 3DS is far slower
> than the consoles it emulates here, so every bit of speed counts, and it's still getting faster.

## Features

- **GameCube and Wii games** in one app, with a game list on the 3DS
- **ARM11 JIT** made for the New 3DS: busy code is compiled again along the path that the game really
  takes
- **Compiles each part of a game once:** the compiled code stays on the SD card for the next time, so
  there should be fewer stutters where you've been before
- **3DS GPU renderer:** lighting, texture coordinates and the GameCube's texture combiners run on the
  3DS's PICA200
- **Uses three CPU cores:** the game on one, video on the next, sound and disc reads on the third
- **[Boost](#boost):** finds out which of a game's functions only draw, and leaves them out in the frames
  that you don't see anyway
- **178 MB of RAM:** the CIA asks for the New 3DS's largest memory mode by itself
- **Wii Remote and Nunchuk** on the 3DS: the touch screen is the pointer, and flicking the C-Stick
  shakes
- **Saves like on a PC:** memory cards and Wii saves have the same format as Dolphin's on a PC, so you can
  copy them over
- **One CIA, nothing to unzip:** the SD card only gets your games, saves, settings and a cache
- **Live numbers on the bottom screen:** the game's speed and what the time goes into

## How fast is it?

Measured on a New 3DS, in percent of a real console:

| Game | Scene | Speed |
| --- | --- | --- |
| Sonic Adventure 2 Battle | Title screen | 78% |
| | Cutscene of the Hero Story | 51% |
| | In a level | 34% |
| Super Mario Galaxy 2 | File select | 33% |
| | Title screen | 25% |

These are the only two games that have been tried a lot. When Dolphin3DS can't keep up, it doesn't draw
every frame, so a game can look less smooth than its speed says.

## What doesn't work yet

- **Full speed.** See above.
- **Some effects:** fog, indirect textures (heat haze, water), and materials with more than three textures
  at once are left out or only come out roughly.
- **Mods and extras:** the folder for mods is there, but nothing uses it yet. There are no save states,
  cheats or texture packs either.
- **Playing online** or together with other emulators
- **More than one player:** the 3DS is GameCube controller 1 or Wii Remote 1.

## What you need

- A **New** 3DS, New 3DS XL or New 2DS XL. The old models don't have enough memory or speed.
- Custom firmware with a current [Luma3DS](https://github.com/LumaTeam/Luma3DS)
  ([how to install it](https://3ds.hacks.guide))
- Your own GameCube and Wii games as files (`.iso` `.gcm` `.ciso` `.gcz` `.rvz` `.wia` `.wbfs` `.tgc`
  `.dol` `.elf`). [Dolphin's guide](https://dolphin-emu.org/docs/guides/ripping-games/) shows how to
  get them from your discs.
- For sound: the 3DS's sound firmware, `dspfirm.cdc`, which
  [DSP1](https://github.com/zoogie/DSP1/releases) copies from your console

## Install

1. Download `Dolphin3DS.cia` from the [releases](https://github.com/adh64/Dolphin3DS/releases).
2. Install it with FBI, and start Dolphin3DS from the HOME Menu. The first start makes its folder on
   the SD card.
3. Put your games in `sdmc:/3ds/Dolphin/Games/`.
4. If you haven't got it yet, run DSP1 once. It puts `dspfirm.cdc` in `sdmc:/3ds/`.

To update, install the new CIA over the old one. Your games, saves and settings stay.

<details>
<summary><b>What's in the folder on the SD card</b></summary>

```
sdmc:/3ds/Dolphin/
  Games/      your GameCube and Wii games
  Saves/      GC/ (memory cards) and Wii/ (the Wii's memory with its saves)
  Config/     settings, controller mappings, and GameSettings/ (settings for single games)
  Load/       for mods (nothing uses it yet)
  Cache/      made again when needed: Boost/ (what Boost knows about your games), JIT/ (their compiled
              code), Logs/dolphin.log
```

</details>

## Boost

When a game is too slow, Dolphin3DS doesn't show all of its frames. The game doesn't know that, and still
prepares every one of them down to the last polygon, which can be a large part of its work. Boost saves
that. To switch it on, **tap SELECT** while a game runs:

1. The game stands still for some seconds, while Dolphin3DS watches what each of its functions does.
2. After that, the functions that only draw are left out in every frame that isn't shown. The bottom screen
   says how much less work these frames are.

Each part of a game has drawing code of its own, so Boost watches again when it notices something new. That's
why the game stands still a few more times at first. Boost remembers what it has learned about each game, and
that it's on.

If something goes wrong with it, tap SELECT again to switch it off.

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
| ZR | Z | HOME |
| START | START | + |
| D-Pad | D-Pad | D-Pad |
| Circle Pad | Control Stick | Nunchuk stick |
| C-Stick | C-Stick | Flick it to shake |
| Touch screen | | Pointer |
| **SELECT, a tap** | **[Boost](#boost)** | **[Boost](#boost)** |
| **SELECT, held** | **Back to the game list** | **Back to the game list** |

Hold SELECT before you turn the console off: that's when the game's compiled code goes to the SD card, which
can take a few seconds.

You can change them in `Config/GCPadNew.ini` and `Config/WiimoteNew.ini`.

In the game list:

| Button | What it does |
| --- | --- |
| Up / Down, A | Choose a game and start it |
| X | Look for new games |
| Y | CPU: `JIT`, `JIT (compat.)`, cached interpreter or interpreter |
| R | Video: `3DS GPU`, `3DS GPU (compat.)` or software |
| L | Two cores: `always (fastest)`, `always, in step` or `if the game is stable` |
| START | Exit |

Dolphin3DS remembers what you choose with Y, R and L.

## Troubleshooting

| Problem | What to try |
| --- | --- |
| A game is too slow | Tap **SELECT** to switch [Boost](#boost) on. |
| Something goes wrong with Boost | Tap **SELECT** again to switch it off. If the game doesn't get that far any more, delete the folder `sdmc:/3ds/Dolphin/Cache/Boost/`. |
| A game crashes or behaves strangely | Press **Y** in the game list until it says `JIT (compat.)`. It's slower, but does without the JIT's riskier tricks. |
| A game goes wrong every time, but it didn't before | Delete the folder `sdmc:/3ds/Dolphin/Cache/JIT/`. Dolphin3DS compiles the game's code again. |
| Something looks wrong | Press **R** until it says `3DS GPU (compat.)`. If it's still wrong, `software` shows whether the 3DS GPU is to blame, very slowly. |
| A game hangs, or its picture flickers | Press **L** until it says `always, in step`. |
| There's no sound | `sdmc:/3ds/dspfirm.cdc` is missing. Run DSP1. |
| A button press gets lost | Hold it a little longer. At low speed, a quick tap can fall between two of the game's looks at the controller. |
| It says that there isn't enough memory | It only runs on a **New** 3DS, New 3DS XL or New 2DS XL. |

**Reporting a problem:** hold SELECT while you can see it. That stops the game and writes a report
into `sdmc:/3ds/Dolphin/Cache/Logs/dolphin.log`: what the game drew, what the time went into, what Boost
found, and, after a crash, in which piece of the game's code it started. Then open an
[issue](https://github.com/adh64/Dolphin3DS/issues) with that file, the name of the game, and a photo
if something looks wrong. If the console is stuck, hold the POWER button, and get the file afterwards.

**Questions, or just want to talk about it?** Join the [Discord server](https://discord.gg/BSwpVhjmMV).

Please don't report problems with this port to the Dolphin team, and don't send them its code. They have
nothing to do with it, and they [don't accept code written by an AI](AGENTS.md).

## The bottom screen

While a game runs, the bottom screen shows its speed, the frames per second, the free memory, and what
the two main cores spend their time on. Dolphin's warnings scroll below that.
[How It Works](docs/How-It-Works.md#the-bottom-screen) explains each number.

## Building from source

Everything is in this repository, also the libraries. A plain clone or the ZIP file is enough, without
submodules.

1. Install [devkitPro](https://devkitpro.org/wiki/Getting_Started) with these packages:

   ```sh
   sudo dkp-pacman -S 3ds-dev 3ds-cmake 3ds-pkg-config 3ds-curl 3ds-mbedtls 3ds-zlib 3ds-libzstd \
                      3ds-liblzma 3ds-bzip2 3ds-lz4 3ds-libiconv
   ```

2. Put [makerom](https://github.com/3DSGuy/Project_CTR/releases) on your `PATH`. If `bannertool` is
   there too, the CIA gets a banner for the HOME Menu.
3. Build it:

   ```sh
   git clone https://github.com/adh64/Dolphin3DS.git
   cd Dolphin3DS
   ./build-3ds.sh
   ```

The CIA ends up at `build-3ds/Dolphin3DS.cia`. A full build takes a while, as it's all of Dolphin.

### Tests

[`Tools/Dolphin3DS`](Tools/Dolphin3DS) has programs that check the JIT, the GPU renderer, the sound and
the work on several cores on a PC, mostly by comparing them with Dolphin's own code. They need no 3DS and no
game. There are also tools for reading crash dumps and logs. [Its readme](Tools/Dolphin3DS/README.md) says
how to use them.

## How it works

[docs/How-It-Works.md](docs/How-It-Works.md) describes it all in detail: the JIT, the GPU renderer, where
the memory goes, how the cores share the work, and what could still make it faster. The parts that are
new or very different from Dolphin's:

| Where | What |
| --- | --- |
| [`Source/Core/Dolphin3DS`](Source/Core/Dolphin3DS) | The app: game list, bottom screen, settings, memory and threads |
| [`Source/Core/Core/PowerPC/JitArm11`](Source/Core/Core/PowerPC/JitArm11) | The JIT from PowerPC to ARM11 |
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
- [Project_CTR](https://github.com/3DSGuy/Project_CTR) for makerom
- [ctr64](https://github.com/gl91306/ctr64) for showing which of the 3DS's CPU cores to use for what
- [3dbrew](https://www.3dbrew.org) for the documentation of the 3DS

## License

Dolphin3DS is licensed under the GNU General Public License, version 2 or later, like Dolphin. See
[COPYING](COPYING) and the [LICENSES](LICENSES) folder.

It comes without any games, firmware or other files from Nintendo. This project isn't affiliated with
Nintendo or the Dolphin team.
