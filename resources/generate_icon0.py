#!/usr/bin/env python3
"""Generate PS5 icon0.png: transparent corners, blue tile, big G + ameFun."""
from __future__ import annotations

import argparse
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

# PlayStation-ish blue, matching previous icon hue
BLUE = (0, 112, 209, 255)
WHITE = (255, 255, 255, 255)
SIZE = 512
CORNER = 96  # rounded tile; outside corners stay transparent (no white rim)


def _font(size: int, *, cjk: bool = False) -> ImageFont.FreeTypeFont | ImageFont.ImageFont:
    if cjk:
        candidates = [
            "/System/Library/Fonts/Hiragino Sans GB.ttc",
            "/System/Library/Fonts/STHeiti Medium.ttc",
            "/System/Library/Fonts/PingFang.ttc",
            "/System/Library/Fonts/Supplemental/Songti.ttc",
            "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
            "/usr/share/fonts/truetype/noto/NotoSansCJK-Regular.ttc",
        ]
    else:
        candidates = [
            "/System/Library/Fonts/Supplemental/Arial Bold.ttf",
            "/System/Library/Fonts/Supplemental/Arial.ttf",
            "/Library/Fonts/Arial Bold.ttf",
            "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
            "/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf",
        ]
    for path in candidates:
        if Path(path).is_file():
            try:
                return ImageFont.truetype(path, size=size)
            except OSError:
                continue
    return ImageFont.load_default()


def _rounded_mask(size: int, radius: int) -> Image.Image:
    mask = Image.new("L", (size, size), 0)
    draw = ImageDraw.Draw(mask)
    draw.rounded_rectangle((0, 0, size - 1, size - 1), radius=radius, fill=255)
    return mask


def generate(out: Path, size: int = SIZE) -> None:
    scale = size / SIZE
    corner = max(8, int(CORNER * scale))

    img = Image.new("RGBA", (size, size), (0, 0, 0, 0))
    tile = Image.new("RGBA", (size, size), BLUE)
    img.paste(tile, (0, 0), _rounded_mask(size, corner))

    draw = ImageDraw.Draw(img)

    # Whole word GameFun as one pyramid: G largest → n smallest
    letters = list("GameFun")
    base_sizes = [200, 136, 100, 74, 56, 42, 30]
    letter_fonts = [_font(max(10, int(s * scale))) for s in base_sizes]
    letter_boxes = [
        draw.textbbox((0, 0), ch, font=font) for ch, font in zip(letters, letter_fonts)
    ]
    letter_widths = [b[2] - b[0] for b in letter_boxes]
    letter_heights = [b[3] - b[1] for b in letter_boxes]
    # Slightly tighter tracking as letters get smaller
    trackings = [int(t * scale) for t in (-6, -2, 0, 1, 2, 2)]
    total_w = sum(letter_widths) + sum(trackings)
    max_h = letter_heights[0]

    # Center the word block; bottom-align all glyphs → clear step pyramid
    # Leave room under the word for the Chinese tagline
    pad_x = int(28 * scale)
    start_x = max(pad_x, (size - total_w) // 2)
    if start_x + total_w > size - pad_x:
        start_x = size - pad_x - total_w
    baseline = (size + max_h) // 2 - int(8 * scale)
    baseline = min(baseline, size - int(88 * scale))

    cursor_x = start_x
    for i, (ch, font, box, w, h) in enumerate(
        zip(letters, letter_fonts, letter_boxes, letter_widths, letter_heights)
    ):
        sx = cursor_x - box[0]
        sy = int(baseline - h) - box[1]
        draw.text((sx, sy), ch, font=font, fill=WHITE)
        cursor_x += w + (trackings[i] if i < len(trackings) else 0)

    # Tagline under GameFun
    tagline = "朋友们的游戏库"
    tag_font = _font(max(12, int(28 * scale)), cjk=True)
    tb = draw.textbbox((0, 0), tagline, font=tag_font)
    tw, th = tb[2] - tb[0], tb[3] - tb[1]
    tx = (size - tw) // 2 - tb[0]
    ty = baseline + int(18 * scale) - tb[1]
    ty = min(ty, size - int(36 * scale) - th - tb[1])
    draw.text((tx, ty), tagline, font=tag_font, fill=WHITE)

    out.parent.mkdir(parents=True, exist_ok=True)
    img.save(out, format="PNG", optimize=True)
    print(f"[icon0] wrote {out} ({size}x{size} RGBA, transparent corners)")


def main() -> None:
    here = Path(__file__).resolve().parent
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "-o",
        "--output",
        type=Path,
        default=here / "icons" / "icon0.png",
        help="output PNG path (canonical: resources/icons/icon0.png)",
    )
    parser.add_argument("--size", type=int, default=SIZE)
    args = parser.parse_args()
    generate(args.output, size=args.size)


if __name__ == "__main__":
    main()
