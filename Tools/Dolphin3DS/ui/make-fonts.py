#!/usr/bin/env python3
# Copyright 2026 Dolphin Emulator Project
# SPDX-License-Identifier: GPL-2.0-or-later

"""Makes Source/Core/Dolphin3DS/resources/ui-fonts.bin: the letters, icons and logos that
Dolphin3DS draws its screens with, as small pictures.

Only needed to change the fonts, not to build Dolphin3DS. It takes freetype-py and Pillow
(pip install freetype-py pillow), and:
  --inter   a folder with Inter's .otf files (https://github.com/rsms/inter, OFL 1.1)
  --lucide  the folder with lucide.ttf and codepoints.json (font/ in the npm package
            lucide-static, ISC License)
  --logo    Data/dolphin-emu.svg as a PNG picture with a transparent background
"""

import argparse
import json
import pathlib
import struct

import freetype
from PIL import Image

ROOT = pathlib.Path(__file__).resolve().parents[3]
OUTPUT = ROOT / "Source/Core/Dolphin3DS/resources/ui-fonts.bin"

ASCII = "".join(map(chr, range(0x20, 0x7F)))
LATIN = "".join(map(chr, [*range(0xA0, 0xAD), *range(0xAE, 0x100)]))
OTHERS = "ĞğİıŁłŌōŒœŚśŞşŠšŪūŸŻżŽžǐ–—‘’“”„•…‹›€™×−→☆★"
TEXT = ASCII + LATIN + OTHERS

# In the order of UI::Font (Source/Core/Dolphin3DS/UI/Canvas.h): file, size in pixels, characters.
FONTS = [
    ("Inter-Medium.otf", 11, TEXT),
    ("Inter-Medium.otf", 13, TEXT),
    ("Inter-SemiBold.otf", 14, TEXT),
    ("InterDisplay-SemiBold.otf", 20, TEXT),
    ("InterDisplay-SemiBold.otf", 56, "0123456789%–"),
]

# In the order of UI::Icon, with the names from https://lucide.dev/icons.
ICONS = [
    "settings",
    "zap",
    "gamepad-2",
    "disc-3",
    "cpu",
    "monitor",
    "columns-2",
    "gauge",
    "info",
    "triangle-alert",
    "check",
    "chevron-left",
    "chevron-right",
    "clock",
    "folder-open",
    "rotate-ccw",
    "loader-circle",
    "save",
]
ICON_SIZES = [16, 24]
LOGO_WIDTHS = [30, 140]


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


def add_text(output, path, size, characters):
    face = freetype.Face(str(path))
    face.set_pixel_sizes(0, size)
    glyphs = []
    for character in characters:
        if face.get_char_index(character) == 0:
            print(f"{path.name} has no {character!r}")
            continue
        glyphs.append((ord(character), *render(face, ord(character))))
    ascent = round(face.size.ascender / 64)
    descent = -round(face.size.descender / 64)
    cap_height = render(face, ord("0"))[1]
    output.add_font(ascent + descent, ascent, cap_height, glyphs)


def add_icons(output, path, size):
    face = freetype.Face(str(path / "lucide.ttf"))
    face.set_pixel_sizes(0, size)
    codes = json.loads((path / "codepoints.json").read_text())
    glyphs = []
    for number, name in enumerate(ICONS):
        face.load_char(chr(codes[name]), freetype.FT_LOAD_RENDER | freetype.FT_LOAD_NO_HINTING)
        bitmap = face.glyph.bitmap
        pixels, pitch = bytes(bitmap.buffer), bitmap.pitch
        glyphs.append((number, face.glyph.bitmap_left, face.glyph.bitmap_top, size, bitmap.width,
                       bitmap.rows, lambda x, y, p=pixels, w=pitch: p[y * w + x]))
    output.add_font(size, size, size, glyphs)


def add_logos(output, path):
    logo = Image.open(path).convert("RGBA").getchannel("A")
    logo = logo.crop(logo.getbbox())
    glyphs = []
    for number, width in enumerate(LOGO_WIDTHS):
        height = round(logo.height * width / logo.width)
        picture = logo.resize((width, height), Image.LANCZOS).load()
        glyphs.append((number, 0, height, width, width, height,
                       lambda x, y, p=picture: p[x, y]))
    output.add_font(LOGO_WIDTHS[-1], LOGO_WIDTHS[-1], LOGO_WIDTHS[-1], glyphs)


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--inter", type=pathlib.Path, required=True)
    parser.add_argument("--lucide", type=pathlib.Path, required=True)
    parser.add_argument("--logo", type=pathlib.Path, required=True)
    arguments = parser.parse_args()

    output = Output()
    for name, size, characters in FONTS:
        add_text(output, arguments.inter / name, size, characters)
    for size in ICON_SIZES:
        add_icons(output, arguments.lucide, size)
    add_logos(output, arguments.logo)
    output.write(OUTPUT)


if __name__ == "__main__":
    main()
