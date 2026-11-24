#!/usr/bin/env python3
# Copyright (C) 2026 Christopher Straut
# SPDX-License-Identifier: MIT
"""Make docs/images/themes.jpg, the picture of every packaged theme.

The script runs "trvisionmaxd --preview" for each theme and lays the
previews out in a grid with each theme's name underneath. Run the script
from the top of the repository after building trvisionmaxd with "make":

    python3 tools/themegen/sheet.py
    python3 tools/themegen/sheet.py --time 10:08 --out /tmp/themes.jpg

The clock in every preview shows the --time value (12:52 by default), so
the picture looks the same whenever you run the script. The readings, such
as CPU load, come from the computer that runs the script.

Needs: python3-pil, and the DejaVu fonts (fonts-dejavu-core).
"""

import argparse
import datetime
import os
import subprocess
import sys
import tempfile

from PIL import Image, ImageDraw, ImageFont

# Two rows: five themes on top, four centered below.
ROWS = [
    ["ridges", "synthwave", "system", "nebula", "aurora"],
    ["warp", "plasma", "lava", "fireflies"],
]

SCALE = 0.45                  # 480x854 previews shrink to 216x384
PANEL_W, PANEL_H = round(480 * SCALE), round(854 * SCALE)
GAP = 14                      # space around and between panels
LABEL_H = 44                  # space under each row for the names
BG = (24, 24, 32)
LABEL_COLOR = (209, 212, 219)
LABEL_FONT = "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"
LABEL_SIZE = 19


def pinned_tz(hhmm):
    """Return a TZ value that makes the local time read hhmm right now."""
    hour, minute = (int(part) for part in hhmm.split(":"))
    now = datetime.datetime.now(datetime.timezone.utc)
    # Start at second 2 of the minute, so every preview in the run shows
    # the same minute.
    want = now.replace(hour=hour, minute=minute, second=2)
    # POSIX TZ offsets count west of UTC, so the sign is flipped.
    behind = round((now - want).total_seconds())
    day = 24 * 3600
    behind = (behind + day // 2) % day - day // 2        # keep within +-12h
    sign = "+" if behind >= 0 else "-"
    behind = abs(behind)
    h, rest = divmod(behind, 3600)
    m, s = divmod(rest, 60)
    return f"XXX{sign}{h}:{m:02d}:{s:02d}"


def render(binary, theme_dir, out_path, tz):
    env = dict(os.environ, TZ=tz)
    subprocess.run([binary, "--theme", theme_dir, "--preview", out_path],
                   check=True, env=env, stdout=subprocess.DEVNULL)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--binary", default="./trvisionmaxd")
    ap.add_argument("--themes", default="themes",
                    help="folder that holds the theme folders")
    ap.add_argument("--time", default="12:52",
                    help="clock time to show, 24-hour HH:MM")
    ap.add_argument("--out", default="docs/images/themes.jpg")
    args = ap.parse_args()

    if not os.access(args.binary, os.X_OK):
        sys.exit(f"{args.binary} not found: run make first")

    cols = max(len(row) for row in ROWS)
    width = cols * PANEL_W + (cols + 1) * GAP
    height = len(ROWS) * (PANEL_H + LABEL_H) + GAP
    sheet = Image.new("RGB", (width, height), BG)
    draw = ImageDraw.Draw(sheet)
    font = ImageFont.truetype(LABEL_FONT, LABEL_SIZE)
    tz = pinned_tz(args.time)

    with tempfile.TemporaryDirectory() as tmp:
        for r, row in enumerate(ROWS):
            row_w = len(row) * PANEL_W + (len(row) - 1) * GAP
            x = (width - row_w) // 2
            y = GAP + r * (PANEL_H + LABEL_H)
            for name in row:
                shot = os.path.join(tmp, name + ".jpg")
                render(args.binary, os.path.join(args.themes, name), shot, tz)
                panel = Image.open(shot).convert("RGB").resize(
                    (PANEL_W, PANEL_H), Image.LANCZOS)
                sheet.paste(panel, (x, y))
                draw.text((x + PANEL_W / 2, y + PANEL_H + LABEL_H * 0.42),
                          name, font=font, fill=LABEL_COLOR, anchor="mm")
                x += PANEL_W + GAP

    sheet.save(args.out, quality=90)
    print(f"wrote {args.out}")


if __name__ == "__main__":
    main()
