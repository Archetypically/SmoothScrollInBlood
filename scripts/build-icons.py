#!/usr/bin/env python3
"""Render assets/icon/*.svg into PNG, ICO, and ICNS deliverables.

Requires `rsvg-convert` (librsvg2-bin) and Pillow. Outputs are committed so the
normal Blood build does not depend on these tools; rerun via `task icons` after
editing an SVG source.
"""

import io
import subprocess
import sys
from pathlib import Path

from PIL import Image

ROOT = Path(__file__).resolve().parent.parent
ICON_DIR = ROOT / "assets" / "icon"
OUT_DIR = ICON_DIR / "png"

MASTER = ICON_DIR / "smoothscroll.svg"
GLYPH_16 = ICON_DIR / "smoothscroll-glyph-16.svg"
GLYPH_32 = ICON_DIR / "smoothscroll-glyph-32.svg"

# Windows tray / small-icon sizes use the flat glyph; larger sizes use the full tile.
GLYPH_SIZES = {16: GLYPH_16, 20: GLYPH_32, 24: GLYPH_32, 32: GLYPH_32}
TILE_SIZES = [48, 64, 128, 256, 512, 1024]
ICO_SIZES = [16, 20, 24, 32, 48, 64, 128, 256]
ICNS_SIZES = [16, 32, 64, 128, 256, 512, 1024]


def render(svg: Path, size: int) -> Image.Image:
    png = subprocess.run(
        ["rsvg-convert", "-w", str(size), "-h", str(size), str(svg)],
        check=True,
        capture_output=True,
    ).stdout
    return Image.open(io.BytesIO(png)).convert("RGBA")


def main() -> int:
    OUT_DIR.mkdir(parents=True, exist_ok=True)

    glyphs = {s: render(svg, s) for s, svg in GLYPH_SIZES.items()}
    tiles = {s: render(MASTER, s) for s in TILE_SIZES + [16, 32]}

    for s, img in glyphs.items():
        img.save(OUT_DIR / f"tray-{s}.png")
    for s in TILE_SIZES:
        tiles[s].save(OUT_DIR / f"icon-{s}.png")

    ico_frames = [glyphs.get(s) or tiles[s] for s in ICO_SIZES]
    ico_frames[-1].save(
        ICON_DIR / "smoothscroll.ico",
        format="ICO",
        sizes=[(s, s) for s in ICO_SIZES],
        append_images=ico_frames[:-1],
    )

    icns_frames = [tiles[s] for s in ICNS_SIZES]
    icns_frames[-1].save(
        ICON_DIR / "smoothscroll.icns",
        format="ICNS",
        append_images=icns_frames[:-1],
    )

    print(f"wrote icons to {ICON_DIR.relative_to(ROOT)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
