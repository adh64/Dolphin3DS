#!/usr/bin/env python3
# Copyright 2026 Dolphin Emulator Project
# SPDX-License-Identifier: GPL-2.0-or-later

"""Makes Source/Core/Dolphin3DS/resources/ui-fonts.bin: the letters that Dolphin3DS draws its
screens with, as small pictures.

Only needed to change the fonts, not to build Dolphin3DS. It takes freetype-py
(pip install freetype-py) and a folder with the .ttf files of JetBrains Mono
(https://github.com/JetBrains/JetBrainsMono, OFL 1.1):

  make-fonts.py FOLDER
"""

import argparse
import pathlib
import struct

import freetype

ROOT = pathlib.Path(__file__).resolve().parents[3]
OUTPUT = ROOT / "Source/Core/Dolphin3DS/resources/ui-fonts.bin"

ASCII = "".join(map(chr, range(0x20, 0x7F)))
LATIN = "".join(map(chr, [*range(0xA0, 0xAD), *range(0xAE, 0x100)]))
OTHERS = "ĞğİıŁłŌōŒœŚśŞşŠšŪūŸŻżŽžǐ–—‘’“”„•…‹›€™×−→☆★"
TEXT = ASCII + LATIN + OTHERS

# In the order of UI::Font (Source/Core/Dolphin3DS/UI/Canvas.h): file, size in pixels, height of a
# line, characters. Each letter is 0.6 times as wide as the size, so these have whole pixels.
FONTS = [
    ("JetBrainsMono-Medium.ttf", 10, 14, TEXT),
    ("JetBrainsMono-Medium.ttf", 20, 26, TEXT),
    ("JetBrainsMono-Medium.ttf", 50, 60, "0123456789%–"),
]


def pack(width, height, get_alpha):
    """4 bits per pixel, one column after the other, each from the bottom up (as on the 3DS's
    screens) and filled up to whole bytes."""
    data = bytearray()
    for x in range(width):
        column = [round(get_alpha(x, y) / 17) for y in reversed(range(height))]
        column += [0] * (len(column) % 2)
        data += bytes(low | high << 4 for low, high in zip(column[::2], column[1::2]))
    return bytes(data)


class Output:
    def __init__(self):
        self.fonts = []
        self.glyphs = []
        self.pictures = bytearray()

    def add_font(self, line_height, ascent, cap_height, glyphs):
        """glyphs: (code, left, top, advance in pixels, width, height, get_alpha)"""
        glyphs = sorted(glyphs, key=lambda glyph: glyph[0])
        self.fonts.append(struct.pack("<HHHHHH", line_height, ascent, cap_height, len(self.glyphs),
                                      len(glyphs), 0))
        for code, left, top, advance, width, height, get_alpha in glyphs:
            self.glyphs.append(
                struct.pack("<IHHbbBB", len(self.pictures), code, round(advance * 64), left, top,
                            width, height))
            self.pictures += pack(width, height, get_alpha)

    def write(self, path):
        header = struct.pack("<4sHH", b"UIF1", len(self.fonts), len(self.glyphs))
        path.write_bytes(header + b"".join(self.fonts) + b"".join(self.glyphs) + self.pictures)
        print(f"{path}: {len(self.fonts)} fonts, {len(self.glyphs)} pictures, "
              f"{path.stat().st_size} bytes")


def render(face, code):
    # Lets letters end on whole rows of pixels, but doesn't change their width.
    face.load_char(chr(code), freetype.FT_LOAD_RENDER | freetype.FT_LOAD_TARGET_LIGHT |
                   freetype.FT_LOAD_FORCE_AUTOHINT)
    glyph = face.glyph
    bitmap = glyph.bitmap
    pixels, pitch = bytes(bitmap.buffer), bitmap.pitch
    return (glyph.bitmap_left, glyph.bitmap_top, glyph.linearHoriAdvance / 65536, bitmap.width,
            bitmap.rows, lambda x, y: pixels[y * pitch + x])


def add_text(output, path, size, line_height, characters):
    face = freetype.Face(str(path))
    face.set_pixel_sizes(0, size)
    glyphs = []
    for character in characters:
        if face.get_char_index(character) == 0:
            print(f"{path.name} has no {character!r}")
            continue
        glyphs.append((ord(character), *render(face, ord(character))))
    cap_height = render(face, ord("0"))[1]
    # A little more room above the letters than below them, where only a few reach.
    ascent = (line_height + cap_height) // 2
    output.add_font(line_height, ascent, cap_height, glyphs)


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("folder", type=pathlib.Path)
    arguments = parser.parse_args()

    output = Output()
    for name, size, line_height, characters in FONTS:
        add_text(output, arguments.folder / name, size, line_height, characters)
    output.write(OUTPUT)


if __name__ == "__main__":
    main()
