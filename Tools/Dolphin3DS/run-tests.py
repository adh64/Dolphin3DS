#!/usr/bin/env python3
# Copyright 2026 Dolphin Emulator Project
# SPDX-License-Identifier: GPL-2.0-or-later

"""Runs the tests of Dolphin3DS and prints which of them fail.

Build the programs first, with "make -j8" and "make guest-programs". README.md says what each test
checks.
"""

import argparse
import concurrent.futures
import dataclasses
import os
import pathlib
import re
import subprocess
import sys
import time

REPOSITORY = pathlib.Path(__file__).resolve().parents[2]
TIME_LIMIT = 900

# How the compiled programs run on the JIT. The first is what compilers and games do, and the others
# add interrupts at odd times, recompiled hot blocks, or turn the newer parts of the JIT off. With
# sessions, a program runs once more with the code that the JIT has kept in a file. With first-runs,
# it's all as on a 3DS: code only gets compiled after the interpreter has run it a few times, and
# another core does it meanwhile. With threads, that's a real thread. With one-core, it's as in the CIA.
JIT_SETTINGS = {
    "usual": {"ABI": "1"},
    "interrupts": {"IRQ": "997", "SAMPLES": "1200"},
    "hot-blocks": {"TIERS": "1", "HISTORY": "100", "IRQ": "1501"},
    "compatible": {"COMPAT": "1", "TIERS": "1"},
    "sessions": {"SESSIONS": "1", "TIERS": "1", "HISTORY": "100", "ABI": "1"},
    "first-runs": {"FIRSTRUNS": "1", "TIERS": "1", "ABI": "1", "IRQ": "2503"},
    "threads": {"FIRSTRUNS": "1", "TIERS": "1", "ABI": "1", "IRQ": "3001", "BACKGROUND": "threads"},
    "one-core": {"FIRSTRUNS": "1", "TIERS": "1", "ABI": "1", "IRQ": "1999", "BACKGROUND": "0"},
}

# What there's more of in random programs, in percent: accesses to arrays and loops with pointers,
# or short branches, or functions with a stack frame, which call others, or what operating systems
# do, such as exceptions and special registers. The fourth ones keep to the rules for function calls,
# start in the interpreter, and only sometimes take the usual path of their hot blocks.
RANDOM_PROGRAMS = [
    {"FRAMES": "80"},
    {"ARRAYS": "50"},
    {"ARRAYS": "40", "SKIPS": "20"},
    {"ABI": "1", "FIRSTRUNS": "1", "FRAMES": "50", "HISTORY": "60"},
    {"SYSTEM": "35", "SKIPS": "10"},
]

# After LEARN percent of the frames, it finds out what can be skipped.
FRAMES_SETTINGS = [
    {},
    {"FIRSTRUNS": "1", "LEARN": "22", "TIERS": "1"},
    {"IRQ": "1501"},
    {"IRQ": "7001", "LEARN": "5"},
    {"IRQ": "33000", "LEARN": "13", "COMPAT": "1"},
    # As much room for compiled code as in the .firm version.
    {"REGION": "0x1320000", "TIERS": "1"},
]

# Also for the programs whose numbers are unusual at first.
WAITS_SETTINGS = [{"ABI": "1"}, {"TIERS": "1"}, {"TIERS": "1", "FIRSTRUNS": "1"}]

# The loops that the JIT has its own code for.
LOOPS_SETTINGS = [{}, {"ABI": "1", "WHOLEMAP": "1"}]


# What may be wrong with the SD card when the app starts.
SD_CARDS = [
    "first",
    "second",
    "slow",
    "damaged",
    "write-protected",
    "full",
    "full-silently",
    "stuck",
]


@dataclasses.dataclass
class Run:
    """One run of a program. It's right if its exit code is 0, and if `check` says so."""

    command: list
    settings: dict = dataclasses.field(default_factory=dict)
    check: object = None
    # A program that has to print the same.
    same_as: list = None


def has_left(output):
    return "The 3DS restarts." in output


def has_drawn(output):
    pictures = re.search(r"^game: picture (\d+)", output, re.MULTILINE)
    return (
        pictures is not None
        and int(pictures[1]) >= 20
        and "sound channel 1" in output
        and "screens: in video and video memory" in output
    )


def has_room_for_code(card):
    log = next(card.rglob("DOLPHIN.LOG"), None)
    size = log and re.search(rb"(\d+) KiB of code space", log.read_bytes())
    # The program itself has room for 8 MiB.
    return size is not None and int(size[1]) >= 16 * 1024


def has_used_settings(card):
    # 800 columns, and the disc's own program has loaded the game.
    log = next(card.rglob("DOLPHIN.LOG"), None)
    settings = next(card.rglob("Dolphin.ini"), None)
    return (
        log is not None
        and settings is not None
        and b"Screens: top: format 00080300" in log.read_bytes()
        and b"Booting from disc" in log.read_bytes()
        and {"Resolution = 1", "StretchTopScreen = True", "TopBrightness = 5"}
        <= set(settings.read_text().splitlines())
    )


def has_used_home(card):
    log = next(card.rglob("DOLPHIN.LOG"), None)
    return log is not None and b"Boost" in log.read_bytes()


def has_used_fourth_core(card):
    # It converts parts of the game's textures, and compiles the game's code.
    log = next(card.rglob("DOLPHIN.LOG"), None)
    text = log.read_bytes() if log else b""
    return all(
        re.search(pattern, text)
        for pattern in (
            rb"tiles, [1-9]\d* by the other core",
            rb"[1-9]\d* of those blocks came from the other core",
        )
    )


def has_crashed(output):
    return re.search(r"3ds/dolphin/crash\.txt", output, re.IGNORECASE) is not None


def is_right_program(output):
    # Programs that never end are stopped, and compared up to there.
    return re.search(r"ok  | time ticks", output) is not None


def tests(programs, guests, elf, scale, seed):
    def count(number):
        return str(max(1, round(number * scale)))

    def program(name, *arguments, settings=None, check=None):
        return Run([programs / name, *arguments], settings or {}, check)

    seeds = [str(seed + i) for i in range(4)]
    compiled = sorted(
        path
        for folder in ("programs", "random", "tables", "game")
        for path in guests.glob(f"{folder}/*.elf")
    )
    systems = sorted(guests.glob("os/*.elf"))
    # (With FUSED, the simulated CPU doesn't round between the two steps of a multiply-add, so the
    # results don't depend on whether the JIT has kept a number as a single or as a double.)
    limits = {"FPTOL": "5e-7", "MAX": "10000000", "FUSED": "1"}

    for name, settings in JIT_SETTINGS.items():
        yield f"jit-programs-{name}", [
            program("jit", path, settings=limits | settings, check=is_right_program)
            for path in compiled
        ]
    for i, (name, settings) in enumerate(JIT_SETTINGS.items()):
        yield f"jit-system-{name}", [
            program(
                "jit",
                "self",
                count(6),
                str(seed + 1000 * (4 * i + k)),
                *systems[k::4],
                settings=settings,
            )
            for k in range(4)
        ]
    for i, (name, settings) in enumerate(JIT_SETTINGS.items()):
        yield f"jit-random-{name}", [
            program(
                "jit",
                "fuzz",
                str(seed + 1000 * (len(JIT_SETTINGS) * k + i)),
                count(250),
                settings=settings | more,
            )
            for k, more in enumerate(RANDOM_PROGRAMS)
        ]

    # (Unoptimized code is too slow for so many interrupts.)
    frames = sorted(guests.glob("frames/*.elf"))
    yield "jit-frames", [
        program("jit", "frames", path, settings=settings)
        for path in frames
        for settings in FRAMES_SETTINGS
        if settings.get("IRQ") != "1501" or "-O0" not in path.name
    ]

    waits = sorted(guests.glob("waits/*.elf"))
    yield "jit-waits", [
        program("jit", "waits", *waits, settings=settings) for settings in WAITS_SETTINGS
    ]
    formats = sorted(guests.glob("formats/*.elf"))
    yield "jit-formats", [
        program("jit", "formats", path, settings=settings)
        for path, settings in zip(formats, WAITS_SETTINGS)
    ]

    loops = sorted(guests.glob("loops/*.elf"))
    yield "jit-loops", [
        program("jit", "loops", str(seed + 1000 * i), count(250), path, settings=settings)
        for path in loops
        for i, settings in enumerate(LOOPS_SETTINGS)
    ]

    # The report about what has taken the time.
    report = programs.parent / "report.txt"
    yield "jit-report", [
        program(
            "jit", systems[0], settings=limits | {"TIERS": "1", "REPORT": str(report)},
            check=lambda output: "events: timing" in report.read_text(),
        )
    ]

    yield "jit-time", [program("jit", "time", count(20000), seeds[0])]
    yield "jit-order", [
        program("jit", "order", str(seed + 1000000 * i), count(20000)) for i in range(4)
    ]

    yield "vertices", [program("vertices", count(20000), seeds[0])]
    yield "vertices-changes", [program("vertices", "dirty", count(10000), seeds[0])]
    yield "vertices-copies", [program("vertices", "copies", count(20000), seeds[0])]

    yield "gpu-start", [
        program("gpu", "self"),
        program("gpu", "self", settings={"STOCK": "1"}),
        program("gpu", "watchdog"),
        program("gpu", "broken"),
    ]
    yield "gpu-interruptions", [program("gpu", "interruptions", count(50), s) for s in seeds]
    yield "gpu-state", [program("gpu", "state", count(20), s) for s in seeds]
    # With 800 columns on the screen.
    wide = {"WIDE": "1"}
    yield "gpu-wide", [
        program("gpu", "self", settings=wide),
        program("gpu", "state", count(20), seeds[0], settings=wide),
        program("gpu", "room", count(25), seeds[0], settings=wide),
        program("gpu", "scenes", count(20), seeds[0], settings=wide),
        program("gpu", "kept", count(25), seeds[0], settings=wide),
        program("gpu", "compare", count(50), seeds[0], settings=wide),
        program("gpu", "numbers", count(500), seeds[0], settings=wide),
        program("gpu", "depth", count(5000), seeds[0], settings=wide),
    ]
    yield "gpu-room", [program("gpu", "room", count(25), s) for s in seeds]
    yield "gpu-scenes", [program("gpu", "scenes", count(20), s) for s in seeds]
    yield "gpu-kept", [program("gpu", "kept", count(25), s) for s in seeds]
    yield "gpu-compare", [program("gpu", "compare", count(50), s) for s in seeds]
    yield "gpu-numbers", [program("gpu", "numbers", count(500), seeds[0])]
    yield "gpu-textures", [
        program("gpu", "textures", count(5000), seeds[0]),
        program("gpu", "changes", count(150), seeds[0]),
        program("gpu", "atlas", count(150), seeds[0]),
        # Two cores share the larger ones.
        program("gpu", "textures", count(5000), seeds[0], settings={"ASSISTANT": "1"}),
        program("gpu", "changes", count(150), seeds[0], settings={"ASSISTANT": "1"}),
    ]
    yield "gpu-depth", [program("gpu", "depth", count(5000), seeds[0])]
    yield "copies", [
        program("copies", count(5000), check=lambda text: "\n0 formats differ" in text)
    ]

    yield "commands", [program("commands", "check", count(100), s) for s in seeds]
    yield "commands-ahead", [
        program("commands", "check", count(100), s, settings={"AHEAD": "1"}) for s in seeds
    ]
    yield "commands-lists", [
        *[program("commands", "lists", count(25), s) for s in seeds],
        *[program("commands", "lists", count(25), s, settings={"AHEAD": "1"}) for s in seeds],
        program("commands", "unnoticed"),
        *[program("commands", "pages", count(300000), s) for s in seeds],
    ]
    yield "ahead", [program("ahead", s, count(60), "500") for s in seeds]
    for name, *length in (("fifo", "300"), ("timing", "300"), ("ios",)):
        yield name, [
            Run(
                [programs / name, s, count(500), *length],
                same_as=[programs / f"{name}-original", s, count(500), *length],
            )
            for s in seeds
        ]

    yield "mixer", [program("mixer", str(seed + 10 * i), count(10), "200") for i in range(4)]
    yield "output", [program("output", str(seed + 10 * i), count(10), "1000") for i in range(4)]
    yield "voices", [program("voices", count(20000), seeds[0])]
    yield "voices-arm11", [program("voices-arm11", count(20000), seeds[0])]

    yield "disc", [
        *[program("disc", "cases", str(seed + 30 * i), count(30)) for i in range(4)],
        *[program("disc", "threads", str(seed + 20 * i), count(20)) for i in range(2)],
    ]

    yield "app", [program("app", programs.parent / "sd-card")]
    yield "folders", [
        program("folders", "cases", "0", "0"),
        program("folders", "random", seeds[0], count(1000)),
        program("folders", "threads", seeds[0], count(20)),
    ]
    yield "card", [
        *[program("card", "random", str(seed + 1000 * i), count(150)) for i in range(2)],
        program("card", "time"),
    ]
    yield "nand", [
        *[program("nand", str(seed + 10000 * i), count(300)) for i in range(3)],
        program("nand", "time"),
    ]

    # These need a build for the 3DS.
    yield "buttons", [program("buttons", elf)] if elf.exists() else []
    cia = elf.parents[1] / "Dolphin3DS.cia"
    yield "start", [
        program("start", elf, cia, sd_card) for sd_card in SD_CARDS if elf.exists() and cia.exists()
    ]
    firm = elf.parents[1] / "Dolphin3DS.firm"
    firm_build = elf.parents[1] / "Source/Core/Dolphin3DS/firm"
    screen = guests / "screen/screen.elf"
    disc = guests / "screen/disc.iso"
    out = programs.parent / "firm"
    yield "firm", [
        # The list of games, and out again.
        program("boot", firm, firm_build, out / "list", "4", "3:START", check=has_left),
        # A game that draws and makes a sound, at different speeds of the cores.
        *[
            program(
                "boot", firm, firm_build, out / f"game-{i}", "5", "2.5:A", screen,
                settings={"SEED": str(seed + i)} if i else {},
                check=lambda output, card=out / f"game-{i}": has_drawn(output)
                and has_room_for_code(card),
            )
            for i in range(4)
        ],
        # The menu on HOME switches Boost on, and then closes the game.
        program(
            "boot", firm, firm_build, out / "home", "12",
            "2.5:A,4:HOME,4.4:DOWN,4.8:A,5.2:B,7:HOME,7.4:UP,7.8:A,11:START",
            screen, check=lambda output: has_left(output)
            and has_used_home(out / "home") and has_used_fourth_core(out / "home"),
        ),
        program(
            "boot", firm, firm_build, out / "settings", "9",
            "2.5:X,3:RIGHT,3.4:DOWN,3.8:RIGHT,4.2:DOWN,4.6:LEFT,5:B,5.6:A",
            disc, check=lambda output: has_drawn(output) and has_used_settings(out / "settings"),
        ),
        program(
            "boot", firm, firm_build, out / "crash", "4.5", "2.5:A", screen,
            settings={"CRASH": "3.5"},
            check=has_crashed,
        ),
        # Something that the app waits for forever while a game starts.
        program(
            "boot", firm, firm_build, out / "hang", "25", "2.5:A", screen,
            settings={"END_OF_FRAMES": "2.6"},
            check=lambda output: "Dolphin hangs" in output,
        ),
        # A core that stops with its interrupts off.
        program(
            "boot", firm, firm_build, out / "stop", "8", "2.5:A", screen,
            settings={"STOP_CORE_2": "3.5"},
            check=lambda output: "answer" in output,
        ),
    ] if firm.exists() and disc.exists() else []


def execute(command, settings):
    result = subprocess.run(
        [str(part) for part in command],
        env=os.environ | settings,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        timeout=TIME_LIMIT,
        check=False,
    )
    return result.returncode, result.stdout, result.stderr


def perform(run):
    """Returns whether the run was right, the time it took, and what to write to the report."""
    start = time.monotonic()
    line = " ".join(
        [f"{key}={value}" for key, value in run.settings.items()] + [str(x) for x in run.command]
    )
    try:
        code, output, errors = execute(run.command, run.settings)
        text = output.decode("utf-8", "replace")
        right = code == 0 and (run.check is None or run.check(text))
        if run.same_as:
            other_code, other_output, _ = execute(run.same_as, run.settings)
            right = right and other_code == 0 and output == other_output
            text = "" if right else find_difference(output, other_output)
        text += errors.decode("utf-8", "replace") + f"exit code {code}\n"
    except subprocess.TimeoutExpired:
        right, text = False, f"stopped after {TIME_LIMIT} seconds\n"
    except OSError as error:
        right, text = False, f"{error}\n"
    return right, time.monotonic() - start, f"$ {line}\n{text}\n"


def find_difference(output, other_output):
    lines, other_lines = output.splitlines(), other_output.splitlines()
    for i, (line, other_line) in enumerate(zip(lines, other_lines)):
        if line != other_line:
            return f"line {i + 1}:\n  {line[:500]}\nbut before the port:\n  {other_line[:500]}\n"
    return f"{len(lines)} lines, but {len(other_lines)} before the port\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "names", nargs="*", help="only the tests whose names start with one of these"
    )
    parser.add_argument("--list", action="store_true", help="only print the names of the tests")
    parser.add_argument(
        "--jobs", type=int, default=os.cpu_count(), help="programs at the same time"
    )
    parser.add_argument("--scale", type=float, default=1, help="how much more there is to test")
    parser.add_argument("--seed", type=int, default=1, help="for other random numbers")
    parser.add_argument("--out", type=pathlib.Path, default=REPOSITORY / "build-tests")
    parser.add_argument(
        "--elf",
        type=pathlib.Path,
        default=REPOSITORY / "build-3ds/Binaries/Dolphin3DS.elf",
        help="the 3DS build for the tests of the buttons and the start",
    )
    arguments = parser.parse_args()

    selected = [
        (name, runs)
        for name, runs in tests(
            arguments.out / "bin",
            arguments.out / "guest-programs",
            arguments.elf,
            arguments.scale,
            arguments.seed,
        )
        if not arguments.names or name.startswith(tuple(arguments.names))
    ]
    if not selected:
        sys.exit("There is no test with such a name.")
    if arguments.list:
        print("\n".join(name for name, _ in selected))
        return

    reports = arguments.out / "reports"
    reports.mkdir(parents=True, exist_ok=True)
    num_failed = num_skipped = 0
    start = time.monotonic()
    with concurrent.futures.ThreadPoolExecutor(arguments.jobs) as pool:
        futures = [(name, [pool.submit(perform, run) for run in runs]) for name, runs in selected]
        for name, runs in futures:
            if not runs:
                num_skipped += 1
                print(f"{name:26}left out: there's no program for it")
                continue
            results = [future.result() for future in runs]
            report = reports / f"{name}.txt"
            report.write_text("".join(text for _, _, text in results))
            wrong = sum(not right for right, _, _ in results)
            passed = wrong == 0
            num_failed += not passed
            seconds = sum(seconds for _, seconds, _ in results)
            what = "ok" if passed else f"FAILED ({wrong} of {len(results)} runs, see {report})"
            print(f"{name:26}{len(results):4} runs {seconds:7.1f} s  {what}", flush=True)
    print(
        f"{num_failed} of {len(selected) - num_skipped} tests failed, after "
        f"{time.monotonic() - start:.0f} s"
    )
    sys.exit(num_failed != 0 or num_skipped == len(selected))


if __name__ == "__main__":
    main()
