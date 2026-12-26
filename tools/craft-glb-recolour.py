#!/usr/bin/env python3
# craft-glb-recolour.py: a model in other colours (0.97)
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Turns one range of hues in a GLB's textures into another, so one figure
# can wear several uniforms: the village guard is the survivor in blue.
# Meshes, rig and animation stay as they are.  Needs Pillow and numpy.

import argparse
import io
import json
import struct
import sys

import numpy
from PIL import Image

LICENSE: str = "AGPL-3.0-or-later: https://www.gnu.org/licenses/agpl-3.0.html"
EXAMPLE: str = """example:
  craft-glb-recolour.py data/models/survivor.glb data/models/village_guard.glb --hue 0 --spread 16 --to 216
"""


def recolour(data: bytes, mime: str, hue: float, spread: float, to: float, least: float) -> bytes:
    """One texture with the pixels within @spread degrees of @hue, and more saturated than @least, turned to @to."""
    image: Image.Image = Image.open(io.BytesIO(data)).convert("RGB")
    hsv: numpy.ndarray = numpy.asarray(image.convert("HSV")).copy()
    degrees: numpy.ndarray = hsv[..., 0].astype(numpy.float32) * 360.0 / 255.0
    off: numpy.ndarray = numpy.abs((degrees - hue + 180.0) % 360.0 - 180.0)
    mask: numpy.ndarray = (off <= spread) & (hsv[..., 1] >= least * 255.0)
    out: io.BytesIO = io.BytesIO()

    hsv[..., 0][mask] = int(round(to * 255.0 / 360.0)) % 256
    result: Image.Image = Image.fromarray(hsv, "HSV").convert("RGB")
    if mime == "image/png":
        result.save(out, "PNG")
    else:
        result.save(out, "JPEG", quality=90)
    return out.getvalue()


def main() -> int:
    parser: argparse.ArgumentParser = argparse.ArgumentParser(
        description="A model in other colours: turns one range of hues in a GLB's textures into another.",
        epilog=EXAMPLE, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("source", nargs="?", help="the model")
    parser.add_argument("result", nargs="?", help="where the recoloured one goes")
    parser.add_argument("--hue", type=float, default=0.0, help="the hue to change, degrees (0: red)")
    parser.add_argument("--spread", type=float, default=16.0, help="degrees to either side of it (16)")
    parser.add_argument("--to", type=float, default=216.0, help="the new hue (216: blue)")
    parser.add_argument("--least", type=float, default=0.6, help="leave what is less saturated, such as skin (0.6)")
    parser.add_argument("--license", action="store_true", help="print the license")
    args: argparse.Namespace = parser.parse_args()

    if args.license:
        print(LICENSE)
        return 0
    if args.source is None or args.result is None:
        parser.print_usage(sys.stderr)
        return 2
    with open(args.source, "rb") as f:
        raw: bytes = f.read()
    if raw[:4] != b"glTF":
        print(f"{args.source}: not a GLB", file=sys.stderr)
        return 1
    length: int = struct.unpack("<I", raw[12:16])[0]
    doc: dict = json.loads(raw[20:20 + length])
    body: bytes = raw[20 + length + 8:]
    images: dict[int, str] = {i["bufferView"]: i.get("mimeType", "image/jpeg") for i in doc.get("images", [])}
    packed: bytearray = bytearray()

    # every view again, each on a multiple of four, the textures changed
    for number, view in enumerate(doc["bufferViews"]):
        start: int = view.get("byteOffset", 0)
        data: bytes = bytes(body[start:start + view["byteLength"]])
        if number in images:
            data = recolour(data, images[number], args.hue, args.spread, args.to, args.least)
        packed += b"\0" * (-len(packed) % 4)
        view["byteOffset"] = len(packed)
        view["byteLength"] = len(data)
        packed += data
    packed += b"\0" * (-len(packed) % 4)
    doc["buffers"][0]["byteLength"] = len(packed)
    head: bytes = json.dumps(doc, separators=(",", ":")).encode()
    head += b" " * (-len(head) % 4)
    with open(args.result, "wb") as f:
        f.write(struct.pack("<4sII", b"glTF", 2, 12 + 8 + len(head) + 8 + len(packed)))
        f.write(struct.pack("<I4s", len(head), b"JSON") + head)
        f.write(struct.pack("<I4s", len(packed), b"BIN\0") + bytes(packed))
    return 0


if __name__ == "__main__":
    sys.exit(main())
