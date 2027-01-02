# Tests and tools for Dolphin3DS

The programs in this folder check the new parts of Dolphin3DS on a PC: the JIT, the 3DS GPU renderer, the
work on several cores, the sound, and the app itself. They need no 3DS, no 3DS emulator and no game. Most
of them do the same thing twice, once with Dolphin3DS' code and once with Dolphin's own, and compare the
results.

They can't replace a try on a real 3DS, see [What they can't show](#what-they-cant-show).

## Running the tests

You need Linux on an x86-64 PC. On Ubuntu 24.04:

```sh
sudo apt install build-essential g++-multilib git python3 \
                 gcc-powerpc-linux-gnu clang csmith libcsmith-dev
```

Then, in this folder:

```sh
make -j8              # the test programs
make guest-programs   # the PowerPC programs that the JIT has to run
./run-tests.py        # all tests, about 10 minutes with 4 cores
```

- Everything ends up in the folder `build-tests` of the repository.
- The first `make` gets the sources of libctru and citro3d from GitHub, for the test of the GPU renderer. It
  also takes some files from before the port out of this repository's history, so it needs a clone. The ZIP
  file isn't enough.
- `./run-tests.py jit gpu-state` only runs the tests whose names start with that. `--list` shows all names.
- The tests use random numbers. `--seed 100` takes others, and `--scale 10` tests ten times as much. After
  a bigger change, both are a good idea.
- `buttons`, `start` and `firm` need a build for the 3DS, too (`build-3ds.sh`). Without one, they're left out.

## What the tests check

| Tests | What has to be right |
| --- | --- |
| `jit-programs-*` | C and C++ programs from GCC and Clang with different settings, and random ones from [Csmith](https://github.com/csmith-project/csmith). They run with Dolphin's interpreter and with the real JIT, whose ARM11 code runs in a small simulator. Registers and memory have to be the same |
| `jit-system-*` | A small operating system with threads, interrupts, timers and exceptions, written the way the GameCube's is, and a player for made-up sounds that's written the way games' sound libraries are. Both check themselves |
| `jit-random-*` | Random instructions, also those that compilers never use, with difficult numbers. Some programs have many accesses to arrays, with addresses that come from an index or from pointers that move. In others, functions with stack frames call each other, some use global variables, and some do what operating systems do: exceptions, system calls, special registers, interrupts switched off and on |
| `jit-frames` | [Boost](../../docs/How-It-Works.md#boost) with three small games that draw the way real ones do. The functions that only draw have to be skipped, and those that only prepare a picture, but none of the others, and everything else in the games has to stay as it was. In one of them, with several scenes, Boost also has to notice the objects that it doesn't know yet. Another one prepares each picture while it draws the one before. They run again and again: when Boost already knows them, while it's switched off and on, and with addresses that don't exist |
| `jit-waits` | Loops in which a game waits for an interrupt, in different ways. The JIT has to skip that time, but not in loops that do something meanwhile |
| `jit-formats` | Loops with matrices and vectors that get NaNs, tiny numbers or doubles at first, where single floats are usual. The JIT must never leave them to the interpreter, and has to be as fast as ever once the numbers are usual again |
| `jit-loops` | The loops that the JIT [has its own code for](../../docs/How-It-Works.md#known-loops), such as the reverb in games' sound libraries, with random settings, sounds and numbers. The registers, the memory and the time that has passed have to be the same as with Dolphin's interpreter, and the JIT must neither miss such a loop nor take one for it that's a little different |
| `jit-time` | The time base register |
| `jit-order` | The JIT puts its instructions into an order in which the 3DS's CPU waits less. Made-up ARM code with branches, side exits and accesses that fail has to do the same after that |
| `vertices` | Vertices in random formats, with random matrices, lights and texture coordinates. What the vertex converter and the shader for the 3DS GPU make of them has to be the same as with Dolphin's vertex loader, transform unit and clipper |
| `vertices-changes` | The same if the converter is only told what changed since the last draw |
| `vertices-copies` | The ARM11 code that the converter writes for copying vertices |
| `gpu-start` | The renderer's own test at the first start of a game, on a GPU that works and on broken ones, and what it does when the GPU gets stuck |
| `gpu-interruptions` | The GPU gets stuck, or the HOME Menu opens, at any time in random scenes. The pictures after that have to be right |
| `gpu-state` | Random scenes look the same whether the renderer only sends the GPU what changed, or everything for each draw. It gets the pictures in parts, and starts with each of them at once, late, or at any time |
| `gpu-room` | The same with hardly any memory for textures |
| `gpu-scenes` | Made-up games with levels and models that come up in each picture look the same whether the renderer keeps their vertices or not. The games also change some of them, bend them, hide them, load others in their place and open the HOME Menu, and at times there's hardly any memory |
| `gpu-kept` | A made-up game changes a model again and again, right after its vertices were kept: often just one number in one array. The next picture has to show it. If nobody takes note of a change, the renderer has to find out by itself |
| `gpu-compare` | Pictures with vertices from the GPU, compared to those with vertices from Dolphin's code |
| `gpu-numbers` | Infinite and huge numbers from the game never reach the 3DS GPU, which could get stuck |
| `gpu-textures` | Converted textures, also when the game or copies of the screen change parts of them, or when a game puts its moving tiles together into one large texture |
| `gpu-depth` | Depth from textures |
| `gpu-wide` | The same tests with 800 columns on the top screen |
| `copies` | The colours of all formats for copies of the screen |
| `commands`, `commands-ahead` | The fast reader for the game's graphics commands does the same as Dolphin's, in the same order |
| `commands-lists` | The same with display lists that stay for many frames, as the reader remembers where their draws are. The game changes them, calls parts of them, and loads others in their place. Also whether the notes about changed memory say the right thing for any range of pages, and what happens when a change isn't noted |
| `ahead` | Made-up games and the video core on two real threads, with the games running ahead of the video, also past the places where they make the GPU stop. Some of them don't like that |
| `fifo`, `timing` | Writing graphics commands, and the console's timed events. Both print the same as with the code from before the port, also when the JIT's profile divides the time between the events |
| `ios` | A made-up game that finds Wii Remotes through the emulated IOS, reads their input and sends them reports, with pauses and mistakes. IOS leaves out the updates in which nothing would happen, but has to give the same answers at the same times as with the code from before the port |
| `mixer` | A made-up game with sound: mixing on another core has to give the same memory, mails and interrupts as mixing right away |
| `output` | What goes to the 3DS's speakers when games run at different speeds: notes have to stay clean and in tune, and no beat may be heard twice. It also prints how that was without the time stretcher. Made-up sounds of all sources come and go, and silent sources may not take any time |
| `voices`, `voices-arm11` | The code for one voice against Dolphin's, once in plain C++ and once with the ARM11's instructions for two samples at a time |
| `disc` | Reading ahead from the disc image: made-up games read made-up discs, each of them several times in nearly the same order. They have to get what's on the disc at any time, also with damaged notes about that order, unreadable discs and too little memory, and only one thread may use the disc |
| `app` | The whole app with buttons, touch and made-up games: the first start, the list of games, the settings, playing, games that don't start, stop by themselves or freeze, and SD cards of earlier builds, whose settings and saves have to stay |
| `buttons` | The 3DS build itself: each button arrives at the GameCube controller, the Wii Remote and the Nunchuk |
| `folders` | The layer that remembers what's in Dolphin's folders on the SD card (`CardFolders.cpp`): random requests, also from several threads and with failures, have to get the same answers as without it |
| `nand` | The emulated Wii's files: made-up Wiis with random requests, each started several times. All has to be as it was before, also the owners and the order of the files, which another thread writes to the SD card later |
| `start` | The 3DS build from its first instruction to the list of games, through what it does before the first Wii game starts, and out again, with stand-ins for the parts of the 3DS's system that it uses: threads on four cores, memory, time and files. The SD card is empty, used, slow, damaged, write-protected, full, or stops answering. The app has to get to the list in time, and with few requests to the SD card. Until then, something has to move on the screen, and if it takes long, the app has to say what it's waiting for |
| `card` | How the `.firm`'s ARM9 program reads and writes the SD card: random requests through its own layer have to leave the same on the card as FatFs alone, and the first file must not take long on a large card |
| `firm` | The [`.firm` version](../../Source/Firm/README.md) from its first instruction on: the whole system with four ARM11 cores, the ARM9, page tables, interrupts, timers and an SD card, and Dolphin in it. It has to get to the list of games and out again, run a small game with pictures and sound, also when the cores run at changing speeds, start one from a disc that loads its parts itself, with other settings for the screens, and show a crash |

The JIT's tests run in eight ways: as `usual`, with `interrupts` at odd times, with `hot-blocks` that are
compiled again along the usual path, as `compatible`, like the app's `careful`, with `sessions`: the
programs run again with the compiled code that the JIT has kept in a file, and with `first-runs`: as on a
3DS, the interpreter runs each piece of code a few times before it gets compiled along the way that it took,
and another core does that while the program goes on. The test makes up when. With `threads`, it's a real thread,
and with `one-core`, there's no other core, as in the CIA.

## When a test fails

`build-tests/reports` has the whole output of each test, with the command for running it again. These help
with finding the reason (all of them are environment variables, unless they are arguments):

| Program | For a closer look |
| --- | --- |
| `jit fuzz SEED 1` | Shows the random program with this seed, and what's different after it. With `MIN=1`, it's reduced to the instructions that matter first. The settings have to be those of the test that failed: `ABI=1`, `IRQ=997`, `ARRAYS=50` and so on. With `MAXSLICE=n`, the JIT stops after at most n cycles, even if there's no event, and with `SAMPLES=n`, its profile looks where the program is every n to 3n cycles. Unlike the 3DS's CPU, the simulated one doesn't round between the two steps of a multiply-add here, as that would hide other mistakes: `FUSED=0` turns that off |
| `jit ELF` | `WATCH=80001234` lists what writes to this address, `TRACEPC=1` every jump. `SHOW=1` prints what the program says |
| `jit frames ELF` | `SHOW=1` prints which functions were called from where and why they can or can't be skipped, `LOG=file` writes Dolphin's log, `LEARN=n` switches Boost on after n percent of the frames |
| `jit waits ELF` | `KIND=n` runs only one of the loops, `SHOW=1` prints how much of the time was skipped in each, `PATHS=1` the way through each hot block |
| `jit formats ELF` | `SHOW=1` prints how fast the loops are with each kind of numbers |
| `jit loops SEED COUNT ELF` | `CASE=n` runs only the case with this seed. `SHOW=1` prints the checksum of the loop |
| `jit order SEED COUNT` | With `SHOW=1`, it prints the code that went wrong, before and after |
| `boot FIRM BUILD_FOLDER OUT SECONDS BUTTONS GAME` | `PROFILE=Dolphin3DS.elf,0,3.5,8` counts in which functions core 0 is from 3.5 to 8 seconds after the start |
| `gpu` with any test | `WIDE=1` shows 800 columns on the top screen |
| `gpu state`, `gpu compare` | `ONLY=n` runs only one case, `INFO=n` prints more about it |
| `vertices` | The third argument is how many failures it shows |
| `ahead` | `RUN=n` for one of the games, `KIND=n` for one kind of game, `SHOW=1` for the numbers of each, `LOG=1` for Dolphin's log, `AHEAD=0` for games that always wait for the video core, `MIDFRAME=0` for games that always do so in the middle of their frames |
| `app FOLDER PICTURES` | Saves pictures of all screens in the folder `PICTURES`. `FOLDER` is the SD card. It gets deleted first |
| `timing`, `fifo`, `ios` | `CASE=n` with `OPS=1` (`timing`) or `SHOW=1` (`ios`), `DUMP=n` with `OPS=1` (`fifo`) |
| `disc cases SEED COUNT`, `disc threads SEED COUNT` | `SHOW=1` prints how much was ready when the game asked for it, each time that it was played |
| `start ELF CIA SD_CARD` | When the time is up, it prints what each thread is waiting for, and the functions on its stack. The SD card stays in the folder `dolphin3ds-tests` for temporary files, with the app's `dolphin.log` |

One more test needs the log of a real game: `jit game SEED COUNT dolphin.log` calls each function that the
log has the code of, with made-up arguments in made-up memory, and compares what the interpreter and the JIT
make of it. When a function stumbles over a made-up value, such as a number where it expects an address, the
test finds out where that value came from, puts a better one there, and starts again. `ONLY=80012345` tries
only that function, `CASES=n` is how many calls there are for each seed, and `UNTESTED=1` lists the functions
that never got to their end. With `TIERS=1`, `FIRSTRUNS=1`, `ABI=1` and `IRQ=n`, the JIT does what it does on
a 3DS.

All of these programs find the memory mapped as Wii games do it, without the end of MEM2, which belongs to
IOS. With `WHOLEMAP=1`, it's as at the start of a game, when all of it is there.

With `FIRSTRUNS=1`, blocks are compiled as the `.firm` does it: on another core, while the program goes on in
the interpreter. To get the same result each time, the test makes up when the other core does its part.
`BACKGROUND=threads` uses a real thread instead, and with `BACKGROUND=0`, it's all done by one core, as in the
CIA.

Three others aren't part of `run-tests.py`, as there's no simple right or wrong for them:

- `gpu pixels CASES SEED` compares the colours of random materials with Dolphin's. The 3DS GPU can't do all
  that a GameCube can, so a few of them are only close.
- `gpu materials 300 < dolphin.log` does that with the materials of a real game. Stop the game with HOME,
  and the log has them.
- `frameskip` shows what the automatic frame skipping does with different loads.

## How fast is it?

These programs count instructions, and estimate the cycles of the 3DS's CPU with a simple model of it (one
instruction at a time, caches, waiting for results). It's good for comparing two versions of the same code.
Real numbers are only in `dolphin.log`.

```sh
cd ../../build-tests
# The JIT's code, block by block, for a program that's built like a game
PROFILE=1 HOTPC=1 TOP=20 MAX=10000000 bin/jit guest-programs/game/game-O2.elf
# The tree of function calls that dolphin.log has, for the same program
CALLTREE=1 MAX=10000000 bin/jit guest-programs/game/game-O2.elf
# The busiest blocks of a real game, compiled like on the 3DS, and 20,000 cycles of each
bin/jit hot dolphin.log
TICKS=20000 bin/jit hot dolphin.log
# A report like those in dolphin.log for a program
REPORT=report.txt TIERS=1 JITONLY=1 MAX=60000000 bin/jit guest-programs/game/game-O2.elf
# How long the JIT itself takes: it compiles all blocks of a real game 5 times. The checksums say
# whether another version of it makes the same code, and CODE=file writes that.
time bin/jit compile 5 dolphin.log
# Reading the controls
bin/control-cost
# How long made-up games wait for a model of an SD card, compared to reading only what they ask for
bin/disc time 1 12
# Converting the vertices of a picture that a dolphin.log describes, one line for each of its materials
env $(../Tools/Dolphin3DS/elf/vertex-offsets.sh) bin/vertex-cost Binaries/Dolphin3DS.elf dolphin.log
```

`control-cost` and `vertex-cost` run functions of the finished 3DS build, so they need one. `wii-remote ELF`
prints what the emulated Wii Remote and GameCube controller report for a random sequence of buttons and
settings, to compare two builds.

## Tools

| Script | What it does |
| --- | --- |
| `crash-dump.py DUMP [ELF]` | Explains a crash dump of Luma3DS: registers, and with the ELF of the same build also the functions on the stack |
| `game-code.py LOG` | Disassembles the busiest pieces of the game's code that a `dolphin.log` lists |
| `draw-code.py LOG` | Shows what Boost has seen in a game: which function called which one, which of them can be skipped, and why the others can't |
| `code-checksum.py FILE...` | The checksum of the code in an ELF or CIA. The first line of `dolphin.log` has the same, so it says which build a log is from |
| `ui/make-fonts.py` | Draws the letters, icons and logo of the app's screens into `ui-fonts.bin`. `--help` says what it needs |
| `ui/make-images.py` | Makes the banner and the icon for the HOME Menu from the pictures in `docs/images` |
| `assemble-shaders.sh` | Assembles the renderer's vertex shaders after a change of a `.v.pica` file. Needs `picasso` from devkitPro |

## What they can't show

- How fast something really is on a 3DS.
- Mistakes that only show with the ARM11's order of memory accesses. A PC is stricter there.
- What the real 3DS GPU does with something that its model in `gpu/pica.cpp` doesn't know. It has only what the
  renderer uses.
- How the 3DS's real system, its sound chip, its Wi-Fi and its SD card behave. `start` only has simple
  stand-ins for them.

Three differences are known and allowed for:

- The ARM11 has no multiply-add for doubles that only rounds once. The tests let Dolphin's interpreter round
  twice, too.
- Colours can be off by 1 or 2 of 255, because the 3DS GPU keeps fewer bits.
- With other seeds, about one of 20,000 cases of `vertices` is off by a little more, because of rounding.

## Where is what?

| Folder | What |
| --- | --- |
| `jit`, `jit/guest` | The JIT's test, and the PowerPC programs for it |
| `arm` | A simulator for the ARM11 code that the JIT and the vertex converter write |
| `gpu` | The model of the 3DS GPU and the tests with it |
| `vertices`, `copies`, `commands`, `ahead`, `frameskip` | Video |
| `mixer`, `output`, `voices` | Sound |
| `app` | The app's own screens, with stand-ins for libctru and for the parts of Dolphin that run a game |
| `disc` | Reading ahead from the disc image |
| `timing`, `fifo`, `ios`, `original.patch` | Tests against the code from before the port. The patch makes that compile in here |
| `elf` | Runs functions of the finished 3DS build, or the app until it shows the list of games, one ARM instruction at a time. `kernel.h` stands in for the 3DS's system |
| `libraries` | Stand-ins for the few things that the tests need from other libraries |
