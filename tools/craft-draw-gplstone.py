#!/usr/bin/env python3
"""craft-draw-gplstone.py: draws GPLstone's tiles and icons (0.124).

Tiles 704-740 (assets/src/blocks/gplstone/) and item icons 477-489, in code:
no generation service.  Run tools/craft-pack-atlas.sh after it.

SPDX-License-Identifier: AGPL-3.0-or-later
"""
import argparse
import math
import os
import random

from PIL import Image, ImageDraw

LICENSE: str = ("craft-draw-gplstone.py is part of librecraft.\n"
                "License: AGPL-3.0-or-later <https://www.gnu.org/licenses/agpl-3.0.html>")

Rgb = tuple[int, int, int]

OFF: Rgb = (26, 74, 58)
DIM: Rgb = (34, 128, 92)
MID: Rgb = (48, 190, 130)
ON: Rgb = (120, 255, 190)
SLATE: Rgb = (92, 97, 104)
STEEL: Rgb = (150, 156, 163)
FIRST_ICON: int = 477


def shade(c: Rgb, by: float) -> Rgb:
    return tuple(max(0, min(255, int(v * by))) for v in c)  # type: ignore[return-value]


def grain(c: Rgb, seed: str, amount: float = 0.12) -> Image.Image:
    rng: random.Random = random.Random(seed)
    img: Image.Image = Image.new("RGBA", (32, 32))
    for y in range(0, 32, 2):
        for x in range(0, 32, 2):
            p: Rgb = shade(c, 1.0 + rng.uniform(-amount, amount))
            for dy in range(2):
                for dx in range(2):
                    img.putpixel((x + dx, y + dy), p + (255,))
    return img


def slab(seed: str) -> Image.Image:
    img: Image.Image = grain(SLATE, seed, 0.08)
    d: ImageDraw.ImageDraw = ImageDraw.Draw(img)
    d.rectangle((0, 0, 31, 31), outline=shade(SLATE, 0.6) + (255,))
    d.line((1, 1, 30, 1), fill=shade(SLATE, 1.25) + (255,))
    d.line((1, 1, 1, 30), fill=shade(SLATE, 1.25) + (255,))
    return img


def glow(d: ImageDraw.ImageDraw, box: tuple[int, int, int, int], on: bool) -> None:
    c: Rgb = ON if on else OFF
    d.rectangle(box, fill=c + (255,), outline=shade(c, 0.55) + (255,))


GLYPHS: dict[str, list[str]] = {
    "N": ["#...#", "##..#", "#.#.#", "#..##", "#...#"],
    "O": [".###.", "#...#", "#...#", "#...#", ".###."],
    "T": ["#####", "..#..", "..#..", "..#..", "..#.."],
    "A": [".###.", "#...#", "#####", "#...#", "#...#"],
    "D": ["####.", "#...#", "#...#", "#...#", "####."],
    "R": ["####.", "#...#", "####.", "#..#.", "#...#"],
    "X": ["#...#", ".#.#.", "..#..", ".#.#.", "#...#"],
    "L": ["#....", "#....", "#....", "#....", "#####"],
    "C": [".####", "#....", "#....", "#....", ".####"],
    "H": ["#...#", "#...#", "#####", "#...#", "#...#"],
}


def text(img: Image.Image, word: str, x: int, y: int, c: Rgb) -> None:
    for ch in word:
        for r, row in enumerate(GLYPHS[ch]):
            for k, px in enumerate(row):
                if px == "#":
                    img.putpixel((x + k, y + r), c + (255,))
        x += 6


def outlets(d: ImageDraw.ImageDraw, on: bool) -> None:
    """the middle of every edge: the knob a signal leaves by is cut from one of
    them, whichever way the block looks (what comes in has knobs of its own)"""
    for box in ((11, 0, 20, 7), (11, 24, 20, 31), (0, 11, 7, 20), (24, 11, 31, 20)):
        d.rectangle(box, fill=(ON if on else OFF) + (255,))


def copyleft(d: ImageDraw.ImageDraw, c: Rgb) -> None:
    """the (c) the other way round"""
    d.ellipse((5, 5, 26, 26), outline=c + (255,), width=2)
    d.arc((10, 10, 21, 21), 225, 135, fill=c + (255,), width=2)


def tiles() -> list[Image.Image]:
    out: list[Image.Image] = []
    for i, c in enumerate((OFF, DIM, MID, ON)):
        out.append(grain(c, f"dust{i}", 0.22))
    for name in ("lever", "button", "plate", "sensor", "repeater", "comparator"):
        for on in (False, True):
            img: Image.Image = slab(name)
            d: ImageDraw.ImageDraw = ImageDraw.Draw(img)
            if name in ("lever", "button"):
                img = grain(ON if on else shade(STEEL, 0.9), name, 0.08)
            elif name == "plate":
                d.rectangle((4, 4, 27, 27), outline=(DIM if not on else ON) + (255,))
            elif name == "sensor":
                d.ellipse((8, 8, 23, 23), fill=(20, 24, 28, 255), outline=shade(STEEL, 0.8) + (255,))
                d.ellipse((12, 12, 19, 19), fill=(ON if on else OFF) + (255,))
            elif name == "repeater":
                outlets(d, on)
                d.rectangle((13, 2, 18, 29), fill=(ON if on else OFF) + (255,))
                d.rectangle((2, 13, 29, 18), fill=(ON if on else OFF) + (255,))
            else:
                outlets(d, on)
                glow(d, (10, 10, 21, 21), on)
            out.append(img)
    for word in ("NOT", "AND", "OR", "XOR", "LAT"):
        for on in (False, True):
            img = slab("gate")
            d = ImageDraw.Draw(img)
            outlets(d, on)
            d.rectangle((1, 8, 30, 23), fill=(20, 24, 28, 255))
            text(img, word, 16 - (len(word) * 6 - 1) // 2, 13, ON if on else STEEL)
            # (read by whoever set it down)
            img = img.transpose(Image.Transpose.ROTATE_270)
            out.append(img)
    img = grain(MID, "block", 0.15)
    d = ImageDraw.Draw(img)
    d.rectangle((0, 0, 31, 31), outline=shade(MID, 0.55) + (255,))
    copyleft(d, (232, 255, 244))
    out.append(img)
    for on in (False, True):
        img = slab("port")
        d = ImageDraw.Draw(img)
        d.rectangle((6, 6, 25, 25), fill=(20, 24, 28, 255))
        for k in range(4):
            glow(d, (8 + k * 4, 9, 10 + k * 4, 22), on)
        out.append(img)
    for on in (False, True):
        img = grain((250, 236, 190) if on else (96, 88, 70), "lamp", 0.07)
        d = ImageDraw.Draw(img)
        frame: Rgb = (74, 78, 84)
        d.rectangle((0, 0, 31, 31), outline=frame + (255,), width=3)
        d.line((16, 0, 16, 31), fill=frame + (255,))
        d.line((0, 16, 31, 16), fill=frame + (255,))
        out.append(img)
    out.append(slab("side"))
    # pistons (0.126): the plate, the same with slime of bitumen and rubber on
    # it, the body, its inside and the rod
    plate: Image.Image = grain((171, 132, 80), "plate", 0.10)
    d = ImageDraw.Draw(plate)
    for y in (0, 11, 21):
        d.line((0, y, 31, y), fill=(116, 84, 48, 255))
    d.rectangle((0, 0, 31, 31), outline=(104, 76, 44, 255))
    for x, y in ((2, 2), (28, 2), (2, 28), (28, 28)):
        d.rectangle((x, y, x + 1, y + 1), fill=STEEL + (255,))
    out.append(plate)
    sticky: Image.Image = plate.copy()
    rng: random.Random = random.Random("sticky")
    d = ImageDraw.Draw(sticky)
    d.ellipse((5, 5, 26, 26), fill=DIM + (255,), outline=OFF + (255,))
    for _ in range(9):
        x = rng.randint(6, 22)
        y = rng.randint(6, 22)
        d.ellipse((x, y, x + rng.randint(3, 7), y + rng.randint(3, 7)), fill=MID + (255,))
    d.ellipse((10, 9, 14, 12), fill=ON + (255,))
    out.append(sticky)
    body: Image.Image = grain(SLATE, "body", 0.12)
    d = ImageDraw.Draw(body)
    d.rectangle((0, 0, 31, 31), outline=shade(SLATE, 0.55) + (255,))
    d.rectangle((6, 6, 25, 25), outline=shade(SLATE, 0.7) + (255,))
    d.rectangle((13, 13, 18, 18), fill=MID + (255,), outline=OFF + (255,))
    out.append(body)
    inside: Image.Image = grain(shade(SLATE, 0.6), "inside", 0.10)
    d = ImageDraw.Draw(inside)
    d.rectangle((0, 0, 31, 31), outline=shade(SLATE, 0.4) + (255,))
    d.rectangle((10, 10, 21, 21), fill=(20, 24, 28, 255))
    out.append(inside)
    rod: Image.Image = grain(STEEL, "rod", 0.05)
    d = ImageDraw.Draw(rod)
    for x in (13, 18):
        d.line((x, 0, x, 31), fill=shade(STEEL, 0.75) + (255,))
    out.append(rod)
    return out


def iso(top: Image.Image, high: int) -> Image.Image:
    """a slab of @high pixels seen from above, for an icon"""
    img: Image.Image = Image.new("RGBA", (32, 32))
    base: int = 26 - high
    for z in range(32):
        for x in range(32):
            px: tuple[int, ...] = top.getpixel((x, z))
            sx: int = int(16 + (x - z) * 0.45)
            sy: int = int(base - 8 + (x + z) * 0.25)
            if 0 <= sx < 32 and 0 <= sy < 32:
                img.putpixel((sx, sy), px)
                if x == 31 or z == 31:
                    side: Rgb = shade(px[:3], 0.55 if x == 31 else 0.75)
                    for k in range(1, high + 1):
                        if sy + k < 32:
                            img.putpixel((sx, sy + k), side + (255,))
    return img


def icons(t: list[Image.Image]) -> list[Image.Image]:
    rng: random.Random = random.Random("heap")
    heap: Image.Image = Image.new("RGBA", (32, 32))
    for _ in range(420):
        a: float = rng.uniform(0.0, math.pi)
        r: float = rng.uniform(0.0, 1.0)
        x: int = int(16 + math.cos(a) * 12 * r)
        y: int = int(26 - math.sin(a) * 13 * r * (1.0 - abs(math.cos(a)) * 0.3))
        heap.putpixel((x, y), rng.choice((DIM, MID, MID, ON)) + (255,))
    lever: Image.Image = iso(t[31], 4)
    d: ImageDraw.ImageDraw = ImageDraw.Draw(lever)
    d.line((15, 17, 22, 4), fill=shade(STEEL, 0.7) + (255,), width=3)
    d.ellipse((19, 1, 25, 7), fill=ON + (255,), outline=shade(ON, 0.5) + (255,))
    button: Image.Image = iso(t[31], 3)
    d = ImageDraw.Draw(button)
    d.ellipse((10, 11, 21, 19), fill=shade(ON, 0.6) + (255,))
    d.ellipse((10, 9, 21, 16), fill=ON + (255,))
    sensor: Image.Image = iso(t[10], 8)
    return [heap, lever, button, iso(t[9], 2), sensor, iso(t[13], 4), iso(t[19], 4), iso(t[15], 4),
            iso(t[26], 12), iso(t[28], 9), iso(t[30], 12), iso(t[32], 12), iso(t[33], 12)]


def main() -> int:
    here: str = os.path.dirname(os.path.abspath(__file__))
    p: argparse.ArgumentParser = argparse.ArgumentParser(
        description="Draws GPLstone's 37 block tiles and 13 item icons.",
        epilog="examples:\n  tools/craft-draw-gplstone.py && tools/craft-pack-atlas.sh\n"
               "  tools/craft-draw-gplstone.py ~/source/projects/librecraft",
        formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("root", nargs="?", default=os.path.dirname(here), help="source tree (default: the one this is in)")
    p.add_argument("--license", action="store_true", help="print the license and exit")
    args: argparse.Namespace = p.parse_args()
    if args.license:
        print(LICENSE)
        return 0
    sheet: str = os.path.join(args.root, "assets", "src", "blocks", "gplstone")
    os.makedirs(sheet, exist_ok=True)
    drawn: list[Image.Image] = tiles()
    for i, img in enumerate(drawn):
        img.save(os.path.join(sheet, f"tile_{i}.png"))
    made: list[Image.Image] = icons(drawn)
    for i, img in enumerate(made):
        img.save(os.path.join(args.root, "assets", "src", "items", f"frame_{FIRST_ICON + i}.png"))
    print(f"drew {len(drawn)} tiles and {len(made)} icons")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
