#!/usr/bin/env python3
"""Builds the LiveArea assets under packaging/vita/sce_sys from the game's cover art:

    make_livearea.py <cover-front.jpg> <clear-logo.png>

cover-front: a square front-cover scan (the PlayStation jewel case scan, 1413x1418,
is what the shipped assets were cut from; the left 200 px sidebar is dropped).
clear-logo: the "LEGO RACERS" logo on transparency.

Writes icon0.png (128x128), pic0.png (960x544), livearea/contents/bg.png (840x500),
startup.png (280x158), all 8-bit palette PNGs, and template.xml."""
import os
import struct
import zlib
import sys

from PIL import Image, ImageFilter

OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "packaging", "vita", "sce_sys")


def banner(cover, logo, w, h):
    """Cover art fitted at the right, a blurred stretch of it behind the logo at the left."""
    scale = cover.width / 1213.0  # the crops below are in 1213-wide cover coordinates
    s = lambda v: int(v * scale)
    back = cover.crop((0, s(300), cover.width, s(1030))).resize((w, h), Image.LANCZOS)
    back = back.filter(ImageFilter.GaussianBlur(h / 40.0))
    art = cover.crop((0, s(300), s(990), s(1290))).resize((h, h), Image.LANCZOS)
    # Feather the seam between the blurred fill and the art.
    mask = Image.new("L", (h, h), 255)
    feather = h // 8
    px = mask.load()
    for x in range(feather):
        for y in range(h):
            px[x, y] = int(255 * x / feather)
    back.paste(art, (w - h, 0), mask)
    lw = int(w * 0.39)
    lg = logo.resize((lw, int(logo.height * lw / logo.width)), Image.LANCZOS)
    back.paste(lg, (int(w * 0.025), int(h * 0.08)), lg)
    return back


def single_idat(path):
    """Rewrite a PNG so its image data is one IDAT chunk, as the system's own LiveArea
    PNGs are (Pillow splits IDAT at 64 KiB). Not required by the shell, as far as a
    missing-background investigation could tell; kept because it costs nothing."""
    with open(path, "rb") as f:
        data = f.read()
    out = [data[:8]]
    idat = []
    pos = 8
    while pos < len(data):
        length = struct.unpack(">I", data[pos:pos + 4])[0]
        tag = data[pos + 4:pos + 8]
        body = data[pos + 8:pos + 8 + length]
        if tag == b"IDAT":
            idat.append(body)
        else:
            if tag == b"IEND" and idat:
                raw = zlib.decompress(b"".join(idat))
                body_idat = zlib.compress(raw, 9)
                out.append(struct.pack(">I", len(body_idat)) + b"IDAT" + body_idat +
                           struct.pack(">I", zlib.crc32(b"IDAT" + body_idat) & 0xFFFFFFFF))
                idat = []
            out.append(data[pos:pos + 12 + length])
        pos += 12 + length
    with open(path, "wb") as f:
        f.write(b"".join(out))


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        return 2
    cover = Image.open(sys.argv[1]).convert("RGB")
    cover = cover.crop((int(cover.width * 200 / 1413), 0, cover.width, cover.height))
    logo = Image.open(sys.argv[2]).convert("RGBA")

    contents = os.path.join(OUT, "livearea", "contents")
    os.makedirs(contents, exist_ok=True)

    scale = cover.width / 1213.0
    s = lambda v: int(v * scale)
    icon = cover.crop((s(230), s(400), s(800), s(970))).resize((128, 128), Image.LANCZOS)
    icon.quantize(colors=256, method=Image.Quantize.MEDIANCUT).save(os.path.join(OUT, "icon0.png"), optimize=True)

    # Every image a 256-colour palette PNG, undithered so they stay small: the same set
    # and format a working port ships (icon0 8 KiB, pic0 11 KiB, bg 53 KiB, startup
    # 17 KiB). pic0.png is the 960x544 picture the shell shows behind the LiveArea.
    pal = lambda im: im.quantize(colors=256, method=Image.Quantize.MEDIANCUT, dither=Image.Dither.NONE)
    pal(banner(cover, logo, 960, 544)).save(os.path.join(OUT, "pic0.png"), optimize=True)
    pal(banner(cover, logo, 840, 500)).save(os.path.join(contents, "bg.png"), optimize=True)
    pal(banner(cover, logo, 280, 158)).save(os.path.join(contents, "startup.png"), optimize=True)
    for name in ("icon0.png", "pic0.png", os.path.join("livearea", "contents", "bg.png"),
                 os.path.join("livearea", "contents", "startup.png")):
        single_idat(os.path.join(OUT, name))
    with open(os.path.join(contents, "template.xml"), "w") as f:
        f.write(
            '<?xml version="1.0" encoding="utf-8"?>\n'
            '<livearea style="psmobile" format-ver="01.00" content-rev="4">\n'
            "  <livearea-background>\n    <image>bg.png</image>\n  </livearea-background>\n"
            "  <gate>\n    <startup-image>startup.png</startup-image>\n  </gate>\n"
            "</livearea>\n"
        )
    print("wrote", os.path.normpath(OUT))
    return 0


if __name__ == "__main__":
    sys.exit(main())
