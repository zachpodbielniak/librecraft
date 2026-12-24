#!/usr/bin/env python3
# craft-rack-textures.py - the fronts of servers, racks and coolers
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Draws, with no generation service and always the same bytes:
#   data/textures/racks.png                    what slots into a rack, 256
#       pixels wide and 16 high for each height unit, one under the other
#       in the order of data/compute.yaml's gear list; beside each, on the
#       right half, only its lights (drawn glowing); at the bottom four
#       materials for the racks themselves
#   assets/src/blocks/racks/tile_{0..25}.png   block tiles
#   assets/src/items/frame_{429..453}.png      item icons
# Run tools/craft-pack-atlas.sh afterwards.
#
# Python 3 standard library and Pillow only.

import argparse
import os
import random

from PIL import Image, ImageDraw

LICENSE: str = """craft-rack-textures.py is part of librecraft.
Copyright (C) 2026 Zach Podbielniak
License: GNU AGPL version 3 or later <https://www.gnu.org/licenses/agpl.html>.
This is free software: you are free to change and redistribute it.
There is NO WARRANTY, to the extent permitted by law."""

W: int = 256        # a front's width
U: int = 16         # a height unit
FIRST_ICON: int = 429
Rgb = tuple[int, int, int]

# (kind, level, units) in the order of data/compute.yaml
GEAR: list[tuple[str, int, int]] = [
    ("cpu", 1, 2), ("cpu", 2, 1), ("cpu", 3, 1), ("cpu", 4, 2), ("cpu", 5, 2),
    ("gpu", 1, 4), ("gpu", 2, 4), ("gpu", 3, 4), ("gpu", 4, 8), ("gpu", 5, 8),
    ("storage", 1, 2), ("storage", 2, 2), ("storage", 4, 4),
    ("power", 0, 1), ("battery", 0, 3), ("blank", 0, 1),
    ("switch", 0, 1), ("router", 0, 1), ("firewall", 0, 1),
]

# base, light edge, dark, accent, lamp
LEVELS: dict[int, tuple[Rgb, Rgb, Rgb, Rgb, Rgb]] = {
    0: ((44, 47, 52), (74, 78, 85), (22, 24, 27), (120, 126, 134), (90, 230, 120)),
    1: ((196, 184, 150), (222, 212, 182), (138, 126, 96), (110, 100, 78), (255, 176, 60)),
    2: ((40, 42, 47), (70, 74, 81), (18, 19, 22), (96, 102, 110), (80, 240, 110)),
    3: ((146, 154, 163), (196, 204, 212), (84, 91, 99), (60, 66, 74), (70, 170, 255)),
    4: ((50, 43, 47), (86, 74, 78), (24, 20, 23), (198, 116, 62), (255, 164, 40)),
    5: ((228, 229, 235), (250, 250, 253), (164, 166, 178), (214, 170, 70), (186, 110, 255)),
}


def shade(c: Rgb, f: float) -> Rgb:
    return tuple(max(0, min(255, int(v * f))) for v in c)  # type: ignore[return-value]


class Front(object):
    """One front: its picture and, apart, its lights."""

    def __init__(self, kind: str, level: int, units: int) -> None:
        self.h: int = units * U
        self.kind: str = kind
        self.level: int = level
        self.base, self.light, self.dark, self.accent, self.lamp = LEVELS[level]
        self.rng: random.Random = random.Random(f"{kind}{level}")
        self.img: Image.Image = Image.new("RGBA", (W, self.h), self.base + (255,))
        self.glow: Image.Image = Image.new("RGBA", (W, self.h), (0, 0, 0, 0))
        self.d: ImageDraw.ImageDraw = ImageDraw.Draw(self.img)
        self.g: ImageDraw.ImageDraw = ImageDraw.Draw(self.glow)
        self.plate()
        getattr(self, kind)()
        self.ears()
        if level == 1:
            self.scratches()

    def box(self, x0: int, y0: int, x1: int, y1: int, fill: Rgb, up: bool = True) -> None:
        """a raised (or sunken) panel, corners included"""
        a, b = (shade(fill, 1.3), shade(fill, 0.6)) if up else (shade(fill, 0.55), shade(fill, 1.35))
        self.d.rectangle((x0, y0, x1, y1), fill=fill)
        self.d.line((x0, y0, x1, y0), fill=a)
        self.d.line((x0, y0, x0, y1), fill=a)
        self.d.line((x0, y1, x1, y1), fill=b)
        self.d.line((x1, y0, x1, y1), fill=b)

    def led(self, x: int, y: int, w: int = 2, h: int = 2, color: Rgb | None = None) -> None:
        c: Rgb = color or self.lamp
        self.d.rectangle((x, y, x + w - 1, y + h - 1), fill=c)
        self.g.rectangle((x, y, x + w - 1, y + h - 1), fill=c + (255,))

    def plate(self) -> None:
        self.d.rectangle((0, 0, W - 1, self.h - 1), fill=self.base)
        self.d.line((0, 0, W, 0), fill=self.light)
        self.d.line((0, 1, W, 1), fill=shade(self.base, 1.12))
        self.d.line((0, self.h - 1, W, self.h - 1), fill=self.dark)
        self.d.line((0, self.h - 2, W, self.h - 2), fill=shade(self.base, 0.8))

    def ears(self) -> None:
        for x in (0, W - 14):
            self.box(x, 0, x + 13, self.h - 1, shade(self.base, 0.86))
            for y in range(4, self.h, 16):
                self.d.ellipse((x + 4, y + 1, x + 9, y + 6), fill=shade(self.dark, 0.8), outline=self.light)
                self.d.line((x + 5, y + 4, x + 8, y + 3), fill=self.light)
        if self.h >= 32:
            for x in (5, W - 9):
                self.d.rectangle((x, 12, x + 3, self.h - 13), fill=self.accent)
                self.d.line((x, 12, x, self.h - 13), fill=shade(self.accent, 1.4))

    def mesh(self, x0: int, y0: int, x1: int, y1: int) -> None:
        self.box(x0, y0, x1, y1, shade(self.dark, 0.9), False)
        for y in range(y0 + 2, y1 - 1, 3):
            for x in range(x0 + 2 + (y // 3 % 2) * 2, x1 - 1, 4):
                self.d.rectangle((x, y, x + 1, y), fill=shade(self.dark, 0.35))

    def bay(self, x: int, y: int, w: int, h: int, on: bool) -> None:
        self.box(x, y, x + w - 1, y + h - 1, shade(self.accent, 0.8))
        self.d.rectangle((x + 2, y + 2, x + w - 9, y + h - 3), fill=shade(self.dark, 0.9))
        for vx in range(x + 3, x + w - 9, 3):
            self.d.line((vx, y + 3, vx, y + h - 4), fill=shade(self.dark, 0.4))
        if on:
            self.led(x + w - 6, y + h // 2 - 1, 3, 2)

    def badge(self, x: int, y: int) -> None:
        self.d.rectangle((x, y, x + 13, y + 5), fill=shade(self.accent, 0.7))
        for i in range(self.level):
            self.led(x + 1 + i * 2 + i % 1, y + 2, 1, 2)

    def cpu(self) -> None:
        rows: int = self.h // U
        for r in range(rows):
            y: int = r * U + 3
            for i in range(6):
                self.bay(18 + i * 22, y, 20, 10, self.rng.random() < 0.85)
            self.mesh(154, y, 216, y + 9)
        for i in range(3):
            self.led(221 + i * 5, 5, 3, 3, self.lamp if i != 2 else (255, 90, 80) if self.level == 1 else self.lamp)
        self.badge(221, self.h - 9)
        if self.level == 5:
            self.led(18, 1, 200, 1)
        if self.level == 4:
            self.d.line((18, self.h - 2, 236, self.h - 2), fill=self.accent)

    def fan(self, cx: int, cy: int, r: int) -> None:
        self.d.ellipse((cx - r, cy - r, cx + r, cy + r), fill=shade(self.dark, 0.6), outline=self.accent)
        self.d.ellipse((cx - r + 2, cy - r + 2, cx + r - 2, cy + r - 2), outline=shade(self.dark, 1.5))
        for a in range(0, 360, 45):
            self.d.pieslice((cx - r + 4, cy - r + 4, cx + r - 4, cy + r - 4), a, a + 24, fill=shade(self.accent, 0.62))
        q: int = max(3, r // 4)
        self.d.ellipse((cx - q, cy - q, cx + q, cy + q), fill=self.accent, outline=self.light)

    def gpu(self) -> None:
        if self.level == 5:
            self.quantum()
            return
        rows: int = self.h // (4 * U)
        for r in range(rows):
            top: int = r * 4 * U
            for i in range(4 if self.level > 1 else 3):
                step: int = 48 if self.level > 1 else 62
                self.fan(44 + i * step, top + 34, 21)
            self.d.rectangle((18, top + 4, 237, top + 9), fill=shade(self.dark, 0.9))
            for x in range(22, 214, 8):
                if self.rng.random() < 0.7:
                    self.led(x, top + 6, 4, 2)
            for x in (20, 212):
                self.mesh(x, top + 14, x + 6 if x == 20 else x + 24, top + 56)
        if self.level == 4:
            for y in (self.h // 2 - 5, self.h // 2 + 1):
                self.d.rectangle((16, y, 239, y + 3), fill=self.accent)
                self.d.line((16, y, 239, y), fill=shade(self.accent, 1.45))
                self.d.line((16, y + 3, 239, y + 3), fill=shade(self.accent, 0.55))
            for x in (40, 128, 216):
                self.box(x - 6, self.h // 2 - 8, x + 6, self.h // 2 + 7, shade(self.accent, 0.8))
        if self.level == 3:
            self.led(18, self.h - 5, 220, 2)
        self.badge(222, self.h - 9)

    def quantum(self) -> None:
        cy: int = self.h // 2
        self.box(20, 8, 235, self.h - 9, shade(self.base, 0.92))
        self.d.rectangle((62, 14, 193, self.h - 15), fill=(26, 16, 44))
        for r, c in ((44, self.accent), (40, (70, 40, 120)), (32, self.accent), (28, (110, 60, 190)), (18, self.accent)):
            self.d.ellipse((128 - r, cy - r, 128 + r, cy + r), fill=c)
        self.g.ellipse((128 - 28, cy - 28, 128 + 28, cy + 28), fill=(120, 60, 220, 110))
        for r, c in ((14, (150, 90, 240)), (9, (205, 160, 255)), (4, (255, 250, 255))):
            self.d.ellipse((128 - r, cy - r, 128 + r, cy + r), fill=c)
            self.g.ellipse((128 - r, cy - r, 128 + r, cy + r), fill=c + (255,))
        for x in (28, 204):
            for y in range(16, self.h - 20, 10):
                self.d.rectangle((x, y, x + 24, y + 5), fill=self.accent)
                self.d.line((x, y, x + 24, y), fill=shade(self.accent, 1.35))
                self.led(x + 3, y + 2, 18, 1)
        self.badge(222, self.h - 9)

    def storage(self) -> None:
        rows: int = self.h // U
        for r in range(rows):
            for i in range(9):
                self.bay(18 + i * 23, r * U + 2, 21, 12, self.rng.random() < 0.9)
        self.badge(226, self.h - 9)

    def power(self) -> None:
        for i in range(9):
            x: int = 18 + i * 21
            self.box(x, 3, x + 17, 12, (24, 25, 28), False)
            self.d.rectangle((x + 4, 6, x + 5, 9), fill=(110, 112, 118))
            self.d.rectangle((x + 11, 6, x + 12, 9), fill=(110, 112, 118))
        self.box(210, 3, 234, 12, (190, 44, 38))
        self.led(219, 6, 6, 4, (255, 120, 90))

    def battery(self) -> None:
        self.mesh(18, 6, 120, self.h - 7)
        self.box(128, 6, 236, self.h - 7, shade(self.dark, 1.1), False)
        for i in range(8):
            self.led(134 + i * 9, 12, 7, 12, (90, 230, 120) if i < 6 else (60, 90, 66))
        for i in range(3):
            self.d.ellipse((210, 10 + i * 9, 216, 16 + i * 9), fill=(150, 154, 160))
        self.d.rectangle((134, 30, 200, 38), fill=(220, 186, 40))
        for x in range(134, 200, 12):
            self.d.polygon(((x, 38), (x + 6, 30), (x + 10, 30), (x + 4, 38)), fill=(30, 30, 30))

    def blank(self) -> None:
        for x in range(30, 226, 10):
            self.d.line((x, 5, x + 5, 5), fill=self.dark)
            self.d.line((x, 10, x + 5, 10), fill=self.dark)

    def jacks(self, count: int, x0: int, lit: Rgb) -> None:
        for i in range(count):
            x: int = x0 + i * 9
            self.d.rectangle((x, 4, x + 6, 11), fill=(14, 15, 17), outline=shade(self.accent, 0.8))
            if self.rng.random() < 0.7:
                self.led(x + 1, 2, 2, 1, lit)

    def switch(self) -> None:
        self.jacks(20, 20, (80, 240, 110))
        self.led(214, 6, 20, 3, (80, 240, 110))

    def router(self) -> None:
        self.box(18, 3, 110, 12, (30, 62, 104))
        self.d.line((26, 7, 100, 7), fill=(120, 200, 255))
        self.led(60, 6, 8, 3, (120, 200, 255))
        self.jacks(12, 122, (120, 200, 255))

    def firewall(self) -> None:
        self.box(18, 3, 160, 12, (120, 34, 28))
        for x in range(22, 156, 12):
            self.d.line((x, 4, x, 7), fill=(70, 18, 16))
            self.d.line((x + 6, 8, x + 6, 11), fill=(70, 18, 16))
        self.d.line((19, 7, 159, 7), fill=(70, 18, 16))
        self.led(172, 5, 6, 5, (255, 90, 60))
        self.jacks(5, 188, (255, 176, 60))

    def scratches(self) -> None:
        for _ in range(9):
            x: int = self.rng.randrange(16, W - 40)
            y: int = self.rng.randrange(2, self.h - 3)
            self.d.line((x, y, x + self.rng.randrange(6, 26), y + self.rng.choice((-1, 0, 1))), fill=(120, 96, 66))
        self.d.rectangle((196, 3, 209, 8), fill=(232, 226, 90))


def noise(img: Image.Image, seed: str, amount: int) -> None:
    rng: random.Random = random.Random(seed)
    px = img.load()
    for y in range(img.height):
        for x in range(img.width):
            r, g, b, a = px[x, y]
            n: int = rng.randrange(-amount, amount + 1)
            px[x, y] = (max(0, min(255, r + n)), max(0, min(255, g + n)), max(0, min(255, b + n)), a)


def materials() -> Image.Image:
    """four 128 x 128 surfaces: frame, side panel, door mesh, pipes"""
    out: Image.Image = Image.new("RGBA", (512, 128), (0, 0, 0, 0))
    frame: Image.Image = Image.new("RGBA", (128, 128), (52, 55, 61, 255))
    d: ImageDraw.ImageDraw = ImageDraw.Draw(frame)
    for y in range(0, 128, 16):
        d.rectangle((58, y + 5, 69, y + 10), fill=(14, 15, 17, 255))
        d.line((58, y + 11, 69, y + 11), fill=(96, 100, 108, 255))
    noise(frame, "frame", 3)
    out.paste(frame, (0, 0))
    side: Image.Image = Image.new("RGBA", (128, 128), (34, 36, 41, 255))
    d = ImageDraw.Draw(side)
    d.rectangle((6, 6, 121, 121), outline=(62, 66, 73, 255))
    d.rectangle((7, 7, 122, 122), outline=(18, 19, 22, 255))
    for y in range(24, 104, 8):
        d.rectangle((24, y, 103, y + 2), fill=(16, 17, 20, 255))
        d.line((24, y + 3, 103, y + 3), fill=(66, 70, 78, 255))
    noise(side, "side", 2)
    out.paste(side, (128, 0))
    door: Image.Image = Image.new("RGBA", (128, 128), (0, 0, 0, 0))
    d = ImageDraw.Draw(door)
    for y in range(0, 128, 4):
        for x in range(0, 128, 4):
            d.point(((x + (y // 4 % 2) * 2) % 128, y), fill=(40, 42, 47, 255))
    d.rectangle((0, 0, 127, 127), outline=(52, 55, 61, 255), width=7)
    out.paste(door, (256, 0))
    pipe: Image.Image = Image.new("RGBA", (128, 128), (190, 108, 58, 255))
    d = ImageDraw.Draw(pipe)
    for x in range(0, 128, 16):
        d.rectangle((x, 0, x + 3, 127), fill=(236, 164, 104, 255))
        d.rectangle((x + 11, 0, x + 15, 127), fill=(120, 62, 32, 255))
    out.paste(pipe, (384, 0))
    return out


class Tiles(object):
    """the 32 x 32 tiles of the blocks"""

    def __init__(self) -> None:
        self.out: list[Image.Image] = []

    def new(self, base: Rgb) -> tuple[Image.Image, ImageDraw.ImageDraw]:
        img: Image.Image = Image.new("RGBA", (32, 32), base + (255,))
        d: ImageDraw.ImageDraw = ImageDraw.Draw(img)
        d.line((0, 0, 31, 0), fill=shade(base, 1.35))
        d.line((0, 0, 0, 31), fill=shade(base, 1.25))
        d.line((0, 31, 31, 31), fill=shade(base, 0.6))
        d.line((31, 0, 31, 31), fill=shade(base, 0.65))
        self.out.append(img)
        return img, d

    def grille(self, d: ImageDraw.ImageDraw, x0: int, y0: int, x1: int, y1: int, bar: Rgb) -> None:
        d.rectangle((x0, y0, x1, y1), fill=(16, 18, 21))
        for y in range(y0 + 1, y1, 3):
            d.line((x0 + 1, y, x1 - 1, y), fill=bar)

    def draw(self) -> list[Image.Image]:
        dark: Rgb = (44, 47, 53)
        pale: Rgb = (206, 212, 218)
        steel: Rgb = (132, 142, 152)
        # 0 a rack's side
        _, d = self.new(dark)
        for y in range(6, 27, 4):
            d.line((6, y, 25, y), fill=(20, 21, 24))
            d.line((6, y + 1, 25, y + 1), fill=(70, 74, 82))
        # 1 its front, with servers behind the door
        _, d = self.new((30, 32, 36))
        for y in range(3, 28, 4):
            d.rectangle((4, y, 27, y + 2), fill=(52, 56, 62))
            for x in (6, 9, 23):
                d.point((x, y + 1), fill=(80, 240, 110) if (x + y) % 5 else (255, 176, 60))
        d.rectangle((28, 13, 29, 18), fill=(150, 154, 160))
        # 2 an open frame
        _, d = self.new((70, 75, 83))
        d.rectangle((5, 3, 26, 28), fill=(20, 21, 24))
        for y in range(4, 28, 4):
            d.point((3, y), fill=(14, 15, 17))
            d.point((28, y), fill=(14, 15, 17))
        # 3 its roof: a vent
        _, d = self.new(dark)
        self.grille(d, 6, 6, 25, 25, (74, 79, 87))
        # 4 a liquid rack's side: copper pipes
        _, d = self.new(dark)
        for x in (8, 20):
            d.rectangle((x, 0, x + 3, 31), fill=(190, 108, 58))
            d.line((x, 0, x, 31), fill=(236, 164, 104))
            d.line((x + 3, 0, x + 3, 31), fill=(120, 62, 32))
        # 5, 6 a room cooler's front
        _, d = self.new(pale)
        self.grille(d, 4, 3, 27, 26, (150, 158, 166))
        _, d = self.new(pale)
        self.grille(d, 4, 14, 27, 27, (150, 158, 166))
        d.rectangle((6, 4, 25, 10), fill=(20, 34, 44))
        d.rectangle((8, 6, 13, 8), fill=(90, 210, 255))
        d.rectangle((20, 6, 22, 8), fill=(80, 240, 110))
        # 7 its side
        _, d = self.new(shade(pale, 0.86))
        d.rectangle((5, 5, 26, 26), outline=shade(pale, 0.7))
        # 8 a chiller's front
        _, d = self.new((74, 112, 140))
        d.rectangle((4, 5, 27, 12), fill=(28, 44, 56))
        d.line((6, 8, 25, 8), fill=(120, 220, 255))
        for x in (6, 14, 22):
            d.ellipse((x, 17, x + 5, 22), fill=(210, 216, 222), outline=(40, 60, 76))
            d.point((x + 3, 19), fill=(200, 50, 40))
        d.rectangle((4, 26, 27, 28), fill=(190, 108, 58))
        # 9 a cooling tower's side
        _, d = self.new((186, 188, 184))
        for x in range(2, 31, 4):
            d.line((x, 1, x, 30), fill=(150, 152, 148))
            d.line((x + 1, 1, x + 1, 30), fill=(216, 218, 214))
        # 10 its fan
        _, d = self.new((150, 152, 148))
        d.ellipse((2, 2, 29, 29), fill=(24, 26, 29))
        for a in range(0, 360, 60):
            d.pieslice((4, 4, 27, 27), a, a + 28, fill=(96, 102, 108))
        d.ellipse((13, 13, 18, 18), fill=(190, 194, 198))
        # 11 radiator fins
        _, d = self.new((226, 228, 232))
        for x in range(1, 31, 3):
            d.line((x, 2, x, 29), fill=(120, 126, 134))
        d.rectangle((0, 14, 31, 17), fill=(190, 108, 58))
        # 12, 13 the site controller
        _, d = self.new((38, 42, 50))
        self.grille(d, 5, 16, 26, 27, (66, 71, 80))
        for i in range(6):
            d.rectangle((5 + i * 4, 5, 7 + i * 4, 7), fill=((80, 240, 110), (70, 170, 255), (255, 176, 60))[i % 3])
            d.rectangle((5 + i * 4, 10, 7 + i * 4, 12), fill=(70, 75, 84))
        _, d = self.new((38, 42, 50))
        d.rectangle((3, 4, 28, 22), fill=(8, 20, 28))
        d.rectangle((3, 4, 28, 22), outline=(90, 96, 106))
        for x, h in ((6, 6), (10, 10), (14, 8), (18, 13), (22, 5)):
            d.rectangle((x, 20 - h, x + 2, 20), fill=(70, 200, 255))
        d.line((5, 7, 26, 7), fill=(80, 240, 110))
        d.rectangle((5, 25, 26, 28), fill=(70, 75, 84))
        # 14 a workstation's case
        _, d = self.new((36, 38, 43))
        d.rectangle((10, 3, 21, 28), fill=(24, 25, 29))
        d.ellipse((11, 6, 20, 15), fill=(16, 17, 20), outline=(80, 240, 200))
        d.ellipse((11, 17, 20, 26), fill=(16, 17, 20), outline=(80, 240, 200))
        # 15 its screen
        _, d = self.new((22, 23, 26))
        d.rectangle((2, 2, 29, 27), fill=(10, 26, 38))
        for y, w in ((5, 14), (8, 20), (11, 9), (14, 17), (17, 12), (20, 6)):
            d.line((5, y, 5 + w, y), fill=(110, 230, 190) if y != 11 else (255, 190, 90))
        # 16, 17 a chip etcher
        _, d = self.new((214, 218, 224))
        d.rectangle((4, 4, 27, 20), fill=(120, 126, 136))
        d.rectangle((6, 6, 25, 18), fill=(66, 34, 92))
        d.ellipse((10, 7, 21, 17), fill=(196, 160, 90), outline=(240, 214, 150))
        for x in range(12, 21, 3):
            d.line((x, 8, x, 16), fill=(140, 104, 50))
        d.rectangle((4, 24, 27, 27), fill=(150, 156, 166))
        _, d = self.new((214, 218, 224))
        d.rectangle((5, 4, 26, 13), fill=(16, 24, 34))
        d.line((7, 7, 22, 7), fill=(255, 210, 90))
        d.line((7, 10, 17, 10), fill=(120, 220, 255))
        d.rectangle((9, 18, 22, 31), fill=(150, 156, 166))
        d.rectangle((13, 18, 18, 31), fill=(150, 80, 230))
        # 18 a desk's top
        _, d = self.new((92, 98, 108))
        d.rectangle((3, 3, 28, 28), fill=(104, 111, 122))
        # the network (0.84): 19 a switch's front, 20 a plain case, 21 a router,
        # 22, 23 a gateway, 24 a wireless point, 25 fibre
        _, d = self.new((58, 64, 72))
        for x in range(4, 28, 5):
            d.rectangle((x, 24, x + 3, 28), fill=(12, 13, 15))
            d.point((x, 22), fill=(80, 240, 110))
        self.new((58, 64, 72))
        _, d = self.new((47, 74, 108))
        d.rectangle((4, 21, 27, 23), fill=(120, 200, 255))
        for x in range(5, 27, 6):
            d.rectangle((x, 26, x + 3, 29), fill=(12, 13, 15))
        _, d = self.new((60, 72, 50))
        d.rectangle((6, 6, 25, 16), fill=(10, 24, 16))
        d.line((8, 13, 13, 9, 17, 12, 23, 8), fill=(120, 255, 140))
        for x in range(7, 25, 5):
            d.rectangle((x, 20, x + 3, 23), fill=(12, 13, 15))
            d.point((x, 26), fill=(255, 176, 60))
        self.new((60, 72, 50))
        _, d = self.new((230, 232, 236))
        d.ellipse((9, 9, 22, 22), outline=(150, 156, 164))
        d.ellipse((14, 14, 17, 17), fill=(80, 200, 255))
        _, d = self.new((224, 160, 48))
        for y in range(0, 32, 8):
            d.line((0, y, 31, y), fill=(255, 214, 120))
            d.line((0, y + 4, 31, y + 4), fill=(160, 104, 24))
        return self.out


def icon_of(front: Front, units: int) -> Image.Image:
    """a server seen a little from above: its lid, then its front"""
    out: Image.Image = Image.new("RGBA", (32, 32), (0, 0, 0, 0))
    h: int = {1: 6, 2: 9, 3: 12, 4: 15, 8: 20}[units]
    small: Image.Image = front.img.resize((30, h), Image.Resampling.BOX)
    lamps: Image.Image = front.glow.resize((30, h), Image.Resampling.BOX)
    d: ImageDraw.ImageDraw = ImageDraw.Draw(out)
    top: int = (32 - h - 7) // 2
    lid: Rgb = shade(front.base, 1.12)
    d.polygon(((5, top), (26, top), (30, top + 7), (1, top + 7)), fill=lid + (255,), outline=(20, 20, 24, 255))
    out.paste(small, (1, top + 7))
    out.alpha_composite(lamps, (1, top + 7))
    d.rectangle((0, top + 6, 31, top + 7 + h), outline=(20, 20, 24, 255))
    return out


def chip(body: Rgb, die: Rgb, mark: Rgb) -> Image.Image:
    out: Image.Image = Image.new("RGBA", (32, 32), (0, 0, 0, 0))
    d: ImageDraw.ImageDraw = ImageDraw.Draw(out)
    for i in range(6, 27, 4):
        for box in ((i, 2, i + 1, 5), (i, 26, i + 1, 29), (2, i, 5, i + 1), (26, i, 29, i + 1)):
            d.rectangle(box, fill=(212, 190, 110, 255))
    d.rectangle((5, 5, 26, 26), fill=body + (255,), outline=shade(body, 0.45) + (255,))
    d.rectangle((10, 10, 21, 21), fill=die + (255,), outline=shade(die, 1.5) + (255,))
    d.rectangle((14, 14, 17, 17), fill=mark + (255,))
    d.point((7, 7), fill=(240, 240, 240, 255))
    return out


def raw() -> list[Image.Image]:
    """silicon, a wafer"""
    ingot: Image.Image = Image.new("RGBA", (32, 32), (0, 0, 0, 0))
    d: ImageDraw.ImageDraw = ImageDraw.Draw(ingot)
    d.polygon(((9, 5), (22, 3), (27, 13), (24, 27), (10, 29), (4, 17)), fill=(92, 98, 116, 255), outline=(40, 42, 54, 255))
    d.polygon(((9, 5), (22, 3), (17, 14)), fill=(150, 158, 180, 255))
    d.polygon(((9, 5), (17, 14), (4, 17)), fill=(120, 126, 148, 255))
    d.polygon(((17, 14), (27, 13), (24, 27)), fill=(70, 75, 92, 255))
    wafer: Image.Image = Image.new("RGBA", (32, 32), (0, 0, 0, 0))
    d = ImageDraw.Draw(wafer)
    d.ellipse((3, 3, 28, 28), fill=(134, 118, 176, 255), outline=(52, 44, 78, 255))
    for i in range(7, 27, 4):
        d.line((i, 6, i, 25), fill=(92, 80, 130, 255))
        d.line((6, i, 25, i), fill=(92, 80, 130, 255))
    d.line((8, 10, 14, 6), fill=(222, 214, 250, 255))
    return [ingot, wafer]


def main() -> None:
    parser: argparse.ArgumentParser = argparse.ArgumentParser(
        description="Draws the pictures of servers, racks and coolers.",
        epilog="examples:\n  tools/craft-rack-textures.py\n  tools/craft-rack-textures.py --root ~/source/projects/librecraft && tools/craft-pack-atlas.sh",
        formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--root", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."), help="the source tree")
    parser.add_argument("--license", action="store_true", help="print the license and leave")
    args: argparse.Namespace = parser.parse_args()
    if args.license:
        print(LICENSE)
        return
    fronts: list[Front] = [Front(k, l, u) for k, l, u in GEAR]
    total: int = sum(f.h for f in fronts)
    sheet: Image.Image = Image.new("RGBA", (W * 2, 1024), (0, 0, 0, 0))
    y: int = 0
    for f in fronts:
        sheet.paste(f.img, (0, y))
        sheet.paste(f.glow, (W, y))
        y += f.h
    assert total <= 896
    sheet.paste(materials(), (0, 896))
    sheet.save(os.path.join(args.root, "data/textures/racks.png"), optimize=False)
    tiles: str = os.path.join(args.root, "assets/src/blocks/racks")
    os.makedirs(tiles, exist_ok=True)
    for i, t in enumerate(Tiles().draw()):
        t.save(os.path.join(tiles, f"tile_{i}.png"))
    # the first sixteen, then chips, then what came later: icons are append only
    all_gear: list[Image.Image] = [icon_of(f, u) for f, (_, _, u) in zip(fronts, GEAR)]
    icons: list[Image.Image] = all_gear[:16] + raw() + [
        chip((40, 90, 58), (60, 66, 74), (80, 240, 110)), chip((52, 72, 108), (150, 158, 168), (70, 170, 255)),
        chip((70, 44, 36), (198, 116, 62), (255, 190, 60)), chip((236, 236, 242), (90, 50, 160), (230, 190, 255))] + all_gear[16:]
    for i, img in enumerate(icons):
        img.save(os.path.join(args.root, "assets/src/items", f"frame_{FIRST_ICON + i}.png"))
    print(f"{len(fronts)} fronts, {i + 1} icons")


if __name__ == "__main__":
    main()
