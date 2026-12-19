#!/usr/bin/env python3
# craft-loop-crossfade.py - make a 16-bit WAV clip loop without a click
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# The clip's last FADE seconds are mixed into its first FADE seconds
# (fading in under the tail fading out) and then cut off, so playing the
# result end to start is continuous.  Used for the machine hums under
# data/sounds (see assets/manifest.yaml).  Standard library only.

import argparse
import array
import sys
import wave

LICENSE: str = """craft-loop-crossfade.py is part of librecraft.
Copyright (C) 2026 Zach Podbielniak
License: GNU AGPL version 3 or later <https://www.gnu.org/licenses/agpl.html>.
This is free software: you are free to change and redistribute it.
There is NO WARRANTY, to the extent permitted by law."""


def crossfade(src: str, dst: str, fade_s: float) -> None:
    with wave.open(src, "rb") as w:
        if w.getsampwidth() != 2:
            raise SystemExit(f"{src}: only 16-bit PCM is supported")
        ch: int = w.getnchannels()
        rate: int = w.getframerate()
        a: array.array = array.array("h", w.readframes(w.getnframes()))
    n: int = len(a) // ch
    f: int = int(fade_s * rate)
    if f <= 0 or 2 * f > n:
        raise SystemExit(f"{src}: the fade must be shorter than half the clip")
    out: array.array = array.array("h", a[:(n - f) * ch])
    for i in range(f):
        t: float = i / f
        for c in range(ch):
            v: float = a[i * ch + c] * t + a[(n - f + i) * ch + c] * (1.0 - t)
            out[i * ch + c] = max(-32768, min(32767, int(v)))
    with wave.open(dst, "wb") as o:
        o.setnchannels(ch)
        o.setsampwidth(2)
        o.setframerate(rate)
        o.writeframes(out.tobytes())


def main() -> int:
    p: argparse.ArgumentParser = argparse.ArgumentParser(
        description="Crossfade a WAV clip's end into its start so it loops seamlessly.",
        epilog="examples:\n"
               "  craft-loop-crossfade.py hum.wav hum-loop.wav\n"
               "  craft-loop-crossfade.py --fade 0.25 fire.wav fire-loop.wav",
        formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("input", nargs="?", help="16-bit PCM WAV to read")
    p.add_argument("output", nargs="?", help="WAV to write")
    p.add_argument("--fade", type=float, default=0.4, help="crossfade length in seconds (default 0.4)")
    p.add_argument("--license", action="store_true", help="print the license and exit")
    args: argparse.Namespace = p.parse_args()
    if args.license:
        print(LICENSE)
        return 0
    if args.input is None or args.output is None:
        p.error("input and output are required")
    crossfade(args.input, args.output, args.fade)
    return 0


if __name__ == "__main__":
    sys.exit(main())
