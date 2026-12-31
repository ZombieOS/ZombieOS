#!/usr/bin/env python3
"""Rebuild ascii.a4 from Inter 4 Regular using Pillow and FreeType."""
import argparse
from pathlib import Path
import struct

from PIL import ImageFont


def make_atlas(font_path):
    metrics = bytearray()
    alpha = bytearray()
    for size in range(12, 33):
        face = ImageFont.truetype(str(font_path), size)
        baseline = round(size * 0.84)
        for code in range(32, 127):
            char = chr(code)
            mask, (left, top) = face.getmask2(char, mode="L", anchor="ls")
            width, height = mask.size
            advance = round(face.getlength(char) * 64)
            metrics += struct.pack("<IHBBbb", len(alpha), advance,
                                   width, height, left, top + baseline)
            values = [(v * 15 + 127) // 255 for v in mask]
            if len(values) % 2:
                values.append(0)
            alpha.extend((values[i] << 4) | values[i + 1] for i in range(0, len(values), 2))
    return metrics + alpha


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("inter_regular_ttf", type=Path)
    parser.add_argument("output", nargs="?", type=Path,
                        default=Path(__file__).with_name("ascii.a4"))
    args = parser.parse_args()
    args.output.write_bytes(make_atlas(args.inter_regular_ttf))
