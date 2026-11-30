#!/usr/bin/env python3
"""Rasterize the Lucide speaker icons into the 36x36 1-bit footer icon PNGs.

Sources (ISC License, see assets/icons/source/lucide/LICENSE and NOTICE):
  https://lucide.dev/icons/volume-2  -> assets/icons/speaker.png        (audible)
  https://lucide.dev/icons/volume-x  -> assets/icons/speaker-muted.png  (muted)

The SVGs are rendered with 1.5 px of padding on each side of the 24-unit grid and a 2.9-unit
stroke so the strokes land at 4 px, matching the other footer icons. Coverage is supersampled
8x, box-filtered, then thresholded at 50%: pure black/white, no grey and no dither, so the icon
stays crisp on partial refresh. Requires: pip install cairosvg pillow.
"""

from __future__ import annotations

import io
from pathlib import Path

import cairosvg
from PIL import Image

SIZE = 36
SUPERSAMPLE = 8
STROKE_WIDTH = 2.75
VIEW_BOX = "-0.5 -0.5 25 25"
ROOT = Path(__file__).resolve().parent.parent
SOURCES = {
    "volume-2.svg": "speaker.png",
    "volume-x.svg": "speaker-muted.png",
}


def render(svg_path: Path) -> Image.Image:
    svg = svg_path.read_text(encoding="utf-8")
    svg = svg.replace('viewBox="0 0 24 24"', f'viewBox="{VIEW_BOX}"')
    svg = svg.replace('stroke-width="2"', f'stroke-width="{STROKE_WIDTH}"')
    svg = svg.replace("currentColor", "#000")
    png = cairosvg.svg2png(bytestring=svg.encode("utf-8"),
                           output_width=SIZE * SUPERSAMPLE,
                           output_height=SIZE * SUPERSAMPLE)
    alpha = Image.open(io.BytesIO(png)).convert("RGBA").getchannel("A")
    alpha = alpha.resize((SIZE, SIZE), Image.BOX)
    out = Image.new("RGBA", (SIZE, SIZE), (255, 255, 255, 0))
    for y in range(SIZE):
        for x in range(SIZE):
            if alpha.getpixel((x, y)) >= 128:
                out.putpixel((x, y), (0, 0, 0, 255))
    return out


def main() -> None:
    source_dir = ROOT / "assets" / "icons" / "source" / "lucide"
    for source, target in SOURCES.items():
        render(source_dir / source).save(ROOT / "assets" / "icons" / target)
        print(f"wrote assets/icons/{target}")


if __name__ == "__main__":
    main()
