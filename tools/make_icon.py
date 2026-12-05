"""Render the 60FPS app icon (original artwork, drawn from geometry — no fonts).

    tools/.venv/bin/python tools/make_icon.py

Writes assets/icon/icon_1024.png, assets/icon/60FPS.icns (macOS) and assets/icon/60FPS.ico (Windows).
Concept: a bold "60" with fading ghost copies trailing behind it — the in-between frames the app creates.
"""
import os
import shutil
import subprocess

from PIL import Image, ImageChops, ImageDraw, ImageFilter

S = 4096  # supersampled canvas, downsampled to 1024 at the end
OUT = os.path.join(os.path.dirname(__file__), "..", "assets", "icon")


def lerp(a, b, t):
    return tuple(int(a[i] + (b[i] - a[i]) * t) for i in range(len(a)))


def diagonal_gradient(size, c0, c1):
    """Top-left c0 -> bottom-right c1."""
    small = Image.new("RGB", (256, 256))
    px = small.load()
    for y in range(256):
        for x in range(256):
            px[x, y] = lerp(c0, c1, (x + y) / 510)
    return small.resize((size, size), Image.BICUBIC)


def vertical_gradient(w, h, c0, c1):
    small = Image.new("RGB", (1, 256))
    for y in range(256):
        small.putpixel((0, y), lerp(c0, c1, y / 255))
    return small.resize((w, h), Image.BICUBIC)


def glyph_mask(size, stroke):
    """Mask of the stylised '60', drawn with thick rounded strokes. Returns (mask, bbox)."""
    m = Image.new("L", (size, size), 0)
    d = ImageDraw.Draw(m)
    W = stroke
    h = int(size * 0.40)              # glyph height
    top = (size - h) // 2
    gw = int(h * 0.62)                # glyph width
    gap = int(h * 0.12)
    x6 = (size - (2 * gw + gap)) // 2
    x0 = x6 + gw + gap

    # "0": a stadium (pill) ring
    d.rounded_rectangle([x0, top, x0 + gw, top + h], radius=gw // 2, outline=255, width=W)

    # "6": round bowl at the bottom ...
    bowl = gw
    by = top + h - bowl
    d.ellipse([x6, by, x6 + bowl, by + bowl], outline=255, width=W)
    # ... plus a stem: the left side of the bowl continues up and curls right at the top
    cx, cy, r = x6 + gw // 2, top + h - bowl // 2, gw // 2
    # left vertical stroke from bowl centre up to near the top
    d.rectangle([x6, top + gw // 2, x6 + W, cy], fill=255)
    # top curl: quarter arc from the left stroke over to the right
    d.arc([x6, top, x6 + gw, top + gw], start=180, end=320, fill=255, width=W)
    # rounded cap at the end of the curl
    import math

    ang = math.radians(320)
    ex = x6 + gw / 2 + (gw / 2 - W / 2) * math.cos(ang)
    ey = top + gw / 2 + (gw / 2 - W / 2) * math.sin(ang)
    d.ellipse([ex - W / 2, ey - W / 2, ex + W / 2, ey + W / 2], fill=255)
    return m


def main():
    os.makedirs(OUT, exist_ok=True)

    # --- background squircle (macOS Big Sur grid: 824/1024 body, centred) ---
    canvas = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    inset = int(S * 100 / 1024)
    radius = int(S * 185 / 1024)
    body_mask = Image.new("L", (S, S), 0)
    ImageDraw.Draw(body_mask).rounded_rectangle([inset, inset, S - inset, S - inset], radius=radius, fill=255)

    # soft drop shadow
    shadow = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    sh_mask = body_mask.filter(ImageFilter.GaussianBlur(S * 0.02))
    shadow.putalpha(sh_mask.point(lambda v: int(v * 0.45)))
    canvas.alpha_composite(shadow, (0, int(S * 0.012)))

    bg = diagonal_gradient(S, (24, 28, 78), (112, 56, 255)).convert("RGBA")
    # subtle top highlight
    glow = vertical_gradient(1, S, (38, 38, 38), (0, 0, 0)).convert("L").resize((S, S))
    bg = Image.composite(Image.new("RGBA", (S, S), (255, 255, 255, 255)), bg, glow)
    bg.putalpha(body_mask)
    canvas.alpha_composite(bg)

    # --- the "60" with ghost frames trailing to the left ---
    stroke = int(S * 0.062)
    glyph = glyph_mask(S, stroke)
    fill = vertical_gradient(S, S, (255, 255, 255), (120, 230, 255)).convert("RGBA")

    step = int(S * 0.06)
    for i, alpha in ((2, 0.18), (1, 0.38)):  # in-between frames
        ghost = ImageChops.offset(glyph, -step * i, 0).point(lambda v, a=alpha: int(v * a))
        layer = Image.new("RGBA", (S, S), (150, 200, 255, 0))
        layer.putalpha(ImageChops.multiply(ghost, body_mask))
        canvas.alpha_composite(layer)

    # glyph glow + glyph
    halo = glyph.filter(ImageFilter.GaussianBlur(S * 0.02)).point(lambda v: int(v * 0.55))
    halo_layer = Image.new("RGBA", (S, S), (90, 200, 255, 0))
    halo_layer.putalpha(halo)
    canvas.alpha_composite(halo_layer)
    fill.putalpha(glyph)
    canvas.alpha_composite(fill)

    icon = canvas.resize((1024, 1024), Image.LANCZOS)
    png = os.path.join(OUT, "icon_1024.png")
    icon.save(png)

    # --- macOS .icns via iconutil ---
    iconset = os.path.join(OUT, "60FPS.iconset")
    shutil.rmtree(iconset, ignore_errors=True)
    os.makedirs(iconset)
    for size in (16, 32, 128, 256, 512):
        icon.resize((size, size), Image.LANCZOS).save(os.path.join(iconset, f"icon_{size}x{size}.png"))
        icon.resize((size * 2, size * 2), Image.LANCZOS).save(os.path.join(iconset, f"icon_{size}x{size}@2x.png"))
    subprocess.run(["iconutil", "-c", "icns", iconset, "-o", os.path.join(OUT, "60FPS.icns")], check=True)
    shutil.rmtree(iconset)

    # --- Windows .ico (squircle fills the tile more on Windows: crop the macOS margin) ---
    win = canvas.crop((int(S * 0.07), int(S * 0.07), int(S * 0.93), int(S * 0.93))).resize((256, 256), Image.LANCZOS)
    win.save(os.path.join(OUT, "60FPS.ico"), sizes=[(16, 16), (24, 24), (32, 32), (48, 48), (64, 64), (128, 128), (256, 256)])
    print("wrote", OUT)


if __name__ == "__main__":
    main()
