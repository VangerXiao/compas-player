#!/usr/bin/env python3
"""Render the R1 (480x800) multi-boot row assets.

The menu carries no text at all: every row is the system's own mark, and the
countdown is a bar the on-device program draws itself (see bootmenu.c). That is
what keeps one image valid for every language -- there is nothing to translate.

Only installed targets are drawn at runtime, so the renderer produces one
normal and one selected strip per target instead of full-screen frames:

    row_<id>_normal.raw    row_<id>_selected.raw

The strips are 480 x 101 RGB24 (ROW_H + 1 keeps the rounded bottom border) and
bootmenu.c composes the visible rows vertically, centred in the menu area.

Marks are supplied from outside the repository (they belong to their projects):

    BOOTMENU_ASSETS=<dir> ./gen_bootmenu.py <outdir>

    <dir>/hiby.png       HiBy icon
    <dir>/compas.png     CompasOS wordmark
    <dir>/sonix.png      SonixOS icon
    <dir>/rockbox.png    Rockbox wordmark
    <dir>/gabagool.png   gabagoolOS wordmark
    <dir>/ariaos.png     Shelf / AriaOS wordmark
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

# (target id, asset, height) -- icons keep a square look, wordmarks stay thin.
ROWS = [
    ("stock",    "hiby.png", 64),
    ("compas",   "compas.png", 34),
    ("sonix",    "sonix.png", 64),
    ("rockbox",  "rockbox.png", 32),
    ("gabagool", "gabagool.png", 34),
    ("shelf",    "ariaos.png", 34),
]

MARGIN = 26
ROW_H = 100
ROW_GAP = 10
ROW_PIX_H = ROW_H + 1
RADIUS = 12


def fit(img, height):
    scale = height / img.height
    return img.resize((max(1, int(img.width * scale)), height), Image.LANCZOS)


def row_image(asset, height, active):
    img = Image.new("RGB", (W, ROW_PIX_H), BG)
    d = ImageDraw.Draw(img)

    d.rounded_rectangle(
        [MARGIN, 0, W - MARGIN, ROW_H],
        radius=RADIUS,
        fill=SEL_FILL if active else ROW_FILL,
        outline=SEL_EDGE if active else ROW_EDGE,
        width=2,
    )
    art = Image.open(os.path.join(ASSETS, asset)).convert("RGBA")
    art = fit(art, height)
    img.paste(art, ((W - art.width) // 2, (ROW_H - art.height) // 2), art)

    # A short accent bar on the selected row, so the choice reads at a glance
    # even when the mark happens to be mostly dark.
    if active:
        d.rounded_rectangle([MARGIN + 8, ROW_H // 2 - 16,
                             MARGIN + 12, ROW_H // 2 + 16],
                            radius=2, fill=ACCENT)
    return img


def main():
    os.makedirs(OUT, exist_ok=True)
    for target, asset, height in ROWS:
        for active, state in ((False, "normal"), (True, "selected")):
            path = os.path.join(OUT, f"row_{target}_{state}.raw")
            with open(path, "wb") as f:
                f.write(row_image(asset, height, active).tobytes())
            print(path, f"{W}x{ROW_PIX_H} RGB24")
    print("targets:", len(ROWS), "(no text, no countdown art)")


if __name__ == "__main__":
    main()
