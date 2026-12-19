#!/usr/bin/env python3
# craft-glb-texture.py - shrink the images embedded in a GLB model
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Meshy embeds 2048 px textures; a block-sized model needs far less.  Every
# image in the binary chunk is passed through ImageMagick 7 (`magick`,
# resized to fit SIZE x SIZE, never enlarged) and the buffer views are
# rebuilt around the new bytes; meshes, materials and everything else are
# copied unchanged.  Standard library plus the magick command.

import argparse
import json
import struct
import subprocess
import sys

LICENSE: str = """craft-glb-texture.py is part of librecraft.
Copyright (C) 2026 Zach Podbielniak
License: GNU AGPL version 3 or later <https://www.gnu.org/licenses/agpl.html>.
This is free software: you are free to change and redistribute it.
There is NO WARRANTY, to the extent permitted by law."""

GLB_MAGIC: int = 0x46546C67
CHUNK_JSON: int = 0x4E4F534A
CHUNK_BIN: int = 0x004E4942


def shrink(src: str, dst: str, size: int) -> None:
    data: bytes = open(src, "rb").read()
    magic, _version, length = struct.unpack_from("<III", data, 0)
    if magic != GLB_MAGIC:
        raise SystemExit(f"{src}: not a GLB file")
    off: int = 12
    chunks: list = []
    while off < length:
        clen, ctype = struct.unpack_from("<II", data, off)
        chunks.append((ctype, data[off + 8:off + 8 + clen]))
        off += 8 + clen
    doc: dict = json.loads(chunks[0][1])
    binc: bytes = chunks[1][1]
    views: list = doc["bufferViews"]
    pieces: list = [binc[v.get("byteOffset", 0):v.get("byteOffset", 0) + v["byteLength"]] for v in views]
    for img in doc.get("images", []):
        if "bufferView" not in img:
            continue
        fmt: str = "png" if "png" in img.get("mimeType", "image/png") else "jpg"
        pieces[img["bufferView"]] = subprocess.run(
            ["magick", fmt + ":-", "-resize", f"{size}x{size}>", fmt + ":-"],
            input=pieces[img["bufferView"]], capture_output=True, check=True).stdout
    newbin: bytes = b""
    for i, v in enumerate(views):
        newbin += b"\0" * (-len(newbin) % 4)
        v["byteOffset"] = len(newbin)
        v["byteLength"] = len(pieces[i])
        newbin += pieces[i]
    newbin += b"\0" * (-len(newbin) % 4)
    doc["buffers"][0]["byteLength"] = len(newbin)
    js: bytes = json.dumps(doc, separators=(",", ":")).encode()
    js += b" " * (-len(js) % 4)
    total: int = 12 + 8 + len(js) + 8 + len(newbin)
    with open(dst, "wb") as o:
        o.write(struct.pack("<III", GLB_MAGIC, 2, total))
        o.write(struct.pack("<II", len(js), CHUNK_JSON) + js)
        o.write(struct.pack("<II", len(newbin), CHUNK_BIN) + newbin)


def main() -> int:
    p: argparse.ArgumentParser = argparse.ArgumentParser(
        description="Resize every image embedded in a GLB model.",
        epilog="examples:\n"
               "  craft-glb-texture.py model.glb data/models/pumpjack.glb\n"
               "  craft-glb-texture.py --size 256 big.glb small.glb",
        formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("input", nargs="?", help="GLB to read")
    p.add_argument("output", nargs="?", help="GLB to write")
    p.add_argument("--size", type=int, default=512, help="largest image side in pixels (default 512)")
    p.add_argument("--license", action="store_true", help="print the license and exit")
    args: argparse.Namespace = p.parse_args()
    if args.license:
        print(LICENSE)
        return 0
    if args.input is None or args.output is None:
        p.error("input and output are required")
    shrink(args.input, args.output, args.size)
    return 0


if __name__ == "__main__":
    sys.exit(main())
