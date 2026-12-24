#!/usr/bin/env python3
# Copyright 2026 Dolphin Emulator Project
# SPDX-License-Identifier: GPL-2.0-or-later

"""Turns docs/images/banner.png and icon.png into the pictures for the HOME Menu.

They go to Source/Core/Dolphin3DS/resources: banner.png with 256x128 pixels, of which any can be
see-through, and icon.png with 48x48. Needs Pillow.
"""

import pathlib

from PIL import Image

REPOSITORY = pathlib.Path(__file__).resolve().parents[3]
ORIGINALS = REPOSITORY / "docs/images"
RESOURCES = REPOSITORY / "Source/Core/Dolphin3DS/resources"

BANNER_SIZE = (256, 128)
BANNER_MARGIN = 6
ICON_SIZE = (48, 48)

# The HOME Menu gets 16 shades of red, green, blue and alpha. So that a smooth change of colors stays
# smooth, neighboring pixels take turns between two shades.
SHADE = 17
ORDER = ((0, 8, 2, 10), (12, 4, 14, 6), (3, 11, 1, 9), (15, 7, 13, 5))


def make_banner(original):
    """The whole picture, as large as it fits."""
    width, height = (size - 2 * BANNER_MARGIN for size in BANNER_SIZE)
    scale = min(width / original.width, height / original.height)
    picture = original.resize((round(original.width * scale), round(original.height * scale)),
                              Image.Resampling.LANCZOS)
    banner = Image.new("RGBA", BANNER_SIZE)
    banner.paste(picture, tuple((size - used) // 2 for size, used in zip(BANNER_SIZE, picture.size)))
    color_see_through_pixels(banner)

    pixels = banner.load()
    for y in range(banner.height):
        for x in range(banner.width):
            *color, alpha = pixels[x, y]
            order = (ORDER[y % 4][x % 4] + 0.5) / 16
            pixels[x, y] = (*(int(part / SHADE + order) * SHADE for part in color),
                            round(alpha / SHADE) * SHADE)
    return banner


def color_see_through_pixels(banner):
    """The 3DS mixes neighboring pixels, also with those that can't be seen. They'd make the edges
    dark if they were black, so they get the colors of the pixels next to them."""
    pixels = banner.load()
    colored = {(x, y) for x in range(banner.width) for y in range(banner.height)
               if pixels[x, y][3] != 0}
    for _ in range(4):
        added = {}
        for x in range(banner.width):
            for y in range(banner.height):
                if (x, y) in colored:
                    continue
                neighbors = [pixels[x + i, y + j] for i in (-1, 0, 1) for j in (-1, 0, 1)
                             if (x + i, y + j) in colored]
                if neighbors:
                    added[x, y] = tuple(sum(part) // len(neighbors)
                                        for part in list(zip(*neighbors))[:3])
        for place, color in added.items():
            pixels[place] = (*color, 0)
        colored |= added.keys()


def main():
    banner = make_banner(Image.open(ORIGINALS / "banner.png").convert("RGBA"))
    banner.save(RESOURCES / "banner.png")
    icon = Image.open(ORIGINALS / "icon.png").convert("RGB")
    icon.resize(ICON_SIZE, Image.Resampling.LANCZOS).save(RESOURCES / "icon.png")


if __name__ == "__main__":
    main()
