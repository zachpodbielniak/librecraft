#!/usr/bin/env python3
# craft-tall-textures.py - the two halves of blocks two cells high
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Draws assets/src/blocks/tall/tile_{0..17}.png from the one-block tiles that
# were there before: each picture is composed 32x64 (a whole door, a whole
# vending machine) from pieces and colours of the old tile, then cut into an
# upper and a lower half.  No generation service is involved, and the same
# input gives the same bytes.  Run tools/craft-pack-atlas.sh afterwards.
#
# Python 3 standard library and Pillow only.

import argparse
import os

from PIL import Image, ImageDraw

LICENSE: str = """craft-tall-textures.py is part of librecraft.
Copyright (C) 2026 Zach Podbielniak
License: GNU AGPL version 3 or later <https://www.gnu.org/licenses/agpl.html>.
This is free software: you are free to change and redistribute it.
There is NO WARRANTY, to the extent permitted by law."""

TILE: int = 32
Rgba = tuple[int, int, int, int]


class Art(object):
    """Reads tiles of the packed order and cuts tall pictures in two."""

    def __init__(self, root: str) -> None:
        self.atlas: Image.Image = Image.open(os.path.join(root, "data/textures/blocks.png")).convert("RGBA")
        self.out: str = os.path.join(root, "assets/src/blocks/tall")
        os.makedirs(self.out, exist_ok=True)

    def tile(self, n: int) -> Image.Image:
        x: int = n % 8 * TILE
        y: int = n // 8 * TILE
        return self.atlas.crop((x, y, x + TILE, y + TILE))

    def cut(self, first: int, tall: Image.Image) -> None:
        """Saves the upper half as tile @first and the lower as the next."""
        tall.crop((0, 0, TILE, TILE)).save(os.path.join(self.out, f"tile_{first}.png"))
        tall.crop((0, TILE, TILE, TILE * 2)).save(os.path.join(self.out, f"tile_{first + 1}.png"))


def shade(c: Rgba, by: float) -> Rgba:
    return (min(255, int(c[0] * by)), min(255, int(c[1] * by)), min(255, int(c[2] * by)), c[3])


def tall_of(tile: Image.Image) -> Image.Image:
    """A 32x64 picture with @tile twice, one over the other."""
    out: Image.Image = Image.new("RGBA", (TILE, TILE * 2))
    out.paste(tile, (0, 0))
    out.paste(tile, (0, TILE))
    return out


def panel(d: ImageDraw.ImageDraw, box: tuple[int, int, int, int], face: Rgba, sunk: bool = True) -> None:
    """A rectangle with a lit and a shaded edge."""
    x0, y0, x1, y1 = box
    dark: Rgba = shade(face, 0.62)
    light: Rgba = shade(face, 1.25)
    d.rectangle(box, fill=face)
    d.line((x0, y0, x1, y0), fill=dark if sunk else light)
    d.line((x0, y0, x0, y1), fill=dark if sunk else light)
    d.line((x0, y1, x1, y1), fill=light if sunk else dark)
    d.line((x1, y0, x1, y1), fill=light if sunk else dark)


def wooden_door(a: Art) -> Image.Image:
    """Four panes of glass over two sunk panels, a brass knob."""
    tall: Image.Image = tall_of(a.tile(19).rotate(90))
    d: ImageDraw.ImageDraw = ImageDraw.Draw(tall)
    edge: Rgba = (74, 46, 22, 255)
    d.rectangle((0, 0, 31, 63), outline=edge)
    for x in (5, 17):
        for y in (5, 16):
            d.rectangle((x - 1, y - 1, x + 10, y + 9), fill=edge)
            d.rectangle((x, y, x + 9, y + 8), fill=(150, 196, 214, 255))
            d.line((x + 1, y + 6, x + 6, y + 1), fill=(222, 240, 246, 255))
    for x in (5, 17):
        panel(d, (x, 40, x + 9, 57), (139, 92, 46, 255))
    d.rectangle((26, 32, 28, 35), fill=(214, 170, 62, 255))
    d.point((26, 32), fill=(255, 232, 150, 255))
    d.line((26, 36, 28, 36), fill=(110, 80, 24, 255))
    return tall


def steel_door(a: Art) -> Image.Image:
    """Riveted plate, a barred slot to look through, a heavy bar."""
    tall: Image.Image = tall_of(a.tile(36))
    d: ImageDraw.ImageDraw = ImageDraw.Draw(tall)
    panel(d, (2, 2, 29, 61), (104, 108, 114, 255), False)
    panel(d, (7, 9, 24, 16), (22, 26, 30, 255))
    for x in (11, 15, 19):
        d.line((x, 10, x, 15), fill=(142, 148, 154, 255))
    for y in (23, 53):
        panel(d, (2, y, 29, y + 4), (82, 86, 92, 255), False)
    panel(d, (21, 31, 27, 34), (190, 196, 202, 255), False)
    d.rectangle((22, 37, 24, 40), fill=(20, 20, 22, 255))
    for y in (5, 25, 55, 59):
        for x in (5, 26):
            d.point((x, y), fill=(198, 204, 210, 255))
    return tall


def airlock(a: Art) -> Image.Image:
    """White plate with a round port, a hand wheel and hazard bands."""
    tall: Image.Image = tall_of(a.tile(215))
    d: ImageDraw.ImageDraw = ImageDraw.Draw(tall)
    stripes: Image.Image = a.tile(208)
    panel(d, (2, 2, 29, 61), (214, 220, 226, 255), False)
    tall.paste(stripes.crop((0, 0, 28, 4)), (2, 2))
    tall.paste(stripes.crop((0, 0, 28, 4)), (2, 58))
    d.ellipse((8, 10, 23, 25), fill=(96, 104, 112, 255))
    d.ellipse((10, 12, 21, 23), fill=(46, 78, 104, 255))
    d.line((12, 18, 16, 14), fill=(170, 206, 226, 255))
    d.ellipse((9, 34, 22, 47), outline=(170, 60, 44, 255), width=2)
    d.line((10, 40, 21, 40), fill=(170, 60, 44, 255))
    d.line((15, 35, 15, 46), fill=(170, 60, 44, 255))
    return tall


def vending(a: Art) -> Image.Image:
    """A lit window of goods most of the way down, the slot at the foot."""
    old: Image.Image = a.tile(400)
    red: Rgba = old.getpixel((2, 14))
    tall: Image.Image = Image.new("RGBA", (TILE, TILE * 2), red)
    d: ImageDraw.ImageDraw = ImageDraw.Draw(tall)
    goods: Image.Image = old.crop((4, 9, 23, 24))
    panel(d, (0, 0, 31, 63), red, False)
    d.rectangle((1, 1, 30, 7), fill=shade(red, 1.25))
    d.rectangle((4, 3, 27, 5), fill=(250, 236, 214, 255))
    d.rectangle((2, 9, 22, 45), fill=(24, 28, 34, 255))
    tall.paste(goods.crop((0, 0, 19, 14)), (3, 10))
    tall.paste(goods.crop((0, 0, 19, 14)), (3, 21))
    tall.paste(goods.crop((0, 0, 19, 13)), (3, 32))
    tall.paste(old.crop((24, 11, 31, 28)), (24, 16))
    d.rectangle((3, 49, 22, 57), fill=(16, 18, 22, 255))
    d.line((4, 50, 21, 50), fill=(92, 100, 110, 255))
    d.rectangle((0, 61, 31, 63), fill=shade(red, 0.45))
    return tall


def bank(a: Art) -> Image.Image:
    """The old terminal at eye height on a plain steel body, a lit sign."""
    old: Image.Image = a.tile(406)
    body: Rgba = (78, 86, 98, 255)
    tall: Image.Image = Image.new("RGBA", (TILE, TILE * 2), body)
    d: ImageDraw.ImageDraw = ImageDraw.Draw(tall)
    panel(d, (0, 0, 31, 63), body, False)
    d.rectangle((2, 2, 29, 7), fill=(44, 132, 92, 255))
    d.rectangle((9, 4, 22, 5), fill=(222, 246, 232, 255))
    tall.paste(old.crop((1, 6, 31, 31)), (1, 9))
    panel(d, (5, 40, 26, 57), (66, 73, 84, 255))
    d.rectangle((22, 47, 23, 50), fill=(150, 160, 172, 255))
    return tall


def fridge(a: Art) -> Image.Image:
    """A small freezer door over a tall one, a handle on each."""
    old: Image.Image = a.tile(471)
    face: Rgba = old.getpixel((8, 6))
    tall: Image.Image = Image.new("RGBA", (TILE, TILE * 2), face)
    d: ImageDraw.ImageDraw = ImageDraw.Draw(tall)
    for box in ((0, 0, 31, 19), (0, 21, 31, 61)):
        panel(d, box, face, False)
        d.rectangle((box[0] + 3, box[1] + 3, box[0] + 6, box[3] - 3), fill=shade(face, 1.12))
    d.line((0, 20, 31, 20), fill=(52, 58, 66, 255))
    d.rectangle((0, 62, 31, 63), fill=(52, 58, 66, 255))
    for y0, y1 in ((7, 16), (26, 42)):
        d.rectangle((25, y0, 27, y1), fill=(222, 228, 234, 255))
        d.line((28, y0 + 1, 28, y1 + 1), fill=shade(face, 0.55))
    return tall


def locker(a: Art) -> Image.Image:
    """Two narrow doors the whole height, vents above and below."""
    face: Rgba = a.tile(476).getpixel((8, 16))
    tall: Image.Image = Image.new("RGBA", (TILE, TILE * 2), face)
    d: ImageDraw.ImageDraw = ImageDraw.Draw(tall)
    for x in (0, 16):
        panel(d, (x, 0, x + 15, 61), face, False)
        for y in (6, 9, 12, 49, 52, 55):
            d.line((x + 4, y, x + 11, y), fill=shade(face, 0.55))
            d.line((x + 4, y + 1, x + 11, y + 1), fill=shade(face, 1.2))
        d.rectangle((x + 11, 28, x + 12, 34), fill=(54, 60, 66, 255))
        d.rectangle((x + 5, 18, x + 10, 21), fill=(232, 232, 220, 255))
    d.rectangle((0, 62, 31, 63), fill=shade(face, 0.45))
    return tall


def pump(a: Art) -> Image.Image:
    """A display and a nozzle over a yellow and black body."""
    tall: Image.Image = Image.new("RGBA", (TILE, TILE * 2), (44, 44, 46, 255))
    d: ImageDraw.ImageDraw = ImageDraw.Draw(tall)
    yellow: Rgba = (226, 166, 28, 255)
    panel(d, (0, 0, 31, 63), (52, 52, 56, 255), False)
    d.rectangle((1, 1, 30, 7), fill=yellow)
    panel(d, (4, 11, 21, 22), (196, 208, 190, 255))
    for y in (14, 18):
        d.line((7, y, 17, y), fill=(34, 44, 34, 255))
    for x in (5, 11, 17):
        d.rectangle((x, 26, x + 3, 28), fill=yellow)
    d.rectangle((25, 14, 28, 24), fill=(150, 156, 162, 255))
    d.line((27, 24, 27, 50), fill=(12, 12, 12, 255), width=2)
    d.line((22, 52, 27, 50), fill=(12, 12, 12, 255), width=2)
    panel(d, (3, 34, 20, 58), yellow, False)
    d.rectangle((0, 61, 31, 63), fill=(20, 20, 22, 255))
    return tall


def blanket(a: Art) -> Image.Image:
    """A quilted red blanket."""
    im: Image.Image = Image.new("RGBA", (TILE, TILE), (176, 44, 40, 255))
    px = im.load()
    for y in range(TILE):
        for x in range(TILE):
            by: float = 1.0
            if (x + y) % 8 == 0 or (x - y) % 8 == 0:
                by = 0.80
            elif (x + y) % 8 == 1 or (x - y) % 8 == 1:
                by = 1.14
            elif (x * 7 + y * 13) % 11 == 0:
                by = 0.94
            px[x, y] = shade(px[x, y], by)
    return im


def linen(a: Art) -> Image.Image:
    """White sheets with soft folds."""
    im: Image.Image = Image.new("RGBA", (TILE, TILE), (228, 226, 218, 255))
    px = im.load()
    for y in range(TILE):
        for x in range(TILE):
            fold: int = (x * 3 + y + (y // 5) * 7) % 16
            px[x, y] = shade(px[x, y], 0.91 if fold == 0 else 1.05 if fold == 1 else 0.98 if (x + y * 5) % 7 == 0 else 1.0)
    return im


def main() -> int:
    parser: argparse.ArgumentParser = argparse.ArgumentParser(
        description="Draw the halves of blocks two cells high from the one-block tiles.",
        epilog="example: tools/craft-tall-textures.py && tools/craft-pack-atlas.sh")
    parser.add_argument("root", nargs="?", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."),
                        help="the source tree (default: the one this script is in)")
    parser.add_argument("--license", action="store_true", help="show the license")
    args: argparse.Namespace = parser.parse_args()
    if args.license:
        print(LICENSE)
        return 0
    art: Art = Art(args.root)
    pictures = (wooden_door, steel_door, airlock, vending, bank, fridge, locker, pump)
    for i, draw in enumerate(pictures):
        art.cut(i * 2, draw(art))
    single = (blanket, linen)
    for i, draw in enumerate(single):
        draw(art).save(os.path.join(art.out, f"tile_{len(pictures) * 2 + i}.png"))
    print(f"wrote {len(pictures) * 2 + len(single)} tiles to {art.out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
