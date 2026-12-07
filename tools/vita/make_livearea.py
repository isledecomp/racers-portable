#!/usr/bin/env python3
"""Generates the LiveArea assets under packaging/vita/sce_sys: a brick icon (icon0.png,
128x128, 8-bit palette), the LiveArea background (bg.png, 840x500) and the gate image
(startup.png, 280x158). Pure Pillow drawing, no game art, so the repository stays free
of LEGO artwork; drop a real screenshot in as bg.png if you prefer."""
import os
import sys

from PIL import Image, ImageDraw, ImageFont

OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "packaging", "vita", "sce_sys")
FONT = "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf"

RED = (200, 30, 30)
RED_DARK = (140, 15, 15)
RED_LIGHT = (240, 90, 80)
YELLOW = (250, 200, 20)
BLUE = (20, 70, 160)
BLUE_DARK = (10, 40, 100)
WHITE = (255, 255, 255)


def brick(draw, x, y, w, h, depth, color, dark, light, studs):
    """A 2x`studs` brick in a simple isometric-ish projection."""
    # front face
    draw.rectangle([x, y + depth, x + w, y + depth + h], fill=color)
    # top face (skewed)
    draw.polygon([(x, y + depth), (x + depth, y), (x + w + depth, y), (x + w, y + depth)], fill=light)
    # right face
    draw.polygon([(x + w, y + depth), (x + w + depth, y), (x + w + depth, y + h), (x + w, y + depth + h)], fill=dark)
    # studs on the top face
    sw = w / studs
    r = sw * 0.28
    for i in range(studs):
        cx = x + sw * (i + 0.5) + depth * 0.5
        cy = y + depth * 0.5
        draw.ellipse([cx - r, cy - r * 0.6, cx + r, cy + r * 0.6], fill=dark)
        draw.ellipse([cx - r, cy - r * 0.6 - depth * 0.25, cx + r, cy + r * 0.6 - depth * 0.25], fill=light)


def icon(path):
    size = 512  # draw big, downsample for clean edges
    im = Image.new("RGBA", (size, size), (0, 0, 0, 0))
    d = ImageDraw.Draw(im)
    d.rounded_rectangle([0, 0, size - 1, size - 1], radius=96, fill=YELLOW)
    d.rounded_rectangle([24, 24, size - 25, size - 25], radius=80, fill=BLUE)
    brick(d, 90, 230, 300, 120, 50, RED, RED_DARK, RED_LIGHT, 4)
    brick(d, 150, 110, 150, 80, 36, WHITE, (170, 170, 170), (255, 255, 255), 2)
    im = im.resize((128, 128), Image.LANCZOS)
    im.convert("RGB").quantize(colors=256, method=Image.Quantize.MEDIANCUT).save(path, optimize=True)


def banner(path, w, h, title_px, sub_px):
    im = Image.new("RGB", (w, h), BLUE_DARK)
    d = ImageDraw.Draw(im)
    # checkered flag strip along the bottom
    cell = max(8, h // 20)
    for i in range(w // cell + 1):
        for j in range(2):
            if (i + j) % 2 == 0:
                d.rectangle([i * cell, h - (2 - j) * cell, (i + 1) * cell, h - (1 - j) * cell], fill=WHITE)
    # bricks
    brick(d, int(w * 0.62), int(h * 0.30), int(w * 0.26), int(h * 0.22), int(h * 0.09), RED, RED_DARK, RED_LIGHT, 4)
    brick(d, int(w * 0.68), int(h * 0.08), int(w * 0.13), int(h * 0.14), int(h * 0.06), YELLOW, (170, 130, 0), (255, 230, 90), 2)
    title = ImageFont.truetype(FONT, title_px)
    sub = ImageFont.truetype(FONT, sub_px)
    d.text((int(w * 0.06), int(h * 0.22)), "LEGO", font=title, fill=YELLOW, stroke_width=max(2, title_px // 16), stroke_fill=RED_DARK)
    d.text((int(w * 0.06), int(h * 0.22) + title_px), "RACERS", font=title, fill=WHITE, stroke_width=max(2, title_px // 16), stroke_fill=RED_DARK)
    d.text((int(w * 0.06), int(h * 0.22) + 2 * title_px + sub_px // 2), "PS Vita port", font=sub, fill=(200, 210, 230))
    im.save(path, optimize=True)


def main():
    os.makedirs(os.path.join(OUT, "livearea", "contents"), exist_ok=True)
    icon(os.path.join(OUT, "icon0.png"))
    banner(os.path.join(OUT, "livearea", "contents", "bg.png"), 840, 500, 96, 28)
    banner(os.path.join(OUT, "livearea", "contents", "startup.png"), 280, 158, 32, 12)
    with open(os.path.join(OUT, "livearea", "contents", "template.xml"), "w") as f:
        f.write(
            '<?xml version="1.0" encoding="utf-8"?>\n'
            '<livearea style="psmobile" format-ver="01.00" content-rev="1">\n'
            "  <livearea-background>\n    <image>bg.png</image>\n  </livearea-background>\n"
            "  <gate>\n    <startup-image>startup.png</startup-image>\n  </gate>\n"
            "</livearea>\n"
        )
    print("wrote", OUT)


if __name__ == "__main__":
    sys.exit(main())
