#!/usr/bin/env python3
"""Render the R1 (480x800) multi-boot frames.

The menu carries no text at all: every row is the system's own mark, and the
countdown is a bar the on-device program draws itself (see bootmenu.c). That is
what keeps one image valid for every language -- there is nothing to translate.

Marks are supplied from outside the repository (they belong to their projects):

    BOOTMENU_ASSETS=<dir> ./gen_bootmenu.py <outdir>

    <dir>/hiby.png       HiBy icon
    <dir>/compas.png     CompasOS wordmark
    <dir>/sonix.png      SonixOS icon
    <dir>/rockbox.png    Rockbox wordmark
    <dir>/gabagool.png   gabagoolOS wordmark
    <dir>/shelf.png      Shelf wordmark
"""
import os
import sys

from PIL import Image, ImageDraw

W, H = 480, 800
ASSETS = os.environ.get(
    "BOOTMENU_ASSETS",
    os.path.join(os.path.dirname(os.path.abspath(__file__)), "assets"),
)
OUT = sys.argv[1] if len(sys.argv) > 1 else "."

BG = (12, 14, 18)
SEL_FILL = (36, 58, 92)
SEL_EDGE = (124, 176, 236)
ROW_FILL = (22, 25, 31)
ROW_EDGE = (44, 48, 56)
ACCENT = (86, 170, 230)

# (asset, height) -- icons keep a square look, wordmarks stay thin.
ROWS = [
    ("hiby.png", 64),
    ("compas.png", 34),
    ("sonix.png", 64),
    ("rockbox.png", 32),
    ("gabagool.png", 34),
    ("shelf.png", 34),
]

MARGIN = 26
ROW_H = 100
ROW_GAP = 10
TOP = 70
RADIUS = 12


def fit(img, height):
    scale = height / img.height
    return img.resize((max(1, int(img.width * scale)), height), Image.LANCZOS)


def frame(selected):
    img = Image.new("RGB", (W, H), BG)
    d = ImageDraw.Draw(img)

    for i, (asset, height) in enumerate(ROWS):
        y = TOP + i * (ROW_H + ROW_GAP)
        active = i == selected
        d.rounded_rectangle(
            [MARGIN, y, W - MARGIN, y + ROW_H],
            radius=RADIUS,
            fill=SEL_FILL if active else ROW_FILL,
            outline=SEL_EDGE if active else ROW_EDGE,
            width=2,
        )
        art = Image.open(os.path.join(ASSETS, asset)).convert("RGBA")
        art = fit(art, height)
        img.paste(art, ((W - art.width) // 2, y + (ROW_H - art.height) // 2), art)

        # A short accent bar on the selected row, so the choice reads at a glance
        # even when the mark happens to be mostly dark.
        if active:
            d.rounded_rectangle([MARGIN + 8, y + ROW_H // 2 - 16,
                                 MARGIN + 12, y + ROW_H // 2 + 16],
                                radius=2, fill=ACCENT)
    return img


def main():
    for i in range(len(ROWS)):
        path = os.path.join(OUT, f"bootmenu_{i}.raw")
        with open(path, "wb") as f:
            f.write(frame(i).tobytes())
        print(path, f"{W}x{H} RGB24")
    print("rows:", len(ROWS), "(no text, no countdown art)")


if __name__ == "__main__":
    main()
