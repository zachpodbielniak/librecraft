#!/usr/bin/env python3
# craft-derive-textures.py - derive new block tiles and item icons from the
# generated ones, locally and for free
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# The 0.10.0 art pass generated four 16-tile block sheets and 40 item icons
# with PixelLab (see assets/manifest.yaml).  Everything this script writes
# is made from those files: recoloured along a palette ramp, overlaid with
# moss, cracks, veins or gems, cut and re-assembled, or drawn pixel by pixel
# with colours sampled from them.  No generation service is involved, so
# re-running it costs nothing and gives the same bytes every time: every
# random choice is seeded from the tile's own name.
#
# It writes:
#   assets/src/blocks/{nature,stone,plants,crafted}/tile_{0..15}.png
#       (atlas tiles 64-127, packed after the existing four sheets)
#   assets/src/items/frame_{40..77}.png
#       (item icons 40-77; 77, the oil bucket, since 0.20)
#   assets/src/blocks/decor/tile_{0..15}.png
#       (atlas tiles 208-223, since 0.33: the materials of lights and
#       decorations built from boxes: hazard stripes, dark steel, lamp
#       shade, rubber, cone orange, reflective white, LED glow, aluminium,
#       framed glass, cushions, a pot, dark wood, paints, wire)
# and never touches the existing tiles or icons.  Run
# tools/craft-pack-atlas.sh afterwards to rebuild data/textures/*.png.
#
# Conventions the game relies on:
#   - cube tiles tile seamlessly: overlays wrap around the edges, sources
#     are already seamless, and procedural patterns have periods that
#     divide 32;
#   - CROSS (plant) tiles are alpha tested: alpha is 0 outside the plant
#     and 255 inside, and the plant stands on the bottom row;
#   - icons have a transparent background and a near-black outline like
#     the generated ones.
#
# Python 3 standard library and Pillow only.

import argparse
import colorsys
import hashlib
import math
import os
import random
import sys
from typing import Callable, Optional

from PIL import Image

LICENSE: str = """craft-derive-textures.py is part of librecraft.
Copyright (C) 2026 Zach Podbielniak
License: GNU AGPL version 3 or later <https://www.gnu.org/licenses/agpl.html>.
This is free software: you are free to change and redistribute it.
There is NO WARRANTY, to the extent permitted by law."""

TILE: int = 32
OUTLINE: tuple[int, int, int, int] = (2, 2, 2, 255)
CLEAR: tuple[int, int, int, int] = (0, 0, 0, 0)

# The existing sheets, in atlas order: tile index N is SHEETS[N // 16],
# tile_{N % 16}.png.
OLD_SHEETS: list[str] = ["terrain", "wood_ores", "building", "industry"]
NEW_SHEETS: list[str] = ["nature", "stone", "plants", "crafted"]
DECOR_FIRST: int = 208   # the decor sheet (0.33) follows the 13 sheets before it

Rgba = tuple[int, int, int, int]
Ramp = list[str]


# ---------------------------------------------------------------------------
# sources and small helpers
# ---------------------------------------------------------------------------

class Sources(object):
    """Loads the generated tiles and icons under ROOT/assets/src on demand."""

    def __init__(self, root: str):
        self.root: str = root
        self.tiles: dict[int, Image.Image] = {}
        self.icons: dict[int, Image.Image] = {}

    def tile(self, index: int) -> Image.Image:
        """Returns a copy of atlas tile INDEX (0-63) as RGBA."""
        if index not in self.tiles:
            sheet: str = OLD_SHEETS[index // 16]
            path: str = os.path.join(self.root, "assets", "src", "blocks",
                                     sheet, f"tile_{index % 16}.png")
            self.tiles[index] = Image.open(path).convert("RGBA")
        return self.tiles[index].copy()

    def icon(self, index: int) -> Image.Image:
        """Returns a copy of item icon INDEX (0-39) as RGBA."""
        if index not in self.icons:
            path: str = os.path.join(self.root, "assets", "src", "items",
                                     f"frame_{index}.png")
            self.icons[index] = Image.open(path).convert("RGBA")
        return self.icons[index].copy()


def rng_for(name: str) -> random.Random:
    """A random generator seeded from NAME, so a tile is reproducible."""
    digest: bytes = hashlib.sha256(name.encode("utf-8")).digest()
    return random.Random(int.from_bytes(digest[:8], "big"))


def hex_rgb(value: str) -> tuple[int, int, int]:
    value = value.lstrip("#")
    return (int(value[0:2], 16), int(value[2:4], 16), int(value[4:6], 16))


def lum(c: tuple[int, ...]) -> float:
    """Perceived brightness 0..255 of an RGB(A) colour."""
    return 0.299 * c[0] + 0.587 * c[1] + 0.114 * c[2]


def ramp_at(ramp: Ramp, t: float) -> Rgba:
    """The colour at T (0 = darkest stop, 1 = lightest) along RAMP."""
    stops: list[tuple[int, int, int]] = [hex_rgb(s) for s in ramp]
    t = min(1.0, max(0.0, t))
    pos: float = t * (len(stops) - 1)
    i: int = min(int(pos), len(stops) - 2)
    f: float = pos - i
    a: tuple[int, int, int] = stops[i]
    b: tuple[int, int, int] = stops[i + 1]
    return (round(a[0] + (b[0] - a[0]) * f), round(a[1] + (b[1] - a[1]) * f),
            round(a[2] + (b[2] - a[2]) * f), 255)


def blank() -> Image.Image:
    return Image.new("RGBA", (TILE, TILE), CLEAR)


def wrap_dist(ax: float, ay: float, bx: float, by: float) -> float:
    """Distance on the 32x32 torus, so shapes wrap across tile edges."""
    dx: float = abs(ax - bx)
    dy: float = abs(ay - by)
    dx = min(dx, TILE - dx)
    dy = min(dy, TILE - dy)
    return math.hypot(dx, dy)


def is_outline(c: Rgba) -> bool:
    return c[3] > 0 and max(c[0], c[1], c[2]) < 30


def saturation(c: Rgba) -> float:
    return colorsys.rgb_to_hsv(c[0] / 255, c[1] / 255, c[2] / 255)[1]


# ---------------------------------------------------------------------------
# recolouring
# ---------------------------------------------------------------------------

def recolor(img: Image.Image, ramp: Ramp,
            mask: Optional[Callable[[int, int, Rgba], bool]] = None,
            contrast: float = 1.0, bias: float = 0.0,
            levels: int = 0, invert: bool = False) -> Image.Image:
    """Maps each selected pixel's brightness onto RAMP.

    The brightness of the selected pixels (all opaque pixels, or those MASK
    accepts) is normalised to 0..1 over their own range (2nd to 98th
    percentile), scaled about the middle by CONTRAST, shifted by BIAS and
    optionally quantised to LEVELS steps, then looked up on the ramp.  The
    shading of the source survives while its colours are replaced, which is
    how most derived tiles keep the generated style.  Unselected pixels and
    alpha are left alone.
    """
    out: Image.Image = img.copy()
    src = img.load()
    dst = out.load()
    picked: list[tuple[int, int]] = []
    for y in range(img.height):
        for x in range(img.width):
            c: Rgba = src[x, y]
            if c[3] == 0:
                continue
            if mask is not None and not mask(x, y, c):
                continue
            picked.append((x, y))
    if not picked:
        return out
    values: list[float] = sorted(lum(src[x, y]) for x, y in picked)
    lo: float = values[int(len(values) * 0.02)]
    hi: float = values[min(len(values) - 1, int(len(values) * 0.98))]
    span: float = max(1.0, hi - lo)
    for x, y in picked:
        t: float = (lum(src[x, y]) - lo) / span
        if invert:
            t = 1.0 - t
        t = (t - 0.5) * contrast + 0.5 + bias
        if levels > 1:
            t = round(min(1.0, max(0.0, t)) * (levels - 1)) / (levels - 1)
        c = ramp_at(ramp, t)
        dst[x, y] = (c[0], c[1], c[2], src[x, y][3])
    return out


def paint(img: Image.Image, pixels: dict[tuple[int, int], Rgba]) -> None:
    px = img.load()
    for (x, y), c in pixels.items():
        px[x % TILE, y % TILE] = c


def tint_mask(img: Image.Image, mask: list[list[bool]], ramp: Ramp,
              contrast: float = 1.0, bias: float = 0.0) -> Image.Image:
    """Recolours the pixels where MASK[y][x] is set onto RAMP."""
    return recolor(img, ramp, mask=lambda x, y, c: mask[y][x],
                   contrast=contrast, bias=bias)


def blob_mask(rng: random.Random, count: int, rmin: float, rmax: float,
              ragged: float = 1.2) -> list[list[bool]]:
    """COUNT ragged round patches placed on the torus (they wrap)."""
    blobs: list[tuple[float, float, float]] = [
        (rng.uniform(0, TILE), rng.uniform(0, TILE), rng.uniform(rmin, rmax))
        for _ in range(count)]
    jitter: list[list[float]] = [[rng.uniform(-ragged, ragged)
                                  for _ in range(TILE)] for _ in range(TILE)]
    mask: list[list[bool]] = [[False] * TILE for _ in range(TILE)]
    for y in range(TILE):
        for x in range(TILE):
            for bx, by, r in blobs:
                if wrap_dist(x, y, bx, by) < r + jitter[y][x]:
                    mask[y][x] = True
                    break
    return mask


def cracks(img: Image.Image, rng: random.Random, count: int, length: int,
           dark: Rgba, light: Optional[Rgba] = None) -> None:
    """Random-walk cracks that wrap; each dark pixel gets a light lip below."""
    px = img.load()
    crack: set[tuple[int, int]] = set()
    for _ in range(count):
        x: int = rng.randrange(TILE)
        y: int = rng.randrange(TILE)
        dx: int = rng.choice([-1, 1])
        dy: int = rng.choice([-1, 1])
        for _ in range(length):
            crack.add((x % TILE, y % TILE))
            r: float = rng.random()
            if r < 0.4:
                x += dx
            elif r < 0.8:
                y += dy
            else:
                x += dx
                y += dy
            if rng.random() < 0.15:
                dx, dy = (dy, dx) if rng.random() < 0.5 else (dx, -dy)
    for x, y in crack:
        px[x, y] = dark
    if light is not None:
        for x, y in crack:
            below: tuple[int, int] = (x, (y + 1) % TILE)
            if below not in crack:
                px[below[0], below[1]] = light


def voronoi(rng: random.Random, count: int
            ) -> tuple[list[list[int]], list[list[bool]],
                       list[tuple[float, float]]]:
    """Toroidal Voronoi cells: cell id per pixel, edge flags, the seeds."""
    seeds: list[tuple[float, float]] = []
    while len(seeds) < count:
        s: tuple[float, float] = (rng.uniform(0, TILE), rng.uniform(0, TILE))
        if all(wrap_dist(s[0], s[1], o[0], o[1]) > 5.5 for o in seeds):
            seeds.append(s)
    cell: list[list[int]] = [[0] * TILE for _ in range(TILE)]
    for y in range(TILE):
        for x in range(TILE):
            best: int = min(range(count), key=lambda i: wrap_dist(
                x + 0.5, y + 0.5, seeds[i][0], seeds[i][1]))
            cell[y][x] = best
    edge: list[list[bool]] = [[False] * TILE for _ in range(TILE)]
    for y in range(TILE):
        for x in range(TILE):
            c: int = cell[y][x]
            if (cell[y][(x + 1) % TILE] != c
                    or cell[(y + 1) % TILE][x] != c):
                edge[y][x] = True
    return cell, edge, seeds


# ---------------------------------------------------------------------------
# shared palettes (sampled from or matched to the generated art)
# ---------------------------------------------------------------------------

GRASS: Ramp = ["#1e3a14", "#2f5a1c", "#4a7f26", "#6fa236", "#9bc24e"]
STEM: Ramp = ["#1f3b17", "#356224", "#4f8a2c", "#78b03e"]
STONE: Ramp = ["#3c3c3e", "#5a5a5c", "#7a7a7c", "#9a9a9a", "#b8b8b6"]
WOOD: Ramp = ["#3f2b1b", "#5f4127", "#82592d", "#a77a43", "#c89a5c"]
STRAW: Ramp = ["#6e4f12", "#9c7319", "#c9a12a", "#e3c24a", "#f4e08a"]
COPPER: Ramp = ["#4a2312", "#7c3d1d", "#b5612d", "#d98a4c", "#f0b47c"]
IRON: Ramp = ["#3d3f42", "#62666a", "#90959a", "#c4c9cc", "#eceeed"]
BRONZE: Ramp = ["#3d2610", "#6e4519", "#a26d27", "#cf9a43", "#ecc77a"]
STEEL: Ramp = ["#1d232c", "#343e4b", "#506073", "#7889a0", "#a9b8c9"]
GOLD: Ramp = ["#5c3d05", "#9a6c0b", "#d8a91a", "#f4d443", "#fff4a6"]
RUBY: Ramp = ["#3d050c", "#7a0c1b", "#b8172c", "#e8455a", "#ffb0b8"]
SAPPHIRE: Ramp = ["#08143d", "#11287a", "#1f48b8", "#4a7fe8", "#b0ccff"]
LEAD: Ramp = ["#2a2f3a", "#454c5c", "#636c80", "#8a93a6", "#b3bac8"]


# ---------------------------------------------------------------------------
# sheet "nature" (tiles 64-79)
# ---------------------------------------------------------------------------

def t_spruce_planks(s: Sources, rng: random.Random) -> Image.Image:
    return recolor(s.tile(19), ["#2e1a10", "#4a2b19", "#683c22", "#82502e",
                                "#9a6640"])


def t_birch_log(s: Sources, rng: random.Random) -> Image.Image:
    # Pale bark from the oak bark's shading, squeezed towards the light end,
    # then short dark horizontal flecks (wrapping) like birch lenticels.
    img: Image.Image = recolor(s.tile(16), ["#b9b2a0", "#d6d0be", "#e8e3d4",
                                            "#f4f1e6"], contrast=0.8)
    flecks: dict[tuple[int, int], Rgba] = {}
    for _ in range(14):
        x: int = rng.randrange(TILE)
        y: int = rng.randrange(TILE)
        w: int = rng.randint(2, 6)
        for i in range(w):
            flecks[(x + i, y)] = (40, 38, 36, 255) if i not in (0, w - 1) \
                else (88, 84, 78, 255)
        if rng.random() < 0.5:
            flecks[(x + 1, y + 1)] = (70, 66, 60, 255)
    paint(img, flecks)
    return img


def t_birch_top(s: Sources, rng: random.Random) -> Image.Image:
    return recolor(s.tile(17), ["#6e6656", "#bfa982", "#d8c49c", "#e9dab8",
                                "#f3ead2"])


def t_birch_leaves(s: Sources, rng: random.Random) -> Image.Image:
    return recolor(s.tile(18), ["#2f4a14", "#4f7322", "#76992f", "#9dbb45",
                                "#c4d873"])


def t_birch_planks(s: Sources, rng: random.Random) -> Image.Image:
    return recolor(s.tile(19), ["#8e7a52", "#b9a476", "#d0bd8d", "#e2d3a6",
                                "#efe4bf"])


def t_acacia_log(s: Sources, rng: random.Random) -> Image.Image:
    return recolor(s.tile(16), ["#2f2c29", "#4a4642", "#68625b", "#867e74",
                                "#a39a8e"])


def t_acacia_top(s: Sources, rng: random.Random) -> Image.Image:
    return recolor(s.tile(17), ["#4a4642", "#9a4a1c", "#c2622a", "#d97d3c",
                                "#eb9e5e"])


def t_acacia_leaves(s: Sources, rng: random.Random) -> Image.Image:
    return recolor(s.tile(18), ["#26300f", "#3e4c18", "#5a6a22", "#788a2e",
                                "#97a640"])


def t_acacia_planks(s: Sources, rng: random.Random) -> Image.Image:
    return recolor(s.tile(19), ["#6b2f12", "#984319", "#bb5a22", "#d4742f",
                                "#e89446"])


def t_jungle_log(s: Sources, rng: random.Random) -> Image.Image:
    # Brown bark plus vines: each vine runs the full height (so the tile
    # still repeats vertically) and wanders by a pixel now and then.
    img: Image.Image = recolor(s.tile(16), ["#2a1c0e", "#47301a", "#634425",
                                            "#7f5a31", "#9a7140"])
    vines: dict[tuple[int, int], Rgba] = {}
    for start in (rng.randrange(0, 10), rng.randrange(14, 24)):
        x: int = start
        offsets: list[int] = [0] * TILE
        for y in range(1, TILE):
            step: int = rng.choice([0, 0, 0, 1, -1])
            offsets[y] = offsets[y - 1] + step
        # Close the loop: pull the wander back to 0 by the last row.
        drift: int = offsets[TILE - 1]
        for y in range(TILE):
            vx: int = x + offsets[y] - round(drift * y / (TILE - 1))
            vines[(vx, y)] = ramp_at(GRASS, 0.35)
            vines[(vx + 1, y)] = ramp_at(GRASS, 0.6)
            if rng.random() < 0.18:
                vines[(vx + rng.choice([-1, 2]), y)] = ramp_at(GRASS, 0.8)
    paint(img, vines)
    return img


def t_jungle_top(s: Sources, rng: random.Random) -> Image.Image:
    return recolor(s.tile(17), ["#3b2816", "#7a5432", "#986c42", "#b08452",
                                "#c79c66"])


def t_jungle_leaves(s: Sources, rng: random.Random) -> Image.Image:
    return recolor(s.tile(18), ["#06240a", "#0e4214", "#18661c", "#2a8c26",
                                "#52b334"], contrast=1.15, bias=-0.05)


def t_jungle_planks(s: Sources, rng: random.Random) -> Image.Image:
    return recolor(s.tile(19), ["#4f2a22", "#7a4535", "#9a5e48", "#b47760",
                                "#c99179"])


def t_granite(s: Sources, rng: random.Random) -> Image.Image:
    img: Image.Image = recolor(s.tile(0), ["#5c3027", "#7e463a", "#9a5d4d",
                                           "#b37563", "#c9907c"],
                               contrast=0.7)
    specks: dict[tuple[int, int], Rgba] = {}
    for _ in range(70):
        c: Rgba = rng.choice([(52, 30, 28, 255), (214, 170, 150, 255),
                              (150, 96, 84, 255), (232, 200, 186, 255)])
        specks[(rng.randrange(TILE), rng.randrange(TILE))] = c
    paint(img, specks)
    return img


def t_marble(s: Sources, rng: random.Random) -> Image.Image:
    # Near-white from stone's shading at low contrast, then grey veins
    # drawn as wrapping random walks with a softer halo pixel.
    img: Image.Image = recolor(s.tile(0), ["#cfcfcc", "#e2e2df", "#eeeeea",
                                           "#f8f8f5"], contrast=0.6)
    px = img.load()
    for n in range(3):
        x: float = rng.uniform(0, TILE)
        y: float = rng.uniform(0, TILE)
        heading: float = rng.uniform(0.35, 0.8) * (1 if n % 2 else -1)
        angle: float = heading
        dark: bool = n == 0
        for _ in range(40):
            ix: int = int(x) % TILE
            iy: int = int(y) % TILE
            px[ix, iy] = (120, 120, 126, 255) if dark \
                else (160, 160, 166, 255)
            # wander, but keep returning to the vein's overall heading
            angle += rng.uniform(-0.35, 0.35) + (heading - angle) * 0.25
            x += math.cos(angle)
            y += math.sin(angle)
    return img


def t_basalt_side(s: Sources, rng: random.Random) -> Image.Image:
    # Vertical columns 8 px wide (32 / 8 so the tile repeats), each with
    # its own shade, a dark seam on the left and a lit edge beside it; the
    # texture inside comes from deepslate turned on its side.
    base: Image.Image = s.tile(11).rotate(90)
    src = base.load()
    img: Image.Image = blank()
    px = img.load()
    shades: list[float] = [rng.uniform(-0.08, 0.08) for _ in range(4)]
    values: list[float] = sorted(lum(src[x, y]) for x in range(TILE)
                                 for y in range(TILE))
    lo: float = values[20]
    hi: float = values[-20]
    ramp: Ramp = ["#16171a", "#26282c", "#36393e", "#4a4d52", "#5e6166"]
    for y in range(TILE):
        for x in range(TILE):
            col: int = x // 8
            t: float = ((lum(src[x, y]) - lo) / max(1.0, hi - lo) - 0.5) \
                * 0.5 + 0.45 + shades[col]
            if x % 8 == 0:
                t = 0.02
            elif x % 8 == 1:
                t += 0.25
            elif x % 8 == 7:
                t -= 0.12
            px[x, y] = ramp_at(ramp, t)
    return img


# ---------------------------------------------------------------------------
# sheet "stone" (tiles 80-95)
# ---------------------------------------------------------------------------

def t_basalt_top(s: Sources, rng: random.Random) -> Image.Image:
    # Polygonal column ends: toroidal Voronoi cells with dark seams, each
    # cell lit a little differently, deepslate grain inside.
    cell, edge, seeds = voronoi(rng, 9)
    grain = s.tile(11).load()
    shade: list[float] = [rng.uniform(0.3, 0.65) for _ in seeds]
    img: Image.Image = blank()
    px = img.load()
    ramp: Ramp = ["#141518", "#26282c", "#36393e", "#4a4d52", "#5e6166"]
    for y in range(TILE):
        for x in range(TILE):
            if edge[y][x]:
                px[x, y] = ramp_at(ramp, 0.0)
                continue
            g: float = (lum(grain[x, y]) - 60.0) / 400.0
            t: float = shade[cell[y][x]] + g
            # light from the top left: pixels whose upper-left neighbour is
            # a seam form the lit rim of the cell
            if edge[(y - 1) % TILE][x] or edge[y][(x - 1) % TILE]:
                t += 0.22
            px[x, y] = ramp_at(ramp, t)
    return img


def t_mossy_cobblestone(s: Sources, rng: random.Random) -> Image.Image:
    return tint_mask(s.tile(13), blob_mask(rng, 6, 2.5, 6.0), GRASS,
                     contrast=0.9, bias=0.05)


def t_cracked_stone_bricks(s: Sources, rng: random.Random) -> Image.Image:
    img: Image.Image = s.tile(32)
    cracks(img, rng, 5, 14, (46, 46, 48, 255), (150, 150, 150, 255))
    return img


def t_mossy_stone_bricks(s: Sources, rng: random.Random) -> Image.Image:
    return tint_mask(s.tile(32), blob_mask(rng, 5, 2.5, 5.5), GRASS,
                     contrast=0.9, bias=0.05)


def t_red_sand(s: Sources, rng: random.Random) -> Image.Image:
    return recolor(s.tile(4), ["#7a3311", "#a64a1b", "#c25e26", "#d67a3a",
                               "#e69a58"])


def t_mud(s: Sources, rng: random.Random) -> Image.Image:
    img: Image.Image = recolor(s.tile(1), ["#2a1f17", "#3a2b20", "#4a3828",
                                           "#5a4532", "#6a543e"],
                               contrast=0.7)
    wet: dict[tuple[int, int], Rgba] = {}
    for _ in range(16):
        x: int = rng.randrange(TILE)
        y: int = rng.randrange(TILE)
        wet[(x, y)] = (110, 92, 78, 255)
        wet[(x + 1, y)] = (82, 68, 56, 255)
    paint(img, wet)
    return img


def t_moss_block(s: Sources, rng: random.Random) -> Image.Image:
    return recolor(s.tile(2), ["#2f4a17", "#41631e", "#557d27", "#6b9531",
                               "#86ac43"], contrast=0.7)


PODZOL: Ramp = ["#2a1b0f", "#3e2816", "#55371d", "#6a4625", "#7f5830"]


def t_podzol_top(s: Sources, rng: random.Random) -> Image.Image:
    img: Image.Image = recolor(s.tile(1), PODZOL, contrast=0.8)
    needles: dict[tuple[int, int], Rgba] = {}
    for _ in range(22):
        x: int = rng.randrange(TILE)
        y: int = rng.randrange(TILE)
        dx: int = rng.choice([-1, 1])
        c: Rgba = rng.choice([(196, 112, 40, 255), (168, 88, 30, 255),
                              (220, 140, 60, 255)])
        for i in range(rng.randint(2, 4)):
            needles[(x + i * dx, y + i)] = c
    paint(img, needles)
    return img


def t_podzol_side(s: Sources, rng: random.Random) -> Image.Image:
    # The grass side with its green fringe turned into podzol: green
    # pixels (green clearly the strongest channel) move to the podzol ramp,
    # with a few orange needle pixels, and the dirt below stays.
    img: Image.Image = recolor(
        s.tile(3), PODZOL,
        mask=lambda x, y, c: c[1] > c[0] + 8 and c[1] > c[2] + 8,
        contrast=0.9)
    px = img.load()
    for _ in range(8):
        x: int = rng.randrange(TILE)
        y: int = rng.randrange(0, 4)
        if px[x, y][3] > 0:
            px[x, y] = (196, 112, 40, 255)
    return img


def t_packed_ice(s: Sources, rng: random.Random) -> Image.Image:
    img: Image.Image = recolor(s.tile(8), ["#3c6fb0", "#5a8ccc", "#7aa8e0",
                                           "#a2c6f0", "#cfe3fa"])
    px = img.load()
    for y in range(TILE):
        for x in range(TILE):
            c: Rgba = px[x, y]
            px[x, y] = (c[0], c[1], c[2], 255)
    cracks(img, rng, 6, 12, (222, 238, 252, 255), (90, 130, 190, 255))
    return img


def terracotta(s: Sources, rng: random.Random, ramp: Ramp) -> Image.Image:
    """Clay's shading at a quarter of its contrast: smooth matte terracotta."""
    img: Image.Image = recolor(s.tile(6), ramp, contrast=0.35)
    px = img.load()
    for _ in range(40):
        x: int = rng.randrange(TILE)
        y: int = rng.randrange(TILE)
        c: Rgba = px[x, y]
        d: int = rng.choice([-10, 10])
        px[x, y] = (max(0, min(255, c[0] + d)), max(0, min(255, c[1] + d)),
                    max(0, min(255, c[2] + d)), 255)
    return img


def t_white_terracotta(s: Sources, rng: random.Random) -> Image.Image:
    return terracotta(s, rng, ["#9c8478", "#b49c8e", "#c8b0a2", "#d6c0b2"])


def t_orange_terracotta(s: Sources, rng: random.Random) -> Image.Image:
    return terracotta(s, rng, ["#86461f", "#a05728", "#b26632", "#c27640"])


def t_red_terracotta(s: Sources, rng: random.Random) -> Image.Image:
    return terracotta(s, rng, ["#6a2a1f", "#823628", "#924031", "#a24c3c"])


def t_yellow_terracotta(s: Sources, rng: random.Random) -> Image.Image:
    return terracotta(s, rng, ["#987022", "#b2852c", "#c29436", "#d0a444"])


def t_brown_terracotta(s: Sources, rng: random.Random) -> Image.Image:
    return terracotta(s, rng, ["#3e2719", "#4e3220", "#5a3b27", "#684630"])


def t_magma(s: Sources, rng: random.Random) -> Image.Image:
    # Lava turned inside out: its bright pools become dark crust and its
    # dark seams become glowing cracks.
    src = s.tile(15).load()
    img: Image.Image = blank()
    px = img.load()
    values: list[float] = sorted(lum(src[x, y]) for x in range(TILE)
                                 for y in range(TILE))
    cut: float = values[int(len(values) * 0.28)]
    crust: Ramp = ["#1c0f0c", "#2c1712", "#3c2018", "#4e2a1e"]
    glow: Ramp = ["#ff7a12", "#ffa526", "#ffd25a"]
    for y in range(TILE):
        for x in range(TILE):
            v: float = lum(src[x, y])
            if v < cut:
                px[x, y] = ramp_at(glow, 1.0 - v / max(1.0, cut))
            else:
                px[x, y] = ramp_at(crust, (v - cut) / max(1.0, 255.0 - cut))
    return img


# ---------------------------------------------------------------------------
# sheet "plants" (tiles 96-111)
# ---------------------------------------------------------------------------

def t_dripstone(s: Sources, rng: random.Random) -> Image.Image:
    # Sandstone's layers turned upright are dripstone's vertical streaks.
    return recolor(s.tile(10).rotate(90), ["#4f3b2c", "#6e5441", "#8a6c55",
                                           "#a3856b", "#bb9e84"])


def ore(s: Sources, source: int, ramp: Ramp, flip: str = "",
        contrast: float = 1.0, bias: float = 0.0) -> Image.Image:
    """An ore from another ore tile: the fleck pixels recoloured onto RAMP.

    The five generated ores share most of their stone pixels; a pixel is a
    fleck when it differs from the majority colour of the five at that
    spot.  FLIP ("h" or "v") mirrors the result so two ores from one source
    differ; the stone around the flecks is still seamless when mirrored.
    """
    tiles: list[Image.Image] = [s.tile(i) for i in range(24, 29)]
    loads = [t.load() for t in tiles]
    mine = s.tile(source).load()
    flecks: list[list[bool]] = [[False] * TILE for _ in range(TILE)]
    for y in range(TILE):
        for x in range(TILE):
            colours: list[Rgba] = [p[x, y] for p in loads]
            common: Rgba = max(set(colours), key=colours.count)
            if colours.count(common) >= 3 and mine[x, y] != common:
                flecks[y][x] = True
            elif colours.count(common) < 3:
                flecks[y][x] = saturation(mine[x, y]) > 0.2 \
                    or lum(mine[x, y]) < 50 or lum(mine[x, y]) > 175
    img: Image.Image = tint_mask(s.tile(source), flecks, ramp,
                                 contrast=contrast, bias=bias)
    if flip == "h":
        img = img.transpose(Image.Transpose.FLIP_LEFT_RIGHT)
    elif flip == "v":
        img = img.transpose(Image.Transpose.FLIP_TOP_BOTTOM)
    return img


def t_lead_ore(s: Sources, rng: random.Random) -> Image.Image:
    return ore(s, 25, LEAD)


def t_bauxite_ore(s: Sources, rng: random.Random) -> Image.Image:
    return ore(s, 26, ["#4a1a0c", "#7a2f14", "#a8481f", "#c96a2e", "#e08f4c"])


def t_sulfur_ore(s: Sources, rng: random.Random) -> Image.Image:
    return ore(s, 28, ["#7a6a08", "#b8a512", "#e0d020", "#f6ec4a", "#fffaa8"],
               flip="h")


def t_ruby_ore(s: Sources, rng: random.Random) -> Image.Image:
    # coal's flecks are near black: lift them into the ruby's bright range
    return ore(s, 24, RUBY, flip="h", contrast=0.8, bias=0.3)


def t_sapphire_ore(s: Sources, rng: random.Random) -> Image.Image:
    return ore(s, 28, SAPPHIRE, flip="v")


def t_glow_crystal(s: Sources, rng: random.Random) -> Image.Image:
    # Facets: toroidal Voronoi cells alternately cyan and violet, each lit
    # along its own direction, with bright seams where facets meet.
    cell, edge, seeds = voronoi(rng, 8)
    hues: list[Ramp] = [["#1a6c8c", "#2fb4d0", "#6ee6f2", "#d4fbff"],
                        ["#4a2a8c", "#7a4ad0", "#b48af2", "#efe0ff"]]
    dirs: list[tuple[float, float]] = []
    for _ in seeds:
        a: float = rng.uniform(0, 2 * math.pi)
        dirs.append((math.cos(a), math.sin(a)))
    img: Image.Image = blank()
    px = img.load()
    for y in range(TILE):
        for x in range(TILE):
            c: int = cell[y][x]
            if edge[y][x]:
                px[x, y] = (230, 252, 255, 255)
                continue
            sx, sy = seeds[c]
            dx: float = ((x + 0.5 - sx + 16) % TILE) - 16
            dy: float = ((y + 0.5 - sy + 16) % TILE) - 16
            t: float = 0.5 + (dx * dirs[c][0] + dy * dirs[c][1]) / 12.0
            t = round(min(1.0, max(0.0, t)) * 3) / 3
            px[x, y] = ramp_at(hues[c % 2], 0.15 + t * 0.7)
    sparkle: dict[tuple[int, int], Rgba] = {}
    for _ in range(6):
        x: int = rng.randrange(TILE)
        y: int = rng.randrange(TILE)
        sparkle[(x, y)] = (255, 255, 255, 255)
    paint(img, sparkle)
    return img


# --- plant drawing ---------------------------------------------------------

def put(img: Image.Image, x: int, y: int, c: Rgba) -> None:
    if 0 <= x < TILE and 0 <= y < TILE:
        img.load()[x, y] = c


def blade(img: Image.Image, x0: float, h: int, lean: float, ramp: Ramp,
          width: int = 1, curve: float = 0.0) -> None:
    """A blade or stalk from the bottom row up H pixels, shaded by height."""
    for i in range(h):
        f: float = i / max(1, h - 1)
        x: float = x0 + lean * i + curve * f * f * h
        w: int = width if f < 0.75 else max(1, width - 1)
        for k in range(w):
            put(img, int(round(x)) + k, TILE - 1 - i,
                ramp_at(ramp, 0.15 + 0.8 * f - (0.15 if k else 0)))


def t_tall_grass(s: Sources, rng: random.Random) -> Image.Image:
    img: Image.Image = blank()
    for i in range(11):
        x0: float = 3 + i * 2.6 + rng.uniform(-1, 1)
        h: int = rng.randint(14, 27)
        lean: float = (x0 - 16) / 60.0 + rng.uniform(-0.08, 0.08)
        blade(img, x0, h, lean, GRASS, width=2 if i % 3 else 1,
              curve=rng.uniform(-0.12, 0.12))
    return img


def t_fern(s: Sources, rng: random.Random) -> Image.Image:
    # Fronds arch out from the base, two pixels thick near the bottom;
    # leaflets alternate along them and shorten towards the tips.
    img: Image.Image = blank()
    ramp: Ramp = ["#173512", "#24521a", "#357224", "#4f9030", "#71ad44"]
    for angle, length in ((-2.45, 15), (-2.0, 21), (-1.62, 27), (-1.2, 22),
                          (-0.75, 16)):
        x: float = 16.0
        y: float = 31.0
        a: float = angle
        bend: float = 0.035 if angle > -1.57 else -0.035
        for i in range(length):
            f: float = i / length
            ix: int = int(round(x))
            iy: int = int(round(y))
            put(img, ix, iy, ramp_at(ramp, 0.35 + f * 0.25))
            if f < 0.5:
                put(img, ix + 1, iy, ramp_at(ramp, 0.15))
            if i > 1:
                for side in (-1, 1):
                    if (i + (side > 0)) % 2:
                        continue
                    leaf: int = max(1, int(5 * (1 - f)))
                    for k in range(1, leaf + 1):
                        lx: float = x + math.cos(a + side * 1.1) * k
                        ly: float = y + math.sin(a + side * 1.1) * k
                        put(img, int(round(lx)), int(round(ly)),
                            ramp_at(ramp, 0.5 + 0.45 * f - k * 0.04
                                    - (0.15 if side > 0 else 0)))
            x += math.cos(a)
            y += math.sin(a)
            a += bend
    return img


def flower(img: Image.Image, cx: int, cy: int, petals: list[str],
           centre: Rgba, radius: int) -> None:
    for dy in range(-radius, radius + 1):
        for dx in range(-radius, radius + 1):
            d: float = math.hypot(dx, dy)
            if d <= radius + 0.3:
                t: float = 0.9 - (dx + dy + radius) / (4.0 * radius)
                put(img, cx + dx, cy + dy, ramp_at(petals, t))
    put(img, cx, cy, centre)


def stem(img: Image.Image, x: int, top: int, rng: random.Random,
         leaves: int = 2) -> None:
    for y in range(top, TILE):
        put(img, x, y, ramp_at(STEM, 0.55))
        put(img, x + 1, y, ramp_at(STEM, 0.25))
    for i in range(leaves):
        y: int = rng.randint(top + 5, TILE - 4)
        side: int = -1 if i % 2 == 0 else 1
        for k in range(1, 5):
            lx: int = x + (k if side > 0 else 1 - k)
            ly: int = y - (k // 2)
            put(img, lx, ly, ramp_at(STEM, 0.75 - k * 0.08))
            put(img, lx, ly + 1, ramp_at(STEM, 0.4))


def t_poppy(s: Sources, rng: random.Random) -> Image.Image:
    img: Image.Image = blank()
    stem(img, 15, 16, rng)
    petals: Ramp = ["#6e0a0a", "#a8141a", "#d42a2a", "#f05a4a"]
    flower(img, 16, 13, petals, (30, 20, 20, 255), 4)
    for dx, dy in ((-5, -1), (5, 0), (-1, -5), (1, 4)):
        put(img, 16 + dx, 13 + dy, ramp_at(petals, 0.5))
    put(img, 15, 13, (60, 40, 20, 255))
    return img


def t_dandelion(s: Sources, rng: random.Random) -> Image.Image:
    img: Image.Image = blank()
    stem(img, 15, 18, rng)
    flower(img, 16, 15, ["#a87a08", "#e0b40e", "#f6d82a", "#fff27a"],
           (255, 250, 170, 255), 3)
    return img


def t_bluebell(s: Sources, rng: random.Random) -> Image.Image:
    # Two arching stems, each with a row of bells hanging off its curve.
    img: Image.Image = blank()
    bell: Ramp = ["#1a246e", "#2c40a8", "#4a66dc", "#8ea8ff"]
    for base, reach, height, bells in ((12, 13, 25, (13, 17, 21, 25)),
                                       (17, -9, 18, (15, 20, 25))):
        points: list[tuple[int, int]] = []
        for i in range(26):
            f: float = i / 25
            x: int = int(round(base + reach * math.sin(f * 1.7) * f))
            y: int = int(round(31 - height * math.sin(f * math.pi * 0.62)))
            points.append((x, y))
            put(img, x, y, ramp_at(STEM, 0.55))
            put(img, x + 1, y, ramp_at(STEM, 0.25))
        for idx in bells:
            bx, by = points[idx]
            by += 1
            put(img, bx, by, ramp_at(STEM, 0.4))
            for dy in range(1, 6):
                half: int = 1 if dy < 3 else 2
                for dx in range(-half, half + 1):
                    put(img, bx + dx, by + dy,
                        ramp_at(bell, 0.9 - dy * 0.1 - (dx + half) * 0.12))
            put(img, bx - 2, by + 6, ramp_at(bell, 0.6))
            put(img, bx + 2, by + 6, ramp_at(bell, 0.3))
    for side, y in ((-1, 27), (1, 25)):
        for k in range(1, 6):
            put(img, 12 + side * k + (1 if side > 0 else 0), y - k // 2,
                ramp_at(STEM, 0.75 - k * 0.06))
            put(img, 12 + side * k + (1 if side > 0 else 0), y - k // 2 + 1,
                ramp_at(STEM, 0.4))
    return img


def t_dead_bush(s: Sources, rng: random.Random) -> Image.Image:
    img: Image.Image = blank()
    ramp: Ramp = ["#3e2410", "#5e3a1a", "#7e5226", "#9c6c38"]

    def branch(x: float, y: float, a: float, length: int, depth: int) -> None:
        for i in range(length):
            put(img, int(round(x)), int(round(y)),
                ramp_at(ramp, 0.3 + 0.15 * depth + rng.uniform(0, 0.2)))
            x += math.cos(a)
            y += math.sin(a)
            a += rng.uniform(-0.15, 0.15)
        if depth < 3:
            for turn in (-0.55, 0.5):
                branch(x, y, a + turn + rng.uniform(-0.2, 0.2),
                       max(3, int(length * 0.7)), depth + 1)

    branch(16, 31, -math.pi / 2 - 0.35, 8, 0)
    branch(16, 31, -math.pi / 2 + 0.4, 7, 1)
    return img


def mushroom(cap: Ramp, wide: int, tall: int, spots: bool) -> Image.Image:
    img: Image.Image = blank()
    stem_ramp: Ramp = ["#a8a090", "#cfc8b6", "#ece6d6"]
    top: int = TILE - 1 - 7
    for y in range(top, TILE):
        for x in range(14, 18):
            put(img, x, y, ramp_at(stem_ramp, 0.9 - (x - 14) * 0.25))
    cy: int = top
    for y in range(cy - tall, cy + 1):
        f: float = (cy - y) / tall
        half: int = int(round(wide * math.sqrt(max(0.0, 1 - f * f))))
        for x in range(16 - half, 16 + half):
            t: float = 0.35 + 0.5 * f - (x - 16) / (wide * 4.0)
            if y == cy:
                t = 0.05
            put(img, x, y, ramp_at(cap, t))
    if spots:
        for x, y in ((12, cy - 3), (18, cy - 4), (15, cy - 6), (20, cy - 1),
                     (10, cy - 1)):
            put(img, x, y, (244, 240, 232, 255))
            put(img, x + 1, y, (214, 208, 200, 255))
    return img


def t_red_mushroom(s: Sources, rng: random.Random) -> Image.Image:
    return mushroom(["#5c0c0c", "#9a1414", "#cc2424", "#ec5040"], 7, 6, True)


def t_brown_mushroom(s: Sources, rng: random.Random) -> Image.Image:
    return mushroom(["#4a3220", "#6e4c32", "#8e6644", "#ae8460"], 9, 4, False)


def t_sapling(s: Sources, rng: random.Random) -> Image.Image:
    # A thin trunk and three clumps of real oak leaf pixels.
    img: Image.Image = blank()
    leaves = s.tile(18).load()
    for y in range(18, TILE):
        put(img, 15, y, ramp_at(WOOD, 0.55))
        put(img, 16, y, ramp_at(WOOD, 0.3))
    for x, y, a in ((15, 22, -1), (16, 20, 1)):
        for k in range(1, 4):
            put(img, x + a * k, y - k, ramp_at(WOOD, 0.45))
    clumps: list[tuple[int, int, float]] = [(16, 11, 6.5), (10, 17, 4.0),
                                            (22, 15, 4.5)]
    for y in range(TILE):
        for x in range(TILE):
            for cx, cy, r in clumps:
                if math.hypot(x - cx, (y - cy) * 1.15) < r + rng.uniform(-0.8,
                                                                         0.6):
                    put(img, x, y, leaves[x, y])
                    break
    return img


# ---------------------------------------------------------------------------
# sheet "crafted" (tiles 112-127)
# ---------------------------------------------------------------------------

def t_sugar_cane(s: Sources, rng: random.Random) -> Image.Image:
    img: Image.Image = blank()
    ramp: Ramp = ["#2c5a1a", "#4a8a2a", "#76b448", "#a8d878"]
    for sx, phase in ((5, 0), (14, 3), (24, 6)):
        for y in range(TILE):
            joint: bool = (y + phase) % 8 == 0
            for k in range(3):
                t: float = (0.75, 0.5, 0.25)[k]
                if joint:
                    t = 0.15 if k else 0.4
                put(img, sx + k, y, ramp_at(ramp, t))
            if (y + phase) % 8 == 4 and rng.random() < 0.7:
                side: int = rng.choice([-1, 1])
                ox: int = sx - 1 if side < 0 else sx + 3
                for k in range(3):
                    put(img, ox + side * k, y - k, ramp_at(ramp, 0.6))
    return img


def wheat(stage: int, rng: random.Random) -> Image.Image:
    """Wheat stage 0-3: sprouts, green, yellow-green, ripe with ears."""
    img: Image.Image = blank()
    heights: list[tuple[int, int]] = [(3, 6), (8, 14), (16, 23), (21, 29)]
    ramps: list[Ramp] = [STEM, STEM,
                         ["#4a5a14", "#7a8e22", "#a8b636", "#d0d45a"],
                         STRAW]
    lo, hi = heights[stage]
    ramp: Ramp = ramps[stage]
    for i in range(8):
        x0: float = 2.5 + i * 3.9 + rng.uniform(-0.8, 0.8)
        h: int = rng.randint(lo, hi)
        lean: float = rng.uniform(-0.06, 0.06)
        blade(img, x0, h, lean, ramp)
        if stage >= 1:
            # a leaf off the stalk
            ly: int = TILE - 1 - rng.randint(2, max(3, h // 2))
            side: int = rng.choice([-1, 1])
            for k in range(1, 3 + stage):
                put(img, int(round(x0 + lean * (TILE - 1 - ly))) + side * k,
                    ly - k // 2, ramp_at(ramp, 0.55))
        if stage == 3:
            top: int = TILE - h
            tx: int = int(round(x0 + lean * h))
            for k in range(7):
                y: int = top + k
                put(img, tx - 1, y, ramp_at(STRAW, 0.55 if k % 2 else 0.8))
                put(img, tx, y, ramp_at(STRAW, 0.95 if k % 2 else 0.7))
                put(img, tx + 1, y, ramp_at(STRAW, 0.4 if k % 2 else 0.6))
            put(img, tx, top - 1, ramp_at(STRAW, 0.9))
            put(img, tx, top - 2, ramp_at(STRAW, 0.7))
    return img


def t_wheat_0(s: Sources, rng: random.Random) -> Image.Image:
    return wheat(0, rng)


def t_wheat_1(s: Sources, rng: random.Random) -> Image.Image:
    return wheat(1, rng)


def t_wheat_2(s: Sources, rng: random.Random) -> Image.Image:
    return wheat(2, rng)


def t_wheat_3(s: Sources, rng: random.Random) -> Image.Image:
    return wheat(3, rng)


def t_red_mushroom_cap(s: Sources, rng: random.Random) -> Image.Image:
    img: Image.Image = recolor(s.tile(35), ["#7a1010", "#9e1a18", "#b82420",
                                            "#cc3a2c"], contrast=0.6)
    spots: dict[tuple[int, int], Rgba] = {}
    placed: list[tuple[int, int]] = []
    while len(placed) < 7:
        x: int = rng.randrange(TILE)
        y: int = rng.randrange(TILE)
        if all(wrap_dist(x, y, px, py) > 9 for px, py in placed):
            placed.append((x, y))
    for x, y in placed:
        r: float = rng.choice([2.0, 2.6, 3.2])
        for dy in range(-4, 5):
            for dx in range(-4, 5):
                d: float = math.hypot(dx, dy)
                if d <= r:
                    c: Rgba = (240, 236, 228, 255) if dx + dy < r * 0.5 \
                        else (208, 202, 194, 255)
                    spots[(x + dx, y + dy)] = c
    paint(img, spots)
    return img


def t_brown_mushroom_cap(s: Sources, rng: random.Random) -> Image.Image:
    img: Image.Image = recolor(s.tile(6), ["#6a4a30", "#7e5a3c", "#906a48",
                                           "#a27c58"], contrast=0.5)
    specks: dict[tuple[int, int], Rgba] = {}
    for _ in range(30):
        specks[(rng.randrange(TILE), rng.randrange(TILE))] = rng.choice(
            [(176, 144, 108, 255), (88, 60, 40, 255)])
    paint(img, specks)
    return img


def t_mushroom_stem(s: Sources, rng: random.Random) -> Image.Image:
    return recolor(s.tile(16), ["#b8b0a0", "#d0c9b8", "#e2dccc", "#f0ebdf"],
                   contrast=0.8)


def t_bronze_block(s: Sources, rng: random.Random) -> Image.Image:
    return recolor(s.tile(36), BRONZE)


def t_bed_top(s: Sources, rng: random.Random) -> Image.Image:
    # Pillow at the top (the head end), red blanket with a folded hem; the
    # blanket's weave is concrete's noise at low contrast.
    img: Image.Image = recolor(s.tile(35), ["#7a1414", "#9a1e1c", "#b02a26",
                                            "#c23a32"], contrast=0.5)
    px = img.load()
    for y in range(0, 11):
        for x in range(TILE):
            if y in (0, 10) or x in (0, TILE - 1):
                px[x, y] = (150, 144, 140, 255)
            elif 3 <= x <= 28 and 2 <= y <= 8:
                t: int = 0 if (x - 3 + y - 2) > 22 else 1
                px[x, y] = (246, 244, 240, 255) if t else (214, 210, 206, 255)
            else:
                px[x, y] = (196, 190, 186, 255)
    for x in range(TILE):
        px[x, 11] = (210, 70, 60, 255)
        px[x, 12] = (230, 230, 226, 255)
        px[x, 13] = (210, 70, 60, 255)
        px[x, 14] = (110, 22, 22, 255)
    return img


def t_bed_side(s: Sources, rng: random.Random) -> Image.Image:
    # Blanket over the upper part, the wooden frame and legs below.
    planks = s.tile(19)
    img: Image.Image = recolor(s.tile(35), ["#7a1414", "#9a1e1c", "#b02a26",
                                            "#c23a32"], contrast=0.5)
    px = img.load()
    wood = planks.load()
    for y in range(TILE):
        for x in range(TILE):
            if y >= 20:
                px[x, y] = wood[x, y]
            if y >= 26 and 5 <= x <= 26:
                px[x, y] = (34, 24, 16, 255)
    for x in range(TILE):
        px[x, 18] = (110, 22, 22, 255)
        px[x, 19] = (60, 14, 14, 255)
        px[x, 20] = (52, 34, 20, 255)
    for x in (0, 1, 2, 3, 4, 27, 28, 29, 30, 31):
        px[x, 31] = (52, 34, 20, 255)
    return img


def t_farmland(s: Sources, rng: random.Random) -> Image.Image:
    img: Image.Image = recolor(s.tile(1), ["#24150c", "#341f12", "#462c19",
                                           "#5a3a22", "#6e4a2e"],
                               contrast=0.8)
    px = img.load()
    for y in range(TILE):
        for x in range(TILE):
            if y % 8 == 0:
                px[x, y] = (26, 16, 10, 255)
            elif y % 8 == 7:
                c: Rgba = px[x, y]
                px[x, y] = (min(255, c[0] + 26), min(255, c[1] + 20),
                            min(255, c[2] + 14), 255)
    return img


def t_hay_side(s: Sources, rng: random.Random) -> Image.Image:
    # Vertical straw (sandstone's layers turned upright give the strands)
    # with two dark binding bands.
    img: Image.Image = recolor(s.tile(10).rotate(90), STRAW, contrast=1.1)
    px = img.load()
    for y in (6, 7, 8, 22, 23, 24):
        for x in range(TILE):
            dark: bool = y in (6, 22)
            px[x, y] = (84, 40, 18, 255) if dark else \
                ((128, 64, 28, 255) if (x + y) % 4 else (150, 82, 40, 255))
    return img


def t_hay_top(s: Sources, rng: random.Random) -> Image.Image:
    # Gravel's pebbles recoloured read as cut straw ends.
    return recolor(s.tile(5), STRAW, contrast=1.1)


def t_cobweb(s: Sources, rng: random.Random) -> Image.Image:
    img: Image.Image = blank()
    thread: Rgba = (226, 228, 234, 255)
    faint: Rgba = (188, 190, 198, 255)
    cx: float = 15.5
    cy: float = 15.5
    for k in range(8):
        a: float = k * math.pi / 4 + 0.12
        for r10 in range(0, 230):
            r: float = r10 / 10
            put(img, int(round(cx + math.cos(a) * r)),
                int(round(cy + math.sin(a) * r)), thread)
    for radius in (4.5, 9.0, 13.5):
        for k in range(8):
            a0: float = k * math.pi / 4 + 0.12
            a1: float = a0 + math.pi / 4
            x0: float = cx + math.cos(a0) * radius
            y0: float = cy + math.sin(a0) * radius
            x1: float = cx + math.cos(a1) * radius
            y1: float = cy + math.sin(a1) * radius
            for i in range(21):
                f: float = i / 20
                sag: float = math.sin(f * math.pi) * radius * 0.12
                mx: float = x0 + (x1 - x0) * f - math.cos(a0 + math.pi / 8) * sag
                my: float = y0 + (y1 - y0) * f - math.sin(a0 + math.pi / 8) * sag
                put(img, int(round(mx)), int(round(my)), faint)
    return img


def t_bookshelf(s: Sources, rng: random.Random) -> Image.Image:
    # Plank frame (top, middle shelf, bottom) and two rows of books.
    img: Image.Image = s.tile(19)
    px = img.load()
    covers: list[Ramp] = [["#5a1010", "#8e1c1c", "#b83030"],
                          ["#10245a", "#1c3c8e", "#3058b8"],
                          ["#14461a", "#1e6e28", "#329a3c"],
                          ["#4a2c10", "#6e4420", "#96622e"],
                          ["#3a2a4e", "#5a4278", "#7a5ea0"],
                          ["#6a5410", "#9a7c1c", "#c4a030"]]
    for top, bottom in ((3, 14), (19, 30)):
        x: int = 1
        while x < TILE - 1:
            w: int = rng.choice([2, 3, 3, 4])
            w = min(w, TILE - 1 - x)
            ramp: Ramp = rng.choice(covers)
            h: int = rng.randint(0, 2)
            for y in range(top, bottom):
                for i in range(w):
                    if y < top + h:
                        px[x + i, y] = (20, 14, 10, 255)
                        continue
                    t: float = 0.9 if i == 0 else (0.15 if i == w - 1
                                                   else 0.55)
                    if y in (top + h + 2, bottom - 3):
                        t = 0.95
                    px[x + i, y] = ramp_at(ramp, t)
            x += w
        for y in range(top, bottom):
            px[0, y] = (40, 26, 14, 255)
            px[TILE - 1, y] = (40, 26, 14, 255)
    return img


# ---------------------------------------------------------------------------
# item icons (40-76)
# ---------------------------------------------------------------------------

def outline(img: Image.Image) -> Image.Image:
    """Adds the icons' near-black 1 px outline around every opaque area."""
    out: Image.Image = img.copy()
    src = img.load()
    dst = out.load()
    for y in range(TILE):
        for x in range(TILE):
            if src[x, y][3] > 0:
                continue
            for dx, dy in ((1, 0), (-1, 0), (0, 1), (0, -1)):
                nx: int = x + dx
                ny: int = y + dy
                if 0 <= nx < TILE and 0 <= ny < TILE and src[nx, ny][3] > 0 \
                        and not is_outline(src[nx, ny]):
                    dst[x, y] = OUTLINE
                    break
    return out


def recolor_icon(img: Image.Image, ramp: Ramp,
                 head_only: bool = False, contrast: float = 1.0,
                 bias: float = 0.0) -> Image.Image:
    """Recolours an icon onto RAMP, keeping its outline.

    With HEAD_ONLY only the grey (unsaturated) pixels change: on the stone
    tools those are the head, so the brown stick handle stays wood.
    """
    def pick(x: int, y: int, c: Rgba) -> bool:
        if is_outline(c):
            return False
        if head_only:
            return saturation(c) < 0.22
        return True

    return recolor(img, ramp, mask=pick, contrast=contrast, bias=bias)


def tool(s: Sources, kind: str, ramp: Ramp) -> Image.Image:
    """A KIND (pickaxe, axe, shovel, sword) tool icon in the RAMP material."""
    source: dict[str, int] = {"pickaxe": 16, "axe": 17, "shovel": 18,
                              "sword": 19}
    return recolor_icon(s.icon(source[kind]), ramp, head_only=True)


def hoe(s: Sources, ramp: Ramp) -> Image.Image:
    """A hoe: the axe's stick, its blade cut away, and an L-shaped head.

    The axe icon's handle runs from the bottom left to the top right; its
    head sits on the upper left of the handle's top.  The head pixels and
    their outline are cleared, the handle is extended to the top right,
    and a short bar perpendicular to the handle with a blade bent down
    at its end is drawn there in the material ramp.
    """
    axe: Image.Image = s.icon(17)
    src = axe.load()
    img: Image.Image = blank()
    px = img.load()
    # 1. Keep only the stick: brown pixels.
    handle_colors: list[Rgba] = []
    for y in range(TILE):
        for x in range(TILE):
            c: Rgba = src[x, y]
            if c[3] > 0 and not is_outline(c) and saturation(c) >= 0.22:
                px[x, y] = c
                handle_colors.append(c)
    # 2. Extend the stick to the top right along its diagonal, three
    #    pixels thick, shaded like the rest of it (light, mid, dark).
    stick: list[Rgba] = sorted(set(handle_colors), key=lambda c: lum(c))
    shades: list[Rgba] = [stick[len(stick) * 3 // 4], stick[len(stick) // 2],
                          stick[len(stick) // 5]]
    for i in range(0, 15):
        bx: int = 12 + i
        by: int = 19 - i
        for k, shade in enumerate(shades):
            if px[bx - 1 + k, by][3] == 0 or i > 3:
                put(img, bx - 1 + k, by, shade)
    # 3. The head: a bar going up-left from the top of the stick (along
    #    the perpendicular) and a blade hanging down at its end.
    head: list[tuple[int, int, float]] = []
    for i in range(9):
        hx: int = 25 - i
        hy: int = 5 - 0
        for k in range(3):
            head.append((hx, hy + k - 1, 0.8 - k * 0.25))
    for i in range(5):
        for k in range(3):
            head.append((14 + k, 6 + i, 0.75 - k * 0.25 - i * 0.04))
    for x, y, t in head:
        put(img, x, y, ramp_at(ramp, t))
    return outline(img)


def pile(name: str, ramp: Ramp, sparkle: Optional[Rgba] = None,
         width: float = 11.0, height: float = 10.0) -> Image.Image:
    """A powder or crystal heap: a lumpy mound lit from the top left."""
    rng: random.Random = rng_for(name)
    img: Image.Image = blank()
    base: int = 25
    bumps: list[float] = [rng.uniform(-1.2, 1.2) for _ in range(TILE)]
    for x in range(TILE):
        f: float = (x - 16) / width
        if abs(f) >= 1:
            continue
        h: float = height * math.sqrt(1 - f * f) + bumps[x] * (1 - abs(f))
        for y in range(int(round(base - h)), base + 1):
            t: float = 0.75 - (x - 16) / (width * 2.4) \
                - (y - (base - h)) / (h * 2.5 + 1) + rng.uniform(-0.12, 0.12)
            put(img, x, y, ramp_at(ramp, t))
    if sparkle is not None:
        for _ in range(7):
            x: int = rng.randint(9, 23)
            y: int = rng.randint(base - 8, base - 1)
            if img.load()[x, y][3] > 0:
                put(img, x, y, sparkle)
    return outline(img)


def gem(ramp: Ramp) -> Image.Image:
    """A cut gem: a flat table, a crown band and a pointed pavilion."""
    img: Image.Image = blank()
    for y in range(7, 27):
        if y <= 11:
            half: float = 6 + (y - 7) * 1.6
        else:
            half = 12.4 * (26 - y) / 15.0
        for x in range(32):
            dx: float = x + 0.5 - 16
            if abs(dx) > half:
                continue
            if y <= 11:
                # crown: three bands left to right
                t: float = 0.85 if dx < -half / 3 else (
                    0.98 if dx < half / 3 else 0.6)
                if y == 7:
                    t = 0.95
            else:
                # pavilion facets meet at the bottom point
                k: float = dx / max(0.5, half)
                t = 0.62 if k < -0.35 else (0.78 if k < 0.35 else 0.3)
            put(img, x, y, ramp_at(ramp, t))
    for x in range(10, 23):
        put(img, x, 11, ramp_at(ramp, 0.45))
    put(img, 13, 8, (255, 255, 255, 255))
    put(img, 12, 9, (255, 255, 255, 255))
    put(img, 14, 9, ramp_at(ramp, 1.0))
    return outline(img)


def bowl(stew: bool) -> Image.Image:
    img: Image.Image = blank()
    cx: float = 16.0
    rim: int = 14
    for y in range(rim - 3, 27):
        for x in range(TILE):
            dx: float = (x + 0.5 - cx) / 12.5
            if y <= rim:
                inside: bool = dx * dx + ((y - rim + 0.5) / 3.2) ** 2 <= 1
                if not inside:
                    continue
                inner: bool = dx * dx * 1.2 + ((y - rim + 0.5) / 2.4) ** 2 <= 1
                if inner:
                    if stew:
                        c: Rgba = ramp_at(["#5a1e0c", "#8a3414", "#b04e1e",
                                           "#d27434"], 0.6 - dx * 0.3)
                    else:
                        c = ramp_at(WOOD, 0.2 + dx * 0.15)
                else:
                    c = ramp_at(WOOD, 0.85 - dx * 0.2)
                put(img, x, y, c)
            else:
                depth: float = (y - rim) / 12.0
                if dx * dx + depth * depth * 1.0 <= 1:
                    put(img, x, y, ramp_at(WOOD, 0.75 - dx * 0.35 - depth
                                           * 0.4))
    if stew:
        # mushroom pieces (pale and red) and a herb in the stew
        for x, y in ((9, 13), (12, 12), (17, 12), (21, 13), (14, 15)):
            put(img, x, y, (232, 214, 180, 255))
            put(img, x + 1, y, (196, 170, 130, 255))
        for x, y in ((15, 13), (19, 14), (23, 14)):
            put(img, x, y, (214, 40, 36, 255))
        put(img, 11, 15, (90, 140, 40, 255))
    return outline(img)


def i_wheat_seeds(s: Sources, rng: random.Random) -> Image.Image:
    img: Image.Image = blank()
    ramp: Ramp = ["#4a5a18", "#788c26", "#a8b444", "#d4d47a"]
    for cx, cy in ((11, 13), (19, 11), (15, 18), (22, 19), (10, 22),
                   (17, 25)):
        for dy in range(-2, 2):
            for dx in range(-1, 1):
                put(img, cx + dx, cy + dy,
                    ramp_at(ramp, 0.8 - (dx + 1) * 0.3 - (dy + 2) * 0.08))
    return outline(img)


def i_wheat(s: Sources, rng: random.Random) -> Image.Image:
    # Five stalks fanning from a tie at the bottom left, ears at the top.
    img: Image.Image = blank()
    for k, angle in enumerate((-1.25, -1.05, -0.8, -0.55, -0.35)):
        x: float = 8.0
        y: float = 26.0
        for i in range(22):
            f: float = i / 21
            ix: int = int(round(x))
            iy: int = int(round(y))
            if f < 0.62:
                put(img, ix, iy, ramp_at(STRAW, 0.45 + 0.1 * (k % 2)))
            else:
                put(img, ix, iy, ramp_at(STRAW, 0.95 if i % 2 else 0.7))
                put(img, ix + 1, iy, ramp_at(STRAW, 0.55 if i % 2 else 0.8))
                put(img, ix, iy + 1, ramp_at(STRAW, 0.6))
            x += math.cos(angle)
            y += math.sin(angle)
    for dx, dy in ((0, 0), (1, 0), (2, 0), (-1, 0), (0, 1), (1, 1), (-1, 1),
                   (0, -1), (1, -1)):
        put(img, 9 + dx, 21 + dy, (150, 40, 30, 255) if dy != 1
            else (100, 24, 18, 255))
    return outline(img)


def i_raw_lead(s: Sources, rng: random.Random) -> Image.Image:
    return recolor_icon(s.icon(2), LEAD)


def i_lead_ingot(s: Sources, rng: random.Random) -> Image.Image:
    return recolor_icon(s.icon(6), ["#2e3442", "#4a5266", "#687286",
                                    "#8c96a8", "#b4bccb"])


def i_raw_bauxite(s: Sources, rng: random.Random) -> Image.Image:
    return recolor_icon(s.icon(3), ["#3a140a", "#6e2812", "#9e401c",
                                    "#c4622c", "#e08a4a"])


def i_aluminium_ingot(s: Sources, rng: random.Random) -> Image.Image:
    return recolor_icon(s.icon(8), ["#7c8288", "#aeb4ba", "#d2d8dc",
                                    "#eef2f4", "#ffffff"], bias=0.05)


def i_sulfur(s: Sources, rng: random.Random) -> Image.Image:
    return pile("sulfur", ["#6e5c06", "#b09a10", "#e0cc22", "#f6ea52",
                           "#fffaa8"], sparkle=(255, 255, 220, 255))


def i_gunpowder(s: Sources, rng: random.Random) -> Image.Image:
    return pile("gunpowder", ["#18181a", "#2e2e32", "#46464c", "#62626a",
                              "#808088"], sparkle=(150, 150, 156, 255))


def i_ruby(s: Sources, rng: random.Random) -> Image.Image:
    return gem(RUBY)


def i_sapphire(s: Sources, rng: random.Random) -> Image.Image:
    return gem(SAPPHIRE)


def i_bronze_ingot(s: Sources, rng: random.Random) -> Image.Image:
    return recolor_icon(s.icon(7), BRONZE)


def i_steel_ingot(s: Sources, rng: random.Random) -> Image.Image:
    return recolor_icon(s.icon(6), STEEL)


def make_die(ramp: list[str]) -> Maker:
    """A reloading die (0.41): the round-nose mould's icon (253) in a steel
    of its own colour, one per calibre so the dies tell apart."""
    def make(s: Sources, rng: random.Random) -> Image.Image:
        return recolor_icon(s.icon(253), ramp)
    return make


def i_claim_stake(s: Sources, rng: random.Random) -> Image.Image:
    """A claim stake (0.43): the stick with a red pennant at its top."""
    img: Image.Image = s.icon(0)
    px = img.load()
    top: tuple[int, int] | None = None
    for y in range(TILE):
        for x in range(TILE):
            if px[x, y][3] > 0:
                top = (x, y)
                break
        if top is not None:
            break
    if top is None:
        return img
    tx, ty = top
    red: Ramp = ["#5a0c0c", "#8e1a1a", "#c0392b", "#e74c3c"]
    for row in range(7):
        for col in range(1, 9 - row):
            x: int = tx + col
            y: int = ty + 1 + row
            if 0 <= x < TILE and 0 <= y < TILE:
                put(img, x, y, ramp_at(red, 0.85 - 0.08 * row - 0.03 * col))
    return img


def i_wooden_hoe(s: Sources, rng: random.Random) -> Image.Image:
    return hoe(s, WOOD)


def i_stone_hoe(s: Sources, rng: random.Random) -> Image.Image:
    return hoe(s, STONE)


def i_iron_hoe(s: Sources, rng: random.Random) -> Image.Image:
    return hoe(s, IRON)


def make_tool(kind: str, ramp: Ramp) -> Callable[[Sources, random.Random],
                                                 Image.Image]:
    def make(s: Sources, rng: random.Random) -> Image.Image:
        return tool(s, kind, ramp)
    return make


def i_bowl(s: Sources, rng: random.Random) -> Image.Image:
    return bowl(False)


def i_mushroom_stew(s: Sources, rng: random.Random) -> Image.Image:
    return bowl(True)


def i_sugar(s: Sources, rng: random.Random) -> Image.Image:
    return pile("sugar", ["#8c94a4", "#bcc2cc", "#dde0e6", "#f2f4f6",
                          "#ffffff"], sparkle=(255, 255, 255, 255))


def i_paper(s: Sources, rng: random.Random) -> Image.Image:
    img: Image.Image = blank()
    for y in range(5, 28):
        for x in range(8, 25):
            if x - 20 > y - 5:
                continue  # the folded corner, cut off
            t: int = 0
            c: Rgba = (240, 236, 222, 255)
            if x >= 23 or y >= 26:
                c = (196, 190, 176, 255)
            elif y % 4 == 2 and 10 <= x <= 22 and y > 7:
                c = (168, 184, 208, 255)
            put(img, x, y, c)
            t += 1
    for i in range(4):
        for j in range(i + 1):
            put(img, 21 + j, 5 + i, (212, 206, 192, 255))
    return outline(img)


def i_oil_bucket(s: Sources, rng: random.Random) -> Image.Image:
    """The water bucket (icon 30) with its water turned to crude oil: the
    blue pixels mapped onto a near-black brown ramp with a green-gold
    sheen at the top, the bucket itself untouched."""
    def watery(x: int, y: int, c: Rgba) -> bool:
        h, _, sat = colorsys.rgb_to_hls(c[0] / 255.0, c[1] / 255.0,
                                        c[2] / 255.0)
        return 0.45 < h < 0.75 and sat > 0.25 and not is_outline(c)
    return recolor(s.icon(30), ["#0b0806", "#1c140d", "#2e2216", "#4a4024",
                                "#7d7a3c"], mask=watery)


def i_book(s: Sources, rng: random.Random) -> Image.Image:
    img: Image.Image = blank()
    cover: Ramp = ["#3a1e0c", "#5e3418", "#7e4a24", "#9e6434"]
    for y in range(5, 28):
        for x in range(7, 26):
            if x >= 23 and y >= 7:
                c: Rgba = (236, 230, 212, 255) if y % 2 else \
                    (212, 204, 184, 255)
                if x == 25 or y == 27:
                    c = ramp_at(cover, 0.3)
            elif x <= 9:
                c = ramp_at(cover, 0.25 if x == 9 else 0.4)
            else:
                c = ramp_at(cover, 0.75 - (x - 10) * 0.02 - (y - 5) * 0.015)
            put(img, x, y, c)
    for x in range(12, 21):
        put(img, x, 10, (214, 176, 60, 255))
        put(img, x, 13, (214, 176, 60, 255))
    return outline(img)


# ---------------------------------------------------------------------------
# what gets written
# ---------------------------------------------------------------------------

# ── decor (0.33): the materials of box-shaped lights and decorations ──


def flat_noise(rng: random.Random, ramp: Ramp, amount: float) -> Image.Image:
    """A seamless flat surface: per-pixel noise of AMOUNT about RAMP's middle."""
    img: Image.Image = blank()
    px = img.load()
    for y in range(TILE):
        for x in range(TILE):
            t: float = 0.5 + (rng.random() - 0.5) * amount
            px[x, y] = ramp_at(ramp, t)
    return img


def d_hazard(s: Sources, rng: random.Random) -> Image.Image:
    # Diagonal yellow and black bands, 8 pixels a period (divides 32, so it
    # tiles), a little grime on both.
    img: Image.Image = blank()
    px = img.load()
    for y in range(TILE):
        for x in range(TILE):
            yellow: bool = ((x + y) // 4) % 2 == 0
            v: float = 0.45 + rng.random() * 0.25
            px[x, y] = ramp_at(["#c89a10", "#f2c419", "#ffd84a"] if yellow
                               else ["#141414", "#222222", "#323232"], v)
    return img


def d_dark_steel(s: Sources, rng: random.Random) -> Image.Image:
    return recolor(s.tile(36), ["#1e252d", "#2c3540", "#3b4652", "#4d5967"])


def d_lampshade(s: Sources, rng: random.Random) -> Image.Image:
    return recolor(s.tile(35), ["#d9d2c3", "#e6e0d3", "#f0ebe1", "#f8f5ee"],
                   contrast=0.5)


def d_rubber(s: Sources, rng: random.Random) -> Image.Image:
    return flat_noise(rng, ["#111214", "#1b1d20", "#26292d"], 0.5)


def d_cone_orange(s: Sources, rng: random.Random) -> Image.Image:
    return flat_noise(rng, ["#d4520c", "#f2661a", "#ff8436"], 0.4)


def d_reflective(s: Sources, rng: random.Random) -> Image.Image:
    return flat_noise(rng, ["#d8e2ea", "#eef4f8", "#ffffff"], 0.35)


def d_led(s: Sources, rng: random.Random) -> Image.Image:
    # A bright cool-white LED face: a grid of emitters over a pale lens.
    img: Image.Image = flat_noise(rng, ["#cfe6ff", "#e4f1ff", "#f4faff"], 0.3)
    px = img.load()
    for y in range(2, TILE, 4):
        for x in range(2, TILE, 4):
            px[x, y] = (255, 255, 255, 255)
            px[x + 1, y] = (250, 253, 255, 255)
    return img


def d_aluminium(s: Sources, rng: random.Random) -> Image.Image:
    return recolor(s.tile(36), ["#8f9aa4", "#a9b4be", "#c3ccd4", "#d9e0e6"])


def d_framed_glass(s: Sources, rng: random.Random) -> Image.Image:
    # Glass with a thin steel frame round it (a pane's face).
    img: Image.Image = s.tile(34)
    px = img.load()
    for i in range(TILE):
        for (x, y) in ((i, 0), (i, TILE - 1), (0, i), (TILE - 1, i)):
            px[x, y] = (70, 80, 92, 255)
    return img


def d_cushion_blue(s: Sources, rng: random.Random) -> Image.Image:
    return recolor(s.tile(35), ["#1d4f8f", "#2763ad", "#3a7ac6", "#5193dc"],
                   contrast=0.6)


def d_cushion_teal(s: Sources, rng: random.Random) -> Image.Image:
    return recolor(s.tile(35), ["#11625f", "#18807a", "#22a096", "#3abcb0"],
                   contrast=0.6)


def d_pot(s: Sources, rng: random.Random) -> Image.Image:
    return recolor(s.tile(33), ["#6b3a22", "#86492a", "#9c5a34", "#b06c40"])


def d_dark_wood(s: Sources, rng: random.Random) -> Image.Image:
    return recolor(s.tile(19), ["#3a2414", "#4b301b", "#5e3d23", "#72502e"])


def d_bench_green(s: Sources, rng: random.Random) -> Image.Image:
    return recolor(s.tile(19), ["#1d5a34", "#257042", "#2f8750", "#3da061"])


def d_paint_blue(s: Sources, rng: random.Random) -> Image.Image:
    return recolor(s.tile(36), ["#1f4f8a", "#2a65a8", "#3a7cc4", "#5596dc"])


def d_wire(s: Sources, rng: random.Random) -> Image.Image:
    return flat_noise(rng, ["#2a2d31", "#3a3e44", "#4c5158"], 0.6)


Maker = Callable[[Sources, random.Random], Image.Image]

# (atlas index, name, maker); a sheet is 16 consecutive indices from 64.
BLOCKS: list[tuple[int, str, Maker]] = [
    (64, "spruce_planks", t_spruce_planks),
    (65, "birch_log_side", t_birch_log),
    (66, "birch_log_top", t_birch_top),
    (67, "birch_leaves", t_birch_leaves),
    (68, "birch_planks", t_birch_planks),
    (69, "acacia_log_side", t_acacia_log),
    (70, "acacia_log_top", t_acacia_top),
    (71, "acacia_leaves", t_acacia_leaves),
    (72, "acacia_planks", t_acacia_planks),
    (73, "jungle_log_side", t_jungle_log),
    (74, "jungle_log_top", t_jungle_top),
    (75, "jungle_leaves", t_jungle_leaves),
    (76, "jungle_planks", t_jungle_planks),
    (77, "granite", t_granite),
    (78, "marble", t_marble),
    (79, "basalt_side", t_basalt_side),
    (80, "basalt_top", t_basalt_top),
    (81, "mossy_cobblestone", t_mossy_cobblestone),
    (82, "cracked_stone_bricks", t_cracked_stone_bricks),
    (83, "mossy_stone_bricks", t_mossy_stone_bricks),
    (84, "red_sand", t_red_sand),
    (85, "mud", t_mud),
    (86, "moss_block", t_moss_block),
    (87, "podzol_top", t_podzol_top),
    (88, "podzol_side", t_podzol_side),
    (89, "packed_ice", t_packed_ice),
    (90, "white_terracotta", t_white_terracotta),
    (91, "orange_terracotta", t_orange_terracotta),
    (92, "red_terracotta", t_red_terracotta),
    (93, "yellow_terracotta", t_yellow_terracotta),
    (94, "brown_terracotta", t_brown_terracotta),
    (95, "magma", t_magma),
    (96, "dripstone", t_dripstone),
    (97, "lead_ore", t_lead_ore),
    (98, "bauxite_ore", t_bauxite_ore),
    (99, "sulfur_ore", t_sulfur_ore),
    (100, "ruby_ore", t_ruby_ore),
    (101, "sapphire_ore", t_sapphire_ore),
    (102, "glow_crystal", t_glow_crystal),
    (103, "tall_grass", t_tall_grass),
    (104, "fern", t_fern),
    (105, "poppy", t_poppy),
    (106, "dandelion", t_dandelion),
    (107, "bluebell", t_bluebell),
    (108, "dead_bush", t_dead_bush),
    (109, "red_mushroom", t_red_mushroom),
    (110, "brown_mushroom", t_brown_mushroom),
    (111, "sapling", t_sapling),
    (112, "sugar_cane", t_sugar_cane),
    (113, "wheat_0", t_wheat_0),
    (114, "wheat_1", t_wheat_1),
    (115, "wheat_2", t_wheat_2),
    (116, "wheat_3", t_wheat_3),
    (117, "red_mushroom_cap", t_red_mushroom_cap),
    (118, "brown_mushroom_cap", t_brown_mushroom_cap),
    (119, "mushroom_stem", t_mushroom_stem),
    (120, "bronze_block", t_bronze_block),
    (121, "bed_top", t_bed_top),
    (122, "bed_side", t_bed_side),
    (123, "farmland_top", t_farmland),
    (124, "hay_bale_side", t_hay_side),
    (125, "hay_bale_top", t_hay_top),
    (126, "cobweb", t_cobweb),
    (127, "bookshelf_side", t_bookshelf),
]

DECOR: list[tuple[int, str, Maker]] = [
    (208, "hazard_stripes", d_hazard),
    (209, "dark_steel", d_dark_steel),
    (210, "lampshade", d_lampshade),
    (211, "rubber", d_rubber),
    (212, "cone_orange", d_cone_orange),
    (213, "reflective_white", d_reflective),
    (214, "led_glow", d_led),
    (215, "aluminium", d_aluminium),
    (216, "framed_glass", d_framed_glass),
    (217, "cushion_blue", d_cushion_blue),
    (218, "cushion_teal", d_cushion_teal),
    (219, "flower_pot", d_pot),
    (220, "dark_wood", d_dark_wood),
    (221, "bench_green", d_bench_green),
    (222, "paint_blue", d_paint_blue),
    (223, "wire", d_wire),
]

ICONS: list[tuple[int, str, Maker]] = [
    (40, "wheat_seeds", i_wheat_seeds),
    (41, "wheat", i_wheat),
    (42, "raw_lead", i_raw_lead),
    (43, "lead_ingot", i_lead_ingot),
    (44, "raw_bauxite", i_raw_bauxite),
    (45, "aluminium_ingot", i_aluminium_ingot),
    (46, "sulfur", i_sulfur),
    (47, "gunpowder", i_gunpowder),
    (48, "ruby", i_ruby),
    (49, "sapphire", i_sapphire),
    (50, "bronze_ingot", i_bronze_ingot),
    (51, "steel_ingot", i_steel_ingot),
    (52, "wooden_hoe", i_wooden_hoe),
    (53, "stone_hoe", i_stone_hoe),
    (54, "iron_hoe", i_iron_hoe),
    (55, "copper_axe", make_tool("axe", COPPER)),
    (56, "copper_shovel", make_tool("shovel", COPPER)),
    (57, "copper_sword", make_tool("sword", COPPER)),
    (58, "iron_axe", make_tool("axe", IRON)),
    (59, "iron_shovel", make_tool("shovel", IRON)),
    (60, "bronze_pickaxe", make_tool("pickaxe", BRONZE)),
    (61, "bronze_axe", make_tool("axe", BRONZE)),
    (62, "bronze_shovel", make_tool("shovel", BRONZE)),
    (63, "bronze_sword", make_tool("sword", BRONZE)),
    (64, "steel_pickaxe", make_tool("pickaxe", STEEL)),
    (65, "steel_axe", make_tool("axe", STEEL)),
    (66, "steel_shovel", make_tool("shovel", STEEL)),
    (67, "steel_sword", make_tool("sword", STEEL)),
    (68, "golden_pickaxe", make_tool("pickaxe", GOLD)),
    (69, "golden_sword", make_tool("sword", GOLD)),
    (70, "ruby_sword", make_tool("sword", RUBY)),
    (71, "sapphire_pickaxe", make_tool("pickaxe", SAPPHIRE)),
    (72, "bowl", i_bowl),
    (73, "mushroom_stew", i_mushroom_stew),
    (74, "sugar", i_sugar),
    (75, "paper", i_paper),
    (76, "book", i_book),
    (77, "oil_bucket", i_oil_bucket),
    # 0.41: the reloading dies, one steel per calibre
    (260, "die_38", make_die(["#1c2430", "#2f3d52", "#4a6080", "#7290b8", "#a8c4e4"])),
    (261, "die_9mm", make_die(["#1c2c20", "#2e4a36", "#48704f", "#6e9c74", "#a4cca8"])),
    (262, "die_44", make_die(["#30201a", "#4e3426", "#76503a", "#a07658", "#cca88a"])),
    (263, "die_30", make_die(["#2c1c30", "#48304e", "#6c4a76", "#9670a0", "#c4a4cc"])),
    (264, "die_12g", make_die(["#30281a", "#504226", "#7a6638", "#a89052", "#d4c088"])),
    (265, "die_50", make_die(["#301a1a", "#502828", "#783c3c", "#a45a5a", "#d08c8c"])),
    # 0.43: the claim stake
    (298, "claim_stake", i_claim_stake),
]


# ---------------------------------------------------------------------------
# 0.42: the farm's crops, cutout crosses (sheet "crops" 256-271 and the
# first half of sheet "farm", 272-279), each in four stages
# ---------------------------------------------------------------------------

LEAF: Ramp = ["#1f4a17", "#2f6a24", "#4a8f2c", "#6fb23e", "#98cf62"]


def blob(img: Image.Image, cx: float, cy: float, r: float, ramp: Ramp,
         rng: random.Random, light: float = 0.6) -> None:
    """A round clump (a leaf mass, a boll, a fruit), lit from the top left."""
    for y in range(int(cy - r - 1), int(cy + r + 2)):
        for x in range(int(cx - r - 1), int(cx + r + 2)):
            d: float = math.hypot(x - cx, y - cy)
            if d <= r + rng.uniform(-0.4, 0.3) and 0 <= x < TILE and 0 <= y < TILE:
                t: float = light + 0.35 * ((cx - x) + (cy - y)) / max(r, 1.0) * 0.5
                put(img, x, y, ramp_at(ramp, min(0.98, max(0.05, t))))


def corn(stage: int, rng: random.Random) -> Image.Image:
    """Corn: three stout stalks with wide leaves; ripe, tassels and yellow cobs."""
    img: Image.Image = blank()
    h: int = [6, 15, 25, 30][stage]
    for x0 in (6.0, 15.5, 25.0):
        hh: int = max(3, h - rng.randint(0, 3))
        blade(img, x0, hh, rng.uniform(-0.03, 0.03), STEM if stage < 3 else
              ["#4a5a14", "#6e7e22", "#93a236", "#b8c45a"], width=2)
        for k in range(stage + 1):
            ly: int = TILE - 2 - (k + 1) * max(2, hh // (stage + 2))
            side: int = 1 if k % 2 else -1
            for j in range(1, 5 + stage):
                put(img, int(x0) + side * j, ly + j // 3, ramp_at(LEAF, 0.35 + 0.08 * (j % 3)))
        if stage == 3:
            top: int = TILE - hh
            for j in range(3):
                put(img, int(x0) + j - 1, top - 1 - (j % 2), ramp_at(STRAW, 0.8))
            cy: int = TILE - hh // 2
            for j in range(6):
                put(img, int(x0) + 2, cy + j, ramp_at(STRAW, 0.95 if j % 2 else 0.75))
                put(img, int(x0) + 3, cy + j, ramp_at(STRAW, 0.6))
    return img


def rapeseed(stage: int, rng: random.Random) -> Image.Image:
    """Rapeseed: branching green stems; ripe, crowded with yellow flowers."""
    img: Image.Image = blank()
    h: int = [5, 12, 20, 25][stage]
    for i in range(7):
        x0: float = 3 + i * 4.3 + rng.uniform(-0.8, 0.8)
        hh: int = max(3, h - rng.randint(0, 4))
        blade(img, x0, hh, rng.uniform(-0.08, 0.08), STEM)
        if stage >= 2:
            ramp: Ramp = ["#8a7a10", "#c8b41c", "#f1d43a", "#fff07a"] if stage == 3 else LEAF
            blob(img, x0 + 0.5, TILE - hh, 1.6 + stage * 0.4, ramp, rng)
    return img


def cotton(stage: int, rng: random.Random) -> Image.Image:
    """Cotton: a leafy shrub; green bolls, then white fluffy ones."""
    img: Image.Image = blank()
    h: int = [5, 12, 18, 22][stage]
    for i in range(5):
        x0: float = 5 + i * 5.5 + rng.uniform(-1, 1)
        hh: int = max(3, h - rng.randint(0, 4))
        blade(img, x0, hh, rng.uniform(-0.1, 0.1), WOOD if stage == 3 else STEM)
        if stage >= 1:
            blob(img, x0 + rng.uniform(-2, 2), TILE - hh + 3, 2.0 + stage * 0.3, LEAF, rng, 0.5)
        if stage == 2:
            blob(img, x0, TILE - hh, 1.5, ["#3a5a1a", "#5a8a2a", "#7ab03e", "#a0d060"], rng)
        if stage == 3:
            blob(img, x0, TILE - hh, 2.6, ["#b8b8b0", "#d8d8d0", "#eeeeea", "#ffffff"], rng, 0.7)
    return img


def potato(stage: int, rng: random.Random) -> Image.Image:
    """Potatoes: low leafy clumps; ripe, a little yellow, with white flowers."""
    img: Image.Image = blank()
    h: int = [4, 8, 12, 13][stage]
    ramp: Ramp = LEAF if stage < 3 else ["#4a5a1a", "#6a7e26", "#8ea23a", "#b2c05a"]
    for i in range(4):
        cx: float = 5 + i * 7.3 + rng.uniform(-1, 1)
        blade(img, cx, h // 2 + 1, 0.0, STEM)
        blob(img, cx, TILE - h, 2.0 + stage * 0.9, ramp, rng, 0.5)
        if stage == 3:
            put(img, int(cx), TILE - h - 3, ramp_at(["#c8c8d8", "#f0f0ff"], 0.8))
            put(img, int(cx) + 1, TILE - h - 3, ramp_at(["#c8a020", "#f0d040"], 0.8))
    return img


def berry_bush(stage: int, rng: random.Random) -> Image.Image:
    """A berry bush: a growing round bush; ripe, dotted with dark red berries."""
    img: Image.Image = blank()
    r: float = [4.0, 7.5, 10.5, 11.0][stage]
    blob(img, 16, TILE - r - 1, r, LEAF, rng, 0.5)
    blob(img, 10, TILE - r * 0.8, r * 0.6, LEAF, rng, 0.45)
    blob(img, 22, TILE - r * 0.8, r * 0.6, LEAF, rng, 0.45)
    if stage == 3:
        for _ in range(14):
            x: int = int(16 + rng.uniform(-r, r))
            y: int = int(TILE - r - 1 + rng.uniform(-r * 0.8, r * 0.8))
            put(img, x, y, ramp_at(["#4a0a1a", "#8e2a4a"], 0.9))
            put(img, x + 1, y, ramp_at(["#4a0a1a", "#8e2a4a"], 0.4))
    return img


def pumpkin(stage: int, rng: random.Random) -> Image.Image:
    """A pumpkin vine: leaves low over the ground; a green, then orange pumpkin."""
    img: Image.Image = blank()
    for i in range(3 + stage):
        cx: float = 4 + i * (24.0 / (2 + stage)) + rng.uniform(-1, 1)
        blob(img, cx, TILE - 3 - (i % 2) * 2, 2.0 + stage * 0.6, LEAF, rng, 0.45)
    if stage >= 2:
        ramp: Ramp = (["#2a4a12", "#3a6a1a", "#5a8a2a", "#7aae3e"] if stage == 2
                      else ["#7a3a08", "#b85a12", "#e07a1e", "#f5a04a"])
        r: float = 4.0 if stage == 2 else 6.5
        blob(img, 16, TILE - r - 1, r, ramp, rng, 0.55)
        for y in range(int(TILE - 2 * r - 1), TILE - 1):
            if rng.random() < 0.8:
                put(img, 16, y, ramp_at(ramp, 0.25))
        put(img, 16, int(TILE - 2 * r - 2), ramp_at(STEM, 0.5))
    return img


def crop_maker(draw, stage: int) -> Maker:
    def make(s: Sources, rng: random.Random) -> Image.Image:
        return draw(stage, rng)
    return make


# (atlas index, sheet, tile in sheet, name, maker)
CROPS: list[tuple[int, str, int, str, Maker]] = (
    [(256 + i, "crops", i, f"corn_{i}", crop_maker(corn, i)) for i in range(4)]
    + [(260 + i, "crops", 4 + i, f"rapeseed_{i}", crop_maker(rapeseed, i)) for i in range(4)]
    + [(264 + i, "crops", 8 + i, f"cotton_{i}", crop_maker(cotton, i)) for i in range(4)]
    + [(268 + i, "crops", 12 + i, f"potato_{i}", crop_maker(potato, i)) for i in range(4)]
    + [(272 + i, "farm", i, f"berry_bush_{i}", crop_maker(berry_bush, i)) for i in range(4)]
    + [(276 + i, "farm", 4 + i, f"pumpkin_{i}", crop_maker(pumpkin, i)) for i in range(4)]
)


def check_cross(name: str, img: Image.Image) -> None:
    """CROSS tiles must be alpha 0 or 255 and stand on the bottom row."""
    alphas: set[int] = {img.load()[x, y][3] for x in range(TILE)
                        for y in range(TILE)}
    if not alphas <= {0, 255}:
        raise SystemExit(f"{name}: partial alpha in a cutout tile")


# the job board (0.78): sheet "boards", tiles 576-591; what is not used yet
# is its back, so a wrong index is seen as a plain board
def job_board(s: Sources, rng: random.Random, notes: bool) -> Image.Image:
    wood: Image.Image = s.tile(19)
    if not notes:
        return wood
    px = wood.load()
    for y in range(3, 29):
        for x in range(2, 30):
            shade: int = rng.randint(-9, 9)
            px[x, y] = (168 + shade, 122 + shade, 74 + shade, 255)
    papers: list[tuple[int, int, int, int, tuple[int, int, int]]] = [
        (4, 5, 8, 10, (240, 232, 208)), (14, 4, 7, 8, (222, 214, 190)),
        (23, 6, 6, 9, (236, 222, 150)), (4, 17, 7, 9, (214, 226, 230)),
        (13, 14, 9, 12, (244, 238, 220)), (23, 18, 6, 8, (232, 208, 196))]
    for left, top, w, h, (r, g, b) in papers:
        for y in range(top, top + h):
            for x in range(left, left + w):
                edge: bool = y == top + h - 1 or x == left + w - 1
                line: bool = (y - top) % 2 == 1 and 2 <= y - top < h - 1 and 1 <= x - left < w - 1 - rng.randint(0, 1)
                k: float = 0.72 if edge else 0.55 if line else 1.0
                px[x, y] = (int(r * k), int(g * k), int(b * k), 255)
        px[left + w // 2, top] = (188, 44, 36, 255)
    return wood


def portal_frame(s: "Sources", rng: random.Random) -> Image.Image:
    """The portal frame's block (0.97): four dark stones of the generated
    arch, a glowing rune in each, embers in the joints.  The arch itself was
    the tile until then, with the grey chequers that stand for "transparent"
    painted round it, on every face of every block."""
    img: Image.Image = Image.new("RGBA", (TILE, TILE), (26, 16, 20, 255))
    px = img.load()
    stones: list[tuple[int, int, int]] = [(54, 40, 46), (47, 34, 41), (60, 44, 48), (50, 37, 44)]
    glow: list[tuple[int, int, int]] = [(255, 176, 74), (235, 112, 36), (150, 60, 26)]
    runes: list[list[str]] = [
        ["#..#", "#.##", "##.#", "#..#", "#..#"],
        [".#..", "###.", "#.#.", ".#.#", ".###"],
        ["#.#.", "#.#.", ".#..", ".#..", "###."],
        ["#...", "##..", "#.#.", "##.#", "#..."]]
    for k in range(4):
        left: int = (k % 2) * 16
        top: int = (k // 2) * 16
        base: tuple[int, int, int] = stones[k]
        for y in range(1, 15):
            for x in range(1, 15):
                f: float = 1.0 + rng.uniform(-0.1, 0.1)
                f *= 1.28 if y == 1 or x == 1 else 0.7 if y == 14 or x == 14 else 1.0
                px[left + x, top + y] = (int(base[0] * f), int(base[1] * f), int(base[2] * f), 255)
        for y, row in enumerate(runes[k]):
            for x, c in enumerate(row):
                if c != "#":
                    continue
                for dot in range(4):
                    bright: tuple[int, int, int] = glow[0] if dot < 2 else glow[1]
                    px[left + 4 + x * 2 + dot % 2, top + 3 + y * 2 + dot // 2] = (*bright, 255)
    # embers in the joints, the same on opposite edges so that blocks join
    for n in range(TILE):
        if rng.random() < 0.3:
            c = glow[1] if rng.random() < 0.15 else (92, 40, 24)
            for q in (0, 15, 16, 31):
                px[n, q] = (*c, 255)
                px[q, n] = (*c, 255)
    return img


def main() -> int:
    here: str = os.path.dirname(os.path.abspath(__file__))
    p: argparse.ArgumentParser = argparse.ArgumentParser(
        description="Derive librecraft's extra block tiles (atlas 64-127, "
                    "sheets nature, stone, plants, crafted) and item icons "
                    "(40-76) from the generated art under assets/src, "
                    "deterministically and without any generation service.",
        epilog="examples:\n"
               "  tools/craft-derive-textures.py\n"
               "  tools/craft-derive-textures.py ~/source/projects/librecraft\n"
               "  tools/craft-derive-textures.py --list\n"
               "  tools/craft-derive-textures.py && tools/craft-pack-atlas.sh",
        formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("root", nargs="?", default=os.path.dirname(here),
                   help="source tree (default: the directory above this "
                        "script)")
    p.add_argument("--list", action="store_true",
                   help="print what would be written and exit")
    p.add_argument("--license", action="store_true",
                   help="print the license and exit")
    args: argparse.Namespace = p.parse_args()
    if args.license:
        print(LICENSE)
        return 0

    if args.list:
        for index, name, _ in BLOCKS:
            print(f"block {index:3d} {NEW_SHEETS[(index - 64) // 16]}"
                  f"/tile_{index % 16}.png {name}")
        for index, name, _ in DECOR:
            print(f"block {index:3d} decor/tile_{index - DECOR_FIRST}.png {name}")
        for index, sheet, tile, name, _ in CROPS:
            print(f"block {index:3d} {sheet}/tile_{tile}.png {name}")
        for index, name, _ in ICONS:
            print(f"icon  {index:3d} frame_{index}.png {name}")
        return 0

    src: Sources = Sources(args.root)
    cross: set[str] = {"tall_grass", "fern", "poppy", "dandelion", "bluebell",
                       "dead_bush", "red_mushroom", "brown_mushroom",
                       "sapling", "sugar_cane", "wheat_0", "wheat_1",
                       "wheat_2", "wheat_3", "cobweb"}
    for index, name, make in BLOCKS:
        img: Image.Image = make(src, rng_for(name))
        if name in cross:
            check_cross(name, img)
        sheet: str = NEW_SHEETS[(index - 64) // 16]
        folder: str = os.path.join(args.root, "assets", "src", "blocks", sheet)
        os.makedirs(folder, exist_ok=True)
        img.save(os.path.join(folder, f"tile_{index % 16}.png"))
    for index, name, make in DECOR:
        img = make(src, rng_for(name))
        folder = os.path.join(args.root, "assets", "src", "blocks", "decor")
        os.makedirs(folder, exist_ok=True)
        img.save(os.path.join(folder, f"tile_{index - DECOR_FIRST}.png"))
    folder = os.path.join(args.root, "assets", "src", "blocks", "boards")
    os.makedirs(folder, exist_ok=True)
    for tile in range(16):
        job_board(src, rng_for("job_board"), tile == 0).save(os.path.join(folder, f"tile_{tile}.png"))
    portal_frame(src, rng_for("portal_frame")).save(os.path.join(args.root, "assets", "src", "blocks", "power_d", "tile_12.png"))
    for index, sheet, tile, name, make in CROPS:
        img = make(src, rng_for(name))
        check_cross(name, img)
        folder = os.path.join(args.root, "assets", "src", "blocks", sheet)
        os.makedirs(folder, exist_ok=True)
        img.save(os.path.join(folder, f"tile_{tile}.png"))
    for index, name, make in ICONS:
        img = make(src, rng_for(name))
        img.save(os.path.join(args.root, "assets", "src", "items",
                              f"frame_{index}.png"))
    print(f"derived {len(BLOCKS) + len(DECOR) + len(CROPS)} block tiles and {len(ICONS)} item icons",
          file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
