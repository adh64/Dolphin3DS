# How Dolphin3DS works

This is about the inside of Dolphin3DS: what's different from Dolphin on a PC, why, and what the numbers
on the bottom screen and in the log mean. [README.md](../README.md) says how to install and use it.

A New 3DS has an ARM11 CPU with 804 MHz. It has to do the work of the GameCube's 486 MHz PowerPC, or the
Wii's with 729 MHz, and each PowerPC instruction takes more than one ARM instruction. The 3DS's GPU has no
programmable pixel shaders for the GameCube's colour combiners. And there are 178 MB of RAM at most for the
emulator, the emulated RAM and everything else. Most of what's described here is about these three things.

**Contents:** [The bottom screen](#the-bottom-screen) • [The log](#the-log) • [What the port
changes](#what-the-port-changes) • [Memory](#memory) • [The JIT and other speed
settings](#the-jit-and-other-speed-settings) • [Known loops](#known-loops) • [Boost](#boost) • [The 3DS
GPU renderer](#the-3ds-gpu-renderer) • [Ideas for making it faster](#ideas-for-making-it-faster)

## The bottom screen

While a game runs, the bottom screen shows:

* **Speed:** as a percentage of a real GameCube or Wii, with a graph of the last minute. `FPS` are the
  frames that you see. The game may be making more of them.
* **[Boost](#boost):** whether it's on, and how much less work the frames that aren't shown are for the
  game because of that.
* **The way to the menu** that HOME opens. If something goes wrong, it says so in its place, for example when
  the game hasn't shown a new picture for 15 seconds.

With `Speed and memory lines` in the settings or in that menu, there are numbers instead, for a closer look:

| Line | What it says |
| --- | --- |
| `Video` | How much of its time the video core works, how many of the game's frames were `drawn` (the others were skipped), how long the emulated CPU `waits` for video, and how long the `JIT` takes to compile code |
| `Game` | What the emulated CPU's core does: the game's own code, the console's timed `events`, mixing the game's `sound`, and instructions that the JIT leaves to the `interpreter` |
| `Commands`, `Textures` | What the video core does: read the game's graphics commands, set up the 3DS GPU for a draw (`state`), convert `vertices` and textures, copy and show pictures (`copies`), and wait for the `3DS GPU` |
| `draws in` | The game's draws in each drawn frame, in how many the 3DS GPU got them after merging, the triangles, and the textures that had to be converted, with how many of their tiles core 3 has done |
| `commands/s` | The game's graphics commands, and how often the CPU waited for video |
| `Of 1000 cycles` | On the emulated CPU's core: the instructions `done`, and the cycles that it waited for `code` and for `data` from memory |
| `frames` | How many were shown, the free memory, and the `heap`, the memory that Dolphin itself uses |

Dolphin's warnings and errors follow below, shortened to fit. The game's own debug output (`OSREPORT`), the
list of files it opens, and the reports for the log are left out.

## The log

`sdmc:/3ds/Dolphin/Cache/Logs/dolphin.log` is about a single session. Dolphin3DS deletes the old one when it
starts, and makes a new one when a game starts or something goes wrong. So copy it before you open Dolphin3DS
again. Its first line names the build, with a checksum of its code. A thread on core 3 writes it, so that
nothing has to wait for the SD card. (If the console itself crashes, the last lines before that may be
missing.) Besides Dolphin's warnings and errors, it has these lines:

| Lines | What they say |
| --- | --- |
| `The start of Dolphin3DS took`, `Getting ready for games took` | How long that was, and how much of it the SD card needed |
| `Profile:` | After a minute, then every five minutes, and when you stop the game: the speed since the last of these reports, also of every five seconds, what the video core and the emulated CPU spent their time on, how long they waited for each other and why, the busiest pieces of the game's code, where its branches usually lead, and a tree of the functions that call each other with the share of the time that each of them takes |
| `Game:` | What the game was doing when you stopped it: the CPU's registers, the game's threads, and which functions they were in. If the game looks frozen, because it hasn't shown a new picture for 10 seconds (or for 2 when you stop it), there's more: the lists and objects that it was working with, the code around, how often that ran before it was compiled, and what the game did for the first time just before |
| `JitArm11:` | How many blocks of compiled code there were from the last session, how many are kept for the next one, and what else the JIT has to say |
| `Boost:` | When and why Boost watched the game, and how much that has helped |
| `Drawing code:` | What it found each time. For the first few times, there are also the functions that can be left out, and everything it has seen in a compact form (`Tools/Dolphin3DS/draw-code.py` reads that) |
| `Trace:` | What both of them did in the last few frames, with the time of each step |
| `Picture:` | What was on the screen when you stopped the game: what the game drew, in which order, and with which colours, lights, textures and blending |
| `Approximate colours:` | Effects that the 3DS GPU can't do exactly |
| `EFB copy to` | A copy of the picture that the game needs in its memory. The game has to wait for the video core before each of these |
| `Invalid read`, `Invalid write` | The game used an address where there's nothing, so the emulator has probably made a mistake somewhere before. With the place in the game's code, the CPU's registers, the functions that led there, their code and the memory around it |
| `The game went on at` | The game jumped to an address where there's no code. The next lines say what the CPU's registers and the stack looked like, which exceptions and interrupts came last, and which blocks of code ran last |
| `Memory:` | How much is free, how much Dolphin itself uses (the heap), and in how many pieces the free memory in between is. Each time the heap has grown by 4 MB, also what holds it |
| `Input:` | Your buttons, on their way from the 3DS to the game |

If Dolphin3DS has to stop, it shows the reason and Dolphin's last messages on the bottom screen, and waits
for START.

## What the port changes

* **Build system:** a `NINTENDO_3DS` CMake target with the new ARM11 JIT and the generic CPU
  backends (cached interpreter and interpreter; no fastmem), no Qt, Vulkan, OpenGL, SDL, libusb or hidapi,
  and the bundled mbedtls.
* **Common:** `u32`/`s32` pinned to `unsigned int`/`int`, because newlib ARM uses `long` for
  `uint32_t`. Plus a memory arena without fastmem, kernel-backed large allocations, and fixes for
  `pread`/`pwrite`/`dirname`, threads, timers and paths. Sys is read from the CIA's RomFS, and
  `sdmc:/3ds/Dolphin/` is the user folder.
* **Networking:** Dolphin's socket code adapted to libctru's BSD sockets. mbedtls gets entropy from
  the PS hardware RNG. WiiConnect24, which downloaded the weather and the news for the Wii's channels, is
  turned off.
* **Audio:** `NDSPStream`, an audio backend on the 3DS DSP.
* **Input:** a `CTR` ControllerInterface backend for the buttons, Circle Pad, C-Stick and touch
  screen.
* **Video:** the 3DS GPU renderer (below) draws into a half-resolution EFB in VRAM and shows it on
  the top screen: 320×240 pixels for 4:3, 400×225 for Wii games in widescreen, or all of the screen if
  that's what the settings say. With the software renderer, frames go through a callback and the
  frontend scales the XFB.
* **Threads:** `pthread_create` gets 256 KB stacks. The emulated CPU runs on core 0, and the video
  thread on core 2. All sound, disc reads and Dolphin's other helpers run on core 3. Officially that
  one is reserved for the system, but Luma3DS lets every app use it. Dolphin3DS tries that at the
  start; if no thread gets to run there, they go to core 2 with the video thread. `dolphin.log` says
  which cores it uses.
  * The CPU and video threads run at a lower priority than the system's and Dolphin's helper threads,
    so a busy core can't starve them.
  * libctru's own threads for the GPU's events and for the DSP are kept off core 0, where they would
    interrupt the emulated CPU hundreds of times a second.
  * Core 1 is left alone: using it as well as core 2 can freeze the console when the Rosalina menu
    opens (ctr64 found this).
  * In the `.firm` version, there's no system that needs core 1, and it gets the sound.
* **Frontend** (`Source/Core/Dolphin3DS/`): the console UI, game list, first-run settings, the
  memory mode check, the heap manager, the RomFS mount and SD folder layout (`Storage.cpp`,
  `Settings.cpp`), and the CIA RSF, icon and banner.
* **SD card:** each request to it takes almost 10 milliseconds, even for a few bytes. Looking for a file
  that isn't there takes two of them, and Dolphin looks for hundreds at its start. So the port
  * asks what's in a folder once, and remembers it (`CardFolders.cpp`, a layer between the C library and
    libctru). Nothing else writes to Dolphin's folder while Dolphin3DS runs.
  * reads and writes small files in one go, and leaves files alone that haven't changed.
  * only does what the list of games needs at its start. The emulated Wii's folders and settings, the
    controls and Dolphin's `Sys` folder come with the first game.
  * lets a thread on core 3 write the log and `fst.bin`, the list of the emulated Wii's files, which
    changes whenever a game makes or deletes one (`Common/CTR/BackgroundFile.cpp`).

  A folder isn't deleted while it's open: the 3DS doesn't answer that for a long time. With a full,
  write-protected or damaged card, nothing is tried again forever. While the app is busy, something moves
  on the bottom screen, and it names the current step. If a step takes more than 10 seconds, it also says
  which file it's waiting for and where in the code, so a photo is enough to find the reason.

* **The `.firm` version:** the same program without the 3DS's system. A small kernel in
  [`Source/Firm`](../Source/Firm/README.md) takes its place.

## Memory

The CIA's header asks for the New 3DS **178 MB** mode (memory type 7), so the console switches to it
when Dolphin3DS starts. No app jump or Luma setting is needed. `About Dolphin3DS` in the settings shows
how much it got. If that's less than 124 MB (on an Old 3DS, for example), it says so and lets you exit.

In the 178 MB mode the system keeps only 46 MB for itself instead of 100 MB. Retail games never use
it, and how the HOME Menu and system applets behave in it isn't documented. If they misbehave,
change `SystemModeExt` in `Source/Core/Dolphin3DS/resources/Dolphin3DS.rsf` from `178MB` to `124MB` and
build the CIA again. That's enough for GameCube games only.

The `.firm` version has all 256 MB, less than 1 MB of which belongs to its kernel. Compiled
code gets about 19 MB there instead of 8: it goes on behind the program, as far as branches reach.

Dolphin3DS doesn't split memory up front. Its heap grows and shrinks as needed, and the big
emulated memory blocks come straight from the kernel. All free memory is shared.

| What | GameCube | Wii |
| --- | --- | --- |
| Dolphin3DS code + data + static buffers | 12 MB | 12 MB |
| JIT code cache | 8 MB | 8 MB |
| Linear heap (GPU vertices, textures and commands, framebuffers, audio) | 15.75 MB | 15.75 MB |
| Emulated MEM1 (24 MB) + L1 cache | 24.25 MB | 24.25 MB |
| Fake VMEM (GameCube TLB hack) / MEM2 | 32 MB | 64 MB |
| ARAM (on Wii, it lives inside MEM2) | 16 MB | — |
| GPU FIFO | 2 MB | 2 MB |
| **Left for everything else, 178 MB mode** | **~70 MB** | **~54 MB** |
| (in the 124 MB mode, if you change the RSF) | ~16 MB | too little |

That's for the CIA. The `.firm` has more: its linear heap is 47.75 MB, with up to 32 MB for textures
(instead of 9.5 MB) and 7.5 MB for models that stay there (instead of 3.5 MB).

What the port does to save memory:

* **No fixed heap split.** libctru normally caps the heap at 96 MB and leaves the rest of the 124 MB
  unusable. Now newlib's heap grows on demand (`HeapCTR.cpp`) and emulated RAM is mapped directly
  from the kernel (`Common/CTR/CTRMemory.cpp`).
* **No CPU cache lookup tables (8 MB).** Dolphin keeps 4 MB of lookup tables per emulated CPU
  cache. On the 3DS it searches the 8 ways of a cache set instead.
* **No MEM1 padding (8 MB).** Dolphin pads MEM1 from 24 MB to 32 MB for address masking. On the 3DS
  the padding overlaps the start of the next region instead of being allocated.
* **Triforce buffers on demand (7.5 MB).** The Triforce media board's buffers are only allocated
  for Triforce games.
* **Smaller code (−2 MB).** The code is built with `-O2` instead of `-O3`, and with `-Os` for code
  off the emulation hot path. Unused data is dropped at link time.
* **Small video buffers that grow (−30 MB).** Dolphin allocates a 16 MB texture-decoding buffer and
  a 16 MB vertex buffer up front for the worst case. On the 3DS both start at 1 MB and grow only
  when a game needs more. Without this, Dolphin ran out of heap while starting a game.
* **XFB buffer reserved up front.** The software renderer decodes the game's frame (up to 1.4 MB)
  every frame. Its 2 MB buffer is allocated at start-up, so showing a frame never needs a new
  allocation later. If a texture buffer still can't be allocated, that texture or frame is
  skipped instead of crashing.
* **No second texture cache.** Dolphin's own texture cache decoded every texture a game used into
  its own memory, although both 3DS renderers read textures from emulated RAM themselves. On the 3DS
  it is left out of drawing, along with the shader work that goes with it.
* **Small JIT tables.** Dolphin's JITs keep three per-instruction bit sets that would need 128 MB
  each; the PC versions reserve that address space and use only what they touch. The 3DS can't
  do that, so they are kept as 4 KB pieces made on demand. (Without this, neither the JIT nor the
  cached interpreter could start, and every game ran on the slow interpreter.)
* **Small starting heap.** The heap starts at 4 MB (16 MB before) and grows as needed, so memory
  Dolphin doesn't use stays free for emulated RAM.
* **No virtual Wii SD card by default.** Dolphin would otherwise create a 128 MB image on the SD
  card.
* **No threads for texture packs (−1 MB).** Dolphin starts four of them with every game, each with a stack
  of its own.
* **Software renderer textures made on first use (−29 MB).** VideoCommon creates textures for a
  GPU's EFB (seven 1.3 MB textures), a 10 MB EFB encoding texture and a 10 MB staging texture for
  each EFB copy. The software renderer keeps its own EFB and never touches most of them, so on
  the 3DS a texture's memory is only allocated when something reads or writes it, and an EFB copy
  allocates only the rows it writes (1.3 MB at most).
* **MMIO handlers in pages (−8 MB).** Dolphin keeps a handler for every possible 8, 16 and 32-bit
  hardware register address, 458,752 of them, though only a few hundred exist. On the 3DS they are
  kept in pages of 32, made when a handler in them is first used.
* **Smaller audio queues (−5 MB).** Each of the mixer's 12 sample queues holds 256 blocks of audio
  (5 s at the Wii Remote speaker's rate). On the 3DS they hold 64, still above the 80 ms buffer.
* **Smaller JIT analysis buffer (−2.7 MB).** The JIT analyzes at most 2,000 instructions per block
  instead of 32,000. Longer blocks don't occur in practice; one would just be split.

If Dolphin3DS runs out of memory anyway, the error screen and the log list the biggest
allocations still held (64 KB or more) with the code addresses that made them
(`HeapCensus.cpp`). `arm-none-eabi-addr2line -f -C -e Dolphin3DS.elf` on those addresses shows who is
holding the memory, with the ELF of the same build.

## The JIT and other speed settings

These are on by default (`Config/Dolphin.ini` and `Config/GFX.ini`):

* **ARM11 JIT** (`CPUCore = 6`, `Source/Core/Core/PowerPC/JitArm11/`): compiles each block of
  PowerPC code into ARM11 code in an 8 MB code cache (made executable with Luma's
  `svcControlProcessMemory`).
  * **Registers:** the game registers a block uses most stay in ARM and VFP registers (six to eight
    integer and up to twelve floating-point ones), also across the rounds of a loop. Before compiling
    a block, the JIT works out which results are read later, and doesn't store the others. For that,
    it also looks through the code that comes after the block, at up to 60 instructions, or 200 for
    busy code. When a function calls another one or returns, that goes by the rules that the
    GameCube's and the Wii's compilers follow: they say which registers a function may leave garbage
    in.
  * **Copies and small sums** cost nothing at first. The JIT only notes that a game register is
    another value plus a constant, and adds it once something needs the sum itself. Loads and stores
    take the constant as their own offset. In a loop that goes through arrays, they also move the
    pointers along.
  * **Pairs:** registers that are next to each other, in the emulated RAM or in Dolphin's own list of
    them, are loaded and stored two at a time (`LDRD` and `STRD`). For that, the ARM11 only wants
    addresses that are a multiple of four. The JIT tries that out at each start, and does without
    pairs if it isn't so.
  * **Byte order:** the compiled code runs with the ARM CPU in big-endian mode, the byte order of the
    GameCube and Wii, so values never have to be turned around. It only switches back while Dolphin's
    own code runs.
  * **Compares** are left to the branch that uses them, which usually makes it two ARM instructions
    for both.
  * **Memory:** the emulated RAM is in one piece, so its host address is the game's address plus a
    constant, and a load or store is one instruction, compiled for the part of the RAM where it went
    the first time. Nothing checks beforehand that it still goes there. If it doesn't, there's no
    memory at the host address, so the 3DS's CPU raises a data abort. Dolphin3DS catches it, and
    compiles the block again for that. Hardware registers and everything else that isn't RAM take
    Dolphin's normal path.
  * **The console's addresses:** in the `.firm`, compiled code finds the emulated RAM where it is on a
    GameCube or Wii, at 0x80000000 and 0x90000000. So that constant is 0, and a register that has an
    address is all that a load or store needs, without another one for the host address. An address in
    the other part of the RAM than expected is fine there, too. The 3DS's own system doesn't let
    programs use these addresses, so the CIA can't do it.
  * **Global variables:** GameCube and Wii games have two registers that always point to their small
    global variables. The host addresses of these variables are known as long as both stay the same,
    so the JIT keeps a table of them.
  * **The test of that:** at each game start, the JIT tries a few data aborts first. If they can't be
    caught, or if the app didn't get to the end of this test the last time (then
    `Config/Dolphin3DS.abort-test` is still there), a block checks each pointer once before it uses
    it. `dolphin.log` says which: "memory accesses without checks" or "with checks". To test it again,
    delete that file.
  * **Graphics commands:** what a game writes to the graphics chip's FIFO goes into a buffer whose
    position stays in a register. Whether there's enough to hand over is only checked at the end of a
    block or of a round of a loop, not after every write.
  * **Floating point:** single-precision values stay singles, also in Dolphin's register file, and
    paired singles are done as two singles on the VFP. Loads and stores go straight to the VFP. One
    bit per register says whether it holds a double or singles. A block is compiled for what it finds
    in the registers it uses, and checks that with a single test, or not at all if the blocks before
    it are known to leave the same.
  * **Quantized loads and stores** are compiled for the GQR value seen at compile time, with a check.
  * **Short skips:** if a branch only skips up to five simple instructions, those become conditional
    ARM instructions, and nothing has to jump.
  * **Blocks** go on past conditional branches and into short functions, and jump straight to each
    other while the timing slice lasts. They end where the game's own paths join again, so most
    code is compiled once. Where the next address isn't known in advance (a call of a virtual
    function, for example), a table with room for 32,768 blocks says where its code is.
  * **Loops** of up to 48 instructions are one block, with their most used registers in ARM registers
    all the time, also if there are branches in them or if they start in the middle.
  * **Function calls** leave a note on the stack where the compiled code after the call is. The
    function's return jumps there if the game really returns to that address, so the ARM CPU can
    predict where it goes.
  * **Code that hardly runs:** a game runs a lot of its code only a few times, while it loads something
    for example. Compiling a block costs about as much as running it 35 times in the interpreter
    (counted on a PC), so that's where it runs the first 16 to 31 times. Meanwhile, the JIT notes which
    way each branch goes, and which functions get called from where.
  * **On another core:** in the `.firm` version, the fourth core compiles the blocks (`StartJob` in
    `JitArm11.cpp`). When a block has almost had its first runs, the game's core writes down what the JIT has to
    know about the emulated CPU, and goes on with the game in the interpreter until the block is ready. The
    other core never touches anything that the game's core may change meanwhile. If the game's code isn't the same
    any more at the end, the result is thrown away. Then the game's core only has to add the block to the others.
  * **Multiplications** are done twice, and a third time if the results differ. Cemu3DS's tests have shown that
    a New 3DS sometimes loses the result of a multiplication when an instruction shortly before it has to wait for
    memory.
  * **Busy code:** most of a game's time goes into very little of its code. The JIT finds out which by
    looking at where the game is each time a timing slice ends. It compiles those blocks once more with
    extra effort, and puts them next to each other in a part of the code cache of their own. Blocks
    start where a line of the ARM CPU's cache does, so that it has fewer lines to load. Every few
    seconds, all these counts are halved: code that only runs now and then doesn't take the room of
    code that's always busy.
  * **The usual path:** a block follows the path that the game took in these first runs for up to 128
    instructions, into the functions and back out of them, and leaves the rest to short exits. Before
    it compiles a busy block again, the JIT watches the game go through it three more times. When the
    game loads other code to the same place, all this is forgotten.
  * **Interrupts:** games switch interrupts off and back on thousands of times a second, around
    whatever an interrupt must not see half done. The block of a busy function goes on after that. It
    only leaves for an interrupt that has been waiting when they come back on.
  * **Instructions of an operating system:** with each interrupt, and with each change to another thread,
    a game saves and loads the CPU's special registers, reads the clock, makes a system call or
    returns from an interrupt (`JitArm11_System.cpp`). The JIT has its own code for nearly all of that,
    so the game's code hardly ever leaves for the interpreter. An interrupt begins with the CPU's address
    translation turned off, so its first instructions are compiled for the RAM's real addresses.
  * **Short loops:** a busy loop of up to 16 instructions that usually goes around many times gets up
    to four rounds in one block, one behind the other. That saves most of the jumps, and the JIT can
    reorder the instructions of different rounds (see below).
  * **Waiting loops:** a loop that only waits for something, an interrupt for example, doesn't have to go
    around: the JIT goes straight to the next event. That also works if the loop calls a small function,
    such as one that returns how many pictures the TV has had so far.
  * **Singles and doubles:** a PowerPC register holds a double, but a game's 3D maths is made of singles,
    which take the ARM11 less time. The JIT keeps them as singles, and each block checks at its start
    that they are. If they aren't, a short routine changes them right there, unless they would lose
    something. After something unusual, a block may have to compute with doubles for a while. The JIT
    tries singles again after about a second, and then less and less often.
  * **Tables:** a loop that goes through a table or an array asks the CPU's cache for the data of a later
    round, about 48 of the game's instructions ahead. The memory can fetch it while the loop goes on.
  * **Order of the instructions:** the ARM11 runs one instruction after the other, and waits up to eight
    cycles if one needs the result of the last. So the JIT reorders the instructions in such a way that
    others fill these gaps. For most code, it does that in one go: when an instruction would have to
    wait, it takes one of the next few that needn't. In the busy blocks, it also works out how much
    depends on each instruction, and moves them across the short exits and the game's memory accesses.
    To have more freedom for that, it takes the ARM CPU's registers in turn there.
  * **Code cache:** when its 8 MB are full (6 MB for normal blocks and 2 MB for busy ones), the oldest
    blocks make room for new ones, a little at a time. The rest stays compiled. If the game gets to a
    block again that was dropped, the interpreter runs it 8 more times before it's compiled again:
    otherwise, code that hardly runs would keep dropping code that the game needs all the time. After
    compiling a block, only that block's lines are thrown out of the ARM CPU's instruction cache, and
    not everything in it (that takes Luma3DS's `svcCustomBackdoor`).
  * **Code that comes back:** games load the code of a level or a menu over that of the last one. The
    old code's blocks stay in the code cache, out of use. When the game gets to an address again that
    there's such a block for, the JIT compares checksums of the game's code, and looks at whether
    everything else is still as it was when the block was compiled. If so, it's back in use.
  * **Compiled code on the SD card:** when a game stops, all of its blocks go into a file in
    `Cache/JIT/`. The next session starts with them, as if the game had only loaded other code
    meanwhile. In the `.firm`, core 3 writes it while the list of games is already back. The file is for
    one build of Dolphin3DS and one choice of settings. While the game runs,
    it has another name (`.tmp`). It only gets the right one back if the game ends in an orderly way
    and hasn't used addresses where there's nothing. So code that's wrong isn't there for long.
  * **Accuracy:** multiply-adds round the product first (the ARM11 has no fused multiply-add; set
    `AccurateFmadds = True` under `[Core]` for exact results at some cost), and subnormal numbers
    count as zero.
  * **Tests:** the whole JIT is tested on a PC, with its ARM code in a small simulator. About 350
    compiled PowerPC programs and tens of thousands of random ones run once with Dolphin's
    interpreter and once with the JIT, with interrupts, code cache overflows and strict
    instruction cache rules, and registers and memory must match.
  * **Cache instructions:** `dcbst` and `dcbi` cost nothing, and `dcbf` only looks up whether there
    is compiled code at that address. Games flush all data that they give to the graphics chip, with
    a short loop over its lines. The JIT knows this loop, and does it in one go.
  * **`careful`** (`JITCompatible = True` under `[Core]`): blocks don't follow the usual path,
    busy code isn't compiled again, instructions stay in the game's order, loops and short skips aren't
    treated in a special way, sums aren't put off, each block checks its pointers before it uses them,
    all registers are stored at calls and returns, and nothing runs in the interpreter first.
  * If the JIT can't start, for example because the code memory can't be made executable,
    Dolphin3DS falls back to the cached interpreter, and says so in `dolphin.log`.
* **Cached interpreter** (`CPUCore = 5`): decodes each block of PowerPC code once and replays it,
  about twice as fast as the plain interpreter, and it skips the game's idle loops (waiting for the
  next frame costs nothing). Its code cache is 8 MB on the 3DS, and its block map was cut from
  16 MB to 0.5 MB. If memory runs short it falls back to the plain interpreter.
* **Fast disc speed** (`FastDiscSpeed = True`): disc reads finish at once.
* **Game ahead of video** (`GameAheadOfVideo = True` under `[Core]`): most games wait at the end of
  each frame until the graphics chip is done with it. With that, the 3DS's two cores mostly take
  turns. Here the game hears that the chip is done as soon as it asks, and goes on with its next
  frame while the video core still draws the last one. It's never more than one frame ahead.
  * A game may change a frame's data as soon as it hears that the chip is done with it. Dolphin3DS
    looks again at some of what the video core has read late. If the game has changed that, both stay
    in step for a while, and `dolphin.log` says so. Large textures don't count, as a game that plays a
    movie changes those all the time.
  * Both also stay in step while the video core writes something to the emulated RAM that the game may
    read, such as a screen copy. If the game hasn't touched the last few copies to the same place, it only
    draws with them, and doesn't have to wait.
  * A game that looks at the graphics chip's registers would see that it's far behind. Some do that in each
    frame: the Galaxy games only want to know how far the chip is before they tell it where to stop for the
    next frame. So the game sees the chip where it would be if it were done, and a stop that it sets takes
    effect when the video core gets there.
  * If the game has nothing to do but wait for the video core, it goes on as soon as that sends it an
    interrupt.
  * Many games also have nothing to do for a while in the middle of a frame, mostly because they wait
    for the TV's next picture. They go on there while the video core is still busy. If a game was
    waiting for the video core after all, for a mark between its commands for example, then the time
    that has passed for it is lost, so it waits properly for the next 60 frames or more.
  * **L** in the game list turns this off (`always, in step`).
* **Auto frameskip:** after each frame, Dolphin3DS works out whether drawing holds the game back: whether
  the emulated CPU waits for the video core for more than 4% of the time, and for longer than it has
  to spare. As long as that's so, it skips up to 3 frames after each one that it draws.
* **Command FIFO:** the game's commands go straight to where the video thread reads them, in emulated
  RAM, instead of a buffer from which they would be copied. The emulated CPU tells the video thread
  about them 2 KB at a time, and that takes up to 4 KB of them at a time. Dolphin does both for every
  32 bytes, and that bookkeeping took longer than most commands. Everything the game could notice it
  by, such as a hardware register, hands over the rest first.
* **Reading the commands:** with the 3DS GPU renderer, one short loop reads the game's graphics
  commands right where the game wrote them. Dolphin copies them first, and keeps the state of its
  own shaders and pipelines up to date with each of them, which nothing here needs.
* **Timed events:** Dolphin's emulated TV output and sound transfer wake up about 36,000 times a
  second, mostly to count. Here they wake up when something happens that the game can see, and
  catch up on the counting when it looks. The sound chip's program would be asked a thousand times a
  second whether it has something to say. Now that's only done while it may have. The Wii's second
  processor (IOS) looked 1,500 times a second whether one of its devices has something to do. Now each
  device says when that's the case the next time, which is about 190 times a second while a Wii Remote
  is on. And a disc drive that plays no music sends no silence to the mixer any more. Dolphin also stops
  the game's code after 50,000 cycles at the latest, and the JIT needs a few more stops to find busy
  code. The game's code doesn't leave for Dolphin's main loop then: it calls what there is to do like
  a function, and goes on right behind that. After 16 stops, it's the main loop's turn once.
* **Sound mixing:** a real console's DSP mixes the game's sounds beside its CPU. Here, core 3 does. The
  game gets the DSP's answer about as late as on a real console, or once the mixing is done. It only
  has to wait if that isn't the case until shortly before the next piece of sound. 240 made-up games
  got exactly the same sound with and without that on a PC. The GameCube's
  AX sound ucode also reads, resamples and mixes whole blocks of samples at once. If core 3 can't be
  used, the emulated CPU's core mixes in between.
* **Sound output:** Dolphin has 12 sources of sound: the game, music from the disc, the speakers of
  four Wii Remotes, GBAs and so on. It resamples and mixes all of them all the time, which took an
  estimated third of core 3, and made the game's own sound start late. Now sources that have been
  silent for a second only keep their place, and the game's sound goes first.
* **Sound of slow games:** a game below full speed makes too little sound. Dolphin fills the gaps by going
  back and playing the last pieces again, which sounds rough and repeats drum beats. With the setting
  "Smooth sound", it gets slower together with the game instead and keeps its pitch
  (`AudioCommon/TimeStretcher.cpp`): now and then, it blends into a place a few periods back where the waveform looks the same. It avoids places with the start
  of a beat, and has more sound waiting the slower the game is, so that there's a choice. At full speed, it
  changes nothing.
* **Controllers at rest:** the emulated Wii Remote tells the game 200 times a second what it's doing.
  In Mario Galaxy 2, working out how it moves, tilts and points took half of all the time that the
  console's timed events need. Now that's only done while something moves it: the C-Stick, the touch
  screen, or a movement that goes on. And as long as nothing at all has changed on the 3DS since the
  last time, the game gets the same state again. GameCube controllers do that, too.
* **Disc reads:** Wii discs (.iso, .wbfs) are read up to eight 32 KB blocks per SD card request,
  and read-only files skip newlib's 1 KB stdio buffer. RVZ Wii images skip decryption entirely,
  so a zstd RVZ (`dolphin-tool convert -f rvz -c zstd -l 5`) is a good choice for Wii games.
* **Reading ahead:** an SD card needs several milliseconds for each read, however small it is, and games
  load hundreds of small files. Mario Galaxy 2 reads 443 of them in its first 42 seconds. So while the
  disc thread on core 3 has nothing else to do, it goes on with the file that the game is reading, and
  then with whatever came next the last time (`Core/HW/DVD/ReadAhead.cpp`). That order is kept in
  `Cache/Disc/`. Up to 1 MB of data waits in memory until the game asks for it, and then it doesn't have
  to wait for the disc thread at all. If Dolphin runs out of memory, it gets that part back first. The game
  still gets its data after the time that its disc drive would take, so only the waiting gets shorter.
* **Late disc reads:** when the SD card takes longer than the game expects its disc drive to, the game
  goes on with whatever else it has to do, and gets its data as soon as it's there.
* **Dual core for every game** (`AlwaysDualCore = True` under `[Core]`): Dolphin turns dual core off
  for about 100 games it knows to be unstable with it, Sonic Adventure 2 Battle among them. On the
  3DS that would put all the work on one core, so they use both here. Your own `CPUThread` in
  `Config/GameSettings` always counts. `Draw on the second core` in the settings changes it:
  * `on`: every game uses both cores, and runs ahead of the video (see above).
  * `in step`: every game uses both cores, but waits at the end of each frame until it's drawn,
    like on a GameCube or Wii.
  * `known games`: like that, but only for the games that Dolphin knows to be stable with two cores. The
    others run on one.
* **Fastest Dolphin settings** (written at the first start, and by `Reset the settings`): dual core,
  no GPU sync, idle skipping, fast disc speed, DSP HLE, branch following, no MMU, FPRF, accurate
  NaNs, FP exceptions, CPU cache or cheats, no time-drift correction, no Wii SD card; fast depth,
  no fog, no bounding box, deferred EFB cache invalidation, skip duplicate frames, fast texture
  sampling, no copy filter, 3DS GPU renderer on. Two are forced on the 3DS whatever a game's
  settings say: **fog off** and **EFB access from the CPU off**. Every CPU read of the EFB made
  the emulated CPU wait for the video core (the Galaxy games do it every frame), and with the GPU
  renderer the values were out of date anyway.
* **Quad shading** (`SWQuadShading = True` in `GFX.ini`): the software renderer samples textures
  and runs the TEV once per 2×2 pixel block, not once per pixel. Edges and depth stay exact;
  surfaces get the detail of a 320×240 picture, which is about what the 400×240 screen shows.
  About three to four times less work per pixel.

## Known loops

Some loops take long on the ARM11 however well the JIT compiles them. The reverb in games' sound libraries
is one of them: each sample goes through a long chain of filters and delay lines, where each computation
needs the result of the last one. The console's CPU has that after three or four cycles, but the ARM11
only after eight. So it does hardly anything but wait, and a reverb can take a fifth of a game's time.

The JIT has code of its own for such loops (`Source/Core/Core/PowerPC/JitArm11/`):

| Loop | Seen in | What's different |
| --- | --- | --- |
| The best reverb of the Wii's sound library (`WiiReverb.cpp`) | New Super Mario Bros. Wii | All samples go through one filter before the next filter begins. So there are always other samples to work on until a result is there |
| The best reverb of the GameCube's sound library, and the loop behind it that mixes left and right (`GameCubeReverb.cpp`) | Sonic Adventure 2 Battle | The same |
| A search for a number in a long table (`TableSearch.cpp`) | Super Mario Galaxy 2 | It compares four entries at a time, and asks for the memory of the next ones early |

* **Finding them:** when the JIT compiles a block that starts with the first instruction of one of these
  loops, it looks at a checksum of the whole function, without the addresses in it that differ from game to
  game, and at the numbers that the function loads. If anything else is different, it's not the loop.
  Blocks that come from somewhere else end where such a loop begins.
* **The same result:** the game must not notice anything, so its registers, its memory and its clock are
  the same as after the original loop, to the last bit. If anything is unusual, for example if two delay
  lines share memory, the usual code goes on. It also does the rest of a timing slice.
* **How a reverb works:** when the game gets to the start of a round, C++ code works out how many samples
  can be done now, and makes a list of jobs: which filter, from where to where, and with which numbers. It
  splits a filter's work where a delay line ends. Then code that the JIT makes at its start
  (`*Stages.cpp`) goes through the list.
* **A new one** needs an entry in `KnownLoops.cpp`, a function that makes its list of jobs, and a test
  program in `Tools/Dolphin3DS/jit/guest`. `careful` does without all of them.
* **In the log,** each report says how often the game came to such a loop, and how many of its rounds this
  code did.

## Boost

In a scene that's too slow, only one of up to four frames is drawn. That saves all the work of the video
core, but none of the game's: it still works out where everything is on the screen, sorts it, and sends the
commands for it. A game can't leave that out by itself, because it doesn't know that nobody will see the
frame. So Dolphin3DS finds the functions that do this and nothing else, and skips them
(`Source/Core/Core/PowerPC/DrawCode/`):

1. **Watching.** The game runs in an interpreter of its own for three frames, which takes some seconds. This
   one writes down who called whom and from where, and for each register and each byte of memory, which call
   wrote it and which others read it later.
2. **Finding the functions.** A function only draws if nothing that it (or anything it calls) writes is
   ever read by a part of the game that goes on running: it only leads to graphics commands, or to values
   that are overwritten the next time. Functions that write to other hardware, switch threads, or wait for
   something never count, and neither do those that change what the graphics commands after them mean (such
   as the vertex format), if one of those is still sent.
3. **Finding what prepares a picture.** Other functions only prepare what will be drawn: where each part
   of a model is on the screen, or a list of the models in front of the camera. They count as well, if
   everyone who uses their results does. Many games, such as New Super Mario Bros. Wii, draw one
   picture and prepare the next one in the same frame. So for each function, this also works out which
   of the two pictures it's for.
4. **Leaving them out.** In a frame that won't be shown, the JIT's code goes past the calls of these
   functions. That's only done for calls that have been watched, from the same place to the same function with
   the same code, so everything that's new in the game runs. Whether the next frame will be shown is decided
   when the game sends the last command of a frame, and the video core learns that from an additional command
   there. If a game prepares its pictures in advance, this decision comes one frame earlier.
5. **Unknown objects.** The function that draws a scene often calls the code of each object through a
   pointer, and the next level has other objects. So in the frames that are shown, the JIT looks up each
   of these calls. If one of them hasn't been watched yet, or isn't harmless, the functions that led to it run
   again in all frames. And a function that goes through a list that others have prepared may also be called
   from somewhere that hasn't been watched. It returns right away while the list is missing, and from
   then on, everything that prepares something runs until the next time that Boost watches the game.
6. **Watching again.** Boost measures how much less work the hidden frames are. If that gets worse, or if a lot
   of new code has run in the meantime, it has another look, 15 seconds after the last one at the earliest.
   Each time that this doesn't help, it waits twice as long before the next one. In some games, there's little
   to find. If the hidden frames still take more than 85% of the time of others, it waits at least 4 minutes.

At least every fourth frame is drawn completely, and if there's time to spare, all of them are. What Boost knows
about a game, and whether it's on, is kept in `Cache/Boost/`.

What can go wrong: only what happened while it was watching is known. If a function does something else
later on (starting a sound when an animation ends, for example), then that happens a few frames later than
it should, when the next frame is drawn. If the game starts to read from addresses that don't exist, Boost
only leaves out what draws from then on, and if that doesn't help, it turns itself off. It does the same the
next time that the game is started if it was frozen when it was stopped: without a new picture for 10 seconds.

It's tested with three small games written for this. They check themselves, and have a library like
Nintendo's, functions that only draw, and functions that look as if they did. One of them has several scenes
with objects of their own, and one prepares each picture while it draws the one before.

## The 3DS GPU renderer

On by default. `Draw with the graphics chip` in the settings has the choice (saved as `SWUseGPU` and
`SWGpuVertices` in `GFX.ini`):

* **`on`:** the 3DS GPU (PICA200, through citro3d) does the per-vertex and the per-pixel work.
* **`careful`:** Dolphin's software renderer transforms, lights and clips every vertex on the CPU, and
  the 3DS GPU only does the per-pixel work. Much slower in 3D scenes. Try it if models are missing or
  in the wrong place.
* **`off`:** Dolphin's software renderer, all on the CPU. Slowest, closest to Dolphin on a PC.

How it draws:

* **Vertices:** the game's vertices are converted straight into a compact format for the GPU, whose
  vertex shader applies the game's position and texture matrices and the projection. Each vertex of
  a strip or fan is converted once.
* **Reading them:** the lowest byte of the GPU's register 0x22D changes how it reads vertices from main memory.
  Nobody has documented it, but Cemu3DS's measurements show that 16 takes it less time than the usual 4.
  Before the first game, Dolphin3DS draws test pictures both ways, and uses 16 if they're the same and take less
  time. If the console hangs during that, the next start leaves it out.
* **Models that bend:** each of their vertices says which of the game's matrices is for it. Another
  vertex shader has all 64 rows of them, and gets those that have changed before each draw. That
  leaves no room for lights, so the CPU still works on such models if the game lights them.
* **Shiny surfaces:** they take their texture coordinates from the normals, often as directions with a
  length of one. The vertex shaders do that too. In a 3D scene of New Super Mario Bros. Wii, two
  thirds of the 90,000 vertices per picture were like that, and nearly all others were part of models that
  bend, so the CPU needed 140 ms for them.
* **Copying them:** most draws only need their vertices collected from the game's lists and put in
  the order that the GPU reads. For each vertex format that a game uses, the renderer writes a piece
  of ARM code that does just that and nothing else, and hands it all draws that follow each other at
  once. In Super Mario Galaxy 2, that takes a bit more than a quarter of the instructions per draw.
  On a PC, 56,000 random sets of draws came out exactly as without that code.
* **Keeping them:** levels and models are the same in each picture, only seen from another place. When a
  display list comes up a second time with the same arrays, its vertices go into memory of their own,
  each of them only once, and from then on the GPU takes them from there. One of 64 is copied again
  anyway and compared, in case Dolphin has missed that the game changed something. After the third such
  case, nothing is kept any more in that game.
* **Noticing changes:** Dolphin takes a note for each kilobyte of the emulated RAM when something new gets
  there that the GPU could see. A game that changes a model has to write it back from the CPU's cache
  before the GPU draws it, and the JIT takes the note at the instruction for that. So the usual stores
  don't get any slower. Reads from the disc and copies by the hardware take notes as well.
* **Lighting:** the vertex shader also lights the vertices: up to eight lights with the GameCube's
  spot, distance and highlight attenuation, ambient and material colours, and texture coordinates
  made from positions or normals. The CPU only does that for what's left: draws that need both of
  the GameCube's light colours, embossing, and coordinates made from colours.
* **Merged draws:** draws that follow each other with the same state go to the GPU as one. Matrices,
  colours and textures are only worked out again when the game has really changed them, and only what
  differs is sent to the GPU.
* **Only what's new:** from one model to the next, a game often only loads another matrix. Dolphin notes
  which rows of the matrices and which registers get other values, works out again only what depends on
  these, and compares only that with what the GPU already has.
* **Pictures in parts:** the 3DS GPU could wait until a whole picture is prepared, but then the video core
  would have to wait for the GPU before it can prepare the next one. So as soon as the GPU has nothing to do
  and there's enough for it, it gets what has been prepared so far. When the last draw of a picture is ready,
  most of the picture has already been drawn. A part is a sixteenth of the last picture or more, because
  each one costs a little time.
* **Self test:** before the first game, the GPU draws a few test shapes and the result is read back.
  There are three tests, one for each vertex shader. The first is for positions, colours and textures: if
  those come out wrong, `careful` is used instead. The second is for lights, the third for models
  that bend: if one of these fails, the CPU does what it was for. `dolphin.log` says so. If the console
  hangs in a test, the next start skips it and draws without what it was for, until you choose `on`
  again.
* **Numbers that the GPU can't handle:** games sometimes have matrices or vertices with something in
  them that isn't a number. The GameCube doesn't mind, but the 3DS GPU can hang. So they are left out,
  as well as numbers that are so large that a calculation in the vertex shader could overflow.
* **If the GPU gets stuck anyway**, Dolphin3DS notices after a second. It writes to `dolphin.log` what
  the GPU was drawing, resets it (that takes Luma3DS) and goes on with the next picture. If that happens
  three times within 15 seconds, the software renderer takes over.
* **The HOME Menu** needs the GPU for itself, and can open at any time. It waits until the GPU has finished
  what it was given. The rest of that picture is left out, and the next one sends the GPU everything again,
  including the vertex shaders.
* **Tests on a PC:** 2,200 random scenes give the same picture with and without merging, and 1,750
  random draws match Dolphin's software renderer, apart from single pixels at edges and five draws
  with textures that repeat very often across a triangle. This ran on a small model of the GPU, not
  on a 3DS.
* **EFB:** drawn at half resolution (320×264) into a texture in VRAM with a 24-bit depth buffer, or
  with all 640 columns if the top screen shows 800 of them. VRAM has no room for more lines, too.
  Depth test, blending, logic ops, alpha test and scissor map to the GPU's own.
* **Depth from textures:** a texture can replace a draw's depth or add to it. Many games clear the
  depth buffer that way, with a quad and a texture that is the same everywhere, so the renderer moves
  the whole draw to that depth. If the texture varies, which the 3DS GPU can't do, the draw leaves the
  depth buffer alone. 60,000 random draws were compared with Dolphin's own code on a PC.
* **TEV:** the GameCube's colour combiners (up to 16 stages, four registers) are mapped onto the
  GPU's six combiner stages and its combiner buffer. Whatever only depends on constants is worked
  out on the CPU, with the GameCube's rules for numbers below 0 and above 255, and results that
  nothing reads are left out. Compare modes amplify a difference until it's all or nothing. Of the
  117 materials in the logs of two games, 113 come out as with Dolphin's own code on a PC, except
  for rounding. Not mapped yet: indirect textures, fog, more than three textures in one draw, and
  swizzles that mix channels. Those draw with approximate colours, and `dolphin.log` says so. If a
  material needs more than the six stages, the last ones are left out.
* **Lit colours:** the GameCube has two per vertex, the 3DS one. A draw that needs both gets their
  sum or product, whichever is closer to what the game does with them.
* **Fixed alpha:** games can have a constant written to the EFB's alpha instead of the pixels' own,
  and use it later to darken or blend just those pixels, for shadows for example. The last combiner
  stage or the GPU's blending constant does that. A draw that needs its own alpha for blending as
  well can come out slightly different.
* **Pixel tests:** 160,000 random draws were compared with Dolphin's own pixel code on a PC. What
  differs is what the 3DS GPU can't do: two alpha tests at once, computed numbers beyond 0-255
  between the combiner stages, and some logic operations.
* **Textures:** decoded with Dolphin's texture decoder, resized to a power of two (largest 512),
  and stored as LA8, RGB565, RGBA5551, RGBA4, RGB8 or RGBA8 depending on the format and alpha. That
  happens a few rows at a time, so it doesn't need memory for the whole texture. A 9.5 MB cache keeps
  them; each one is hashed at most once per frame.
* **Two cores for a texture:** in the `.firm`, core 3 helps the video thread with every texture that has
  at least 48 tiles of 8x8 to convert (`Common/CTR/Assistant.cpp`). Both take one row of tiles after the
  other, so if core 3 is busy, there's just less left for it. `dolphin.log` says how many tiles it has
  done ("by the other core").
* **Textures that change:** games change small parts of large textures. New Super Mario Bros. Wii has all
  tiles of a level in one with 1024x1024 pixels, and copies the moving ones (coins, question blocks) into it
  in each frame. The renderer knows which part has changed, and only converts that again.
* **EFB copies** (the game copies the screen or its depth to use as a texture) stay on the GPU: the
  copied area is drawn into a texture of its own in VRAM, with the colours changed to the copy's
  format by the combiners. RAM only gets a small stamp at three places in the copy, which shows
  later whether the game has written something else there. If the game uses a copy in another way
  than as the texture it was made for (another format, or as a part of a larger one), or its
  settings turn "EFB copies to texture" off, later copies to that address go the old way: the GPU
  finishes, the area is read back from VRAM, and Dolphin's encoder writes the texture to RAM.
  Skipped frames don't repeat the copies of the last drawn one. Several copies can be next to each other
  in the same large texture.
* **EFB peeks** (`AccessEFB`) read the software EFB, which the GPU doesn't draw to, so effects that
  read pixels back with the CPU can be wrong.
* **XFB copies:** the EFB goes straight to the top screen, scaled to the size of the picture there.
* **Memory:** the linear heap (GPU-visible memory) is 15.75 MB: two command lists of 512 KB, 2 MB for
  vertices and indices, and the texture cache. If a picture has more vertices, the renderer waits for the
  GPU once and then makes more room for them. That size puts the emulated RAM at an address that the JIT can
  work with best. Before the GPU starts with a part of a picture, only what's new is written from the CPU's
  cache to the memory. (citro3d does that with the whole heap, which takes up to 9 ms.)

## Ideas for making it faster

* Faster texture loading: convert each GameCube format straight to the closest 3DS one.
* More JIT: copies of short pieces of code where a game's paths join again, so that the busy blocks
  can go on past those, and native code for the remaining cache and system instructions.
