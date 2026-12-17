#!/usr/bin/env python3
"""Writes tests/data/*.jpg and *.ref: JPEGs in several layouts and what Pillow decodes them to (full-resolution
Y, Cb, Cr, interleaved per pixel), for tests/test_mjpeg.c. Needs Pillow."""

import os, sys
from PIL import Image
import math

out = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "tests", "data")
os.makedirs(out, exist_ok=True)


def picture(w, h):
    im = Image.new("RGB", (w, h))
    px = im.load()
    for y in range(h):
        for x in range(w):
            px[x, y] = (
                int(127 + 120 * math.sin(x / 9.0)),
                int(127 + 120 * math.sin(y / 7.0 + 1)),
                int(255 * x / max(1, w - 1)),
            )
    return im


cases = [
    ("c420", 64, 48, dict(subsampling=2)),
    ("c422", 64, 48, dict(subsampling=1)),
    ("c444", 64, 48, dict(subsampling=0)),
    ("odd420", 50, 34, dict(subsampling=2)),
    ("gray", 40, 24, None),
    ("rst422", 64, 48, dict(subsampling=1, restart_marker_blocks=3)),
]
for name, w, h, opt in cases:
    im = picture(w, h)
    if opt is None:
        im = im.convert("L")
        im.save(os.path.join(out, name + ".jpg"), quality=90)
    else:
        im.save(os.path.join(out, name + ".jpg"), quality=90, **opt)
    d = Image.open(os.path.join(out, name + ".jpg"))
    d.draft("YCbCr", d.size)
    if d.mode == "L":
        planes = [list(d.getdata())] * 1
        data = bytes(p for p in planes[0])
    else:
        d = d.convert("RGB") if d.mode != "YCbCr" else d
        data = bytes(v for px in d.getdata() for v in px)
    open(os.path.join(out, name + ".ref"), "wb").write(data)
    print(name, w, h, d.mode, len(data))
