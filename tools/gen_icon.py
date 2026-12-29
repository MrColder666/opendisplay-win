#!/usr/bin/env python3
"""Render assets/app.ico from the project logo design (assets/logo.svg).

Draws at 2048x2048 and downsamples with Lanczos so the 16/24/32px entries in the
multi-resolution ICO stay crisp. Also writes the RGBA buffers the Rust GUI uses
for its window and tray icons.

Usage: python tools/gen_icon.py
"""
from __future__ import annotations

import os
import numpy as np
from PIL import Image, ImageDraw, ImageFilter

HERE = os.path.dirname(os.path.abspath(__file__))
CPP_REPO = os.path.dirname(HERE)
WORKSPACE = os.path.dirname(os.path.dirname(CPP_REPO))
GUI_REPO = os.path.join(WORKSPACE, "src", "opendisplay-win-gui")

SS = 4  # supersample factor over the 512x512 viewBox
W = 512 * SS


def hex_rgb(h: str) -> tuple[int, int, int]:
    h = h.lstrip("#")
    return int(h[0:2], 16), int(h[2:4], 16), int(h[4:6], 16)


def sbox(box):
    return tuple(int(round(v * SS)) for v in box)


def rounded_mask(box, radius) -> Image.Image:
    m = Image.new("L", (W, W), 0)
    ImageDraw.Draw(m).rounded_rectangle(sbox(box), radius=radius * SS, fill=255)
    return m


def vgrad(top: str, bottom: str) -> Image.Image:
    t = hex_rgb(top)
    b = hex_rgb(bottom)
    y = np.linspace(0.0, 1.0, W, dtype=np.float32)[:, None, None]
    arr = (np.array(t, dtype=np.float32) * (1 - y) + np.array(b, dtype=np.float32) * y)
    arr = np.broadcast_to(arr, (W, W, 3)).astype(np.uint8)
    return Image.fromarray(arr, "RGB").convert("RGBA")


def radial_wall() -> Image.Image:
    yy, xx = np.mgrid[0:W, 0:W].astype(np.float32)
    # SVG radialGradient cx=200 cy=260 r=300 in user space, group translated by +17.
    cx, cy, r = 200 * SS, (260 + 17) * SS, 300 * SS
    d = np.sqrt((xx - cx) ** 2 + (yy - cy) ** 2) / r
    stops = [
        (0.0, hex_rgb("#9fdcff")),
        (0.45, hex_rgb("#3a96dd")),
        (1.0, hex_rgb("#0f4c97")),
    ]
    out = np.zeros((W, W, 3), dtype=np.float32)
    for (p0, c0), (p1, c1) in zip(stops, stops[1:]):
        m = (d >= p0) & (d <= p1)
        t = np.clip((d[m] - p0) / (p1 - p0), 0.0, 1.0)[:, None]
        out[m] = np.array(c0) * (1 - t) + np.array(c1) * t
    out[d < 0] = hex_rgb("#9fdcff")
    out[d > 1] = hex_rgb("#0f4c97")
    return Image.fromarray(out.astype(np.uint8), "RGB").convert("RGBA")


def compose() -> Image.Image:
    canvas = Image.new("RGBA", (W, W), (0, 0, 0, 0))

    # Backplate with rounded corners.
    plate = vgrad("#f3f8fd", "#dbe9f7")
    canvas.paste(plate, (0, 0), rounded_mask((16, 16, 496, 496), 112))

    # Foreground layer (group translate(0, 17)).
    fg = Image.new("RGBA", (W, W), (0, 0, 0, 0))
    bodies = Image.new("RGBA", (W, W), (0, 0, 0, 0))

    def paste_shape(layer, box, radius, img):
        mask = rounded_mask((box[0], box[1] + 17, box[2], box[3] + 17), radius)
        shifted = Image.new("RGBA", (W, W), (0, 0, 0, 0))
        shifted.paste(img, (0, 17 * SS))
        layer.paste(shifted, (0, 0), mask)

    stand_g = vgrad("#a9b3be", "#7d8792")
    bezel_g = vgrad("#3b4048", "#22262c")
    paste_shape(bodies, (168, 306, 204, 354), 2, stand_g)
    paste_shape(bodies, (114, 348, 258, 366), 9, stand_g)
    paste_shape(bodies, (46, 112, 326, 304), 16, bezel_g)
    paste_shape(bodies, (340, 154, 480, 350), 22, bezel_g)

    # Soft drop shadow (dy=6, stdDeviation=8, #0b2a4a @ 25%).
    shadow_alpha = bodies.split()[3].filter(ImageFilter.GaussianBlur(8 * SS))
    shadow_alpha = shadow_alpha.point(lambda a: int(a * 0.25))
    base_shadow = Image.new("RGBA", (W, W), (0, 0, 0, 0))
    base_shadow.paste(Image.new("RGBA", (W, W), (*hex_rgb("#0b2a4a"), 255)), (0, 6 * SS), shadow_alpha)
    fg = Image.alpha_composite(base_shadow, bodies)

    wall = radial_wall()
    mon_mask = rounded_mask((58, 124 + 17, 314, 292 + 17), 8)
    tab_mask = rounded_mask((352, 166 + 17, 468, 338 + 17), 12)
    wall_layer = Image.new("RGBA", (W, W), (0, 0, 0, 0))
    wall_layer.paste(wall, (0, 0), mon_mask)
    wall_layer.paste(wall, (0, 0), tab_mask)
    fg = Image.alpha_composite(fg, wall_layer)

    # One window spanning both screens, clipped to the two screen rects.
    card = Image.new("RGBA", (W, W), (0, 0, 0, 0))
    cd = ImageDraw.Draw(card)

    def c_round(box, radius, color):
        cd.rounded_rectangle(
            sbox((box[0], box[1] + 17, box[2], box[3] + 17)),
            radius=radius * SS,
            fill=color,
        )

    c_round((238, 168, 414, 264), 8, (255, 255, 255, 242))
    c_round((238, 168, 414, 186), 8, (230, 238, 247, 255))
    c_round((252, 198, 344, 207), 4.5, (199, 214, 230, 255))
    c_round((252, 216, 392, 225), 4.5, (199, 214, 230, 255))
    c_round((252, 234, 368, 243), 4.5, (199, 214, 230, 255))
    clip = Image.new("L", (W, W), 0)
    clip.paste(mon_mask, (0, 0))
    clip = Image.fromarray(np.maximum(np.array(clip), np.array(tab_mask)).astype(np.uint8), "L")
    card.putalpha(Image.fromarray((np.array(card.split()[3], dtype=np.uint32) * np.array(clip) // 255).astype(np.uint8), "L"))
    fg = Image.alpha_composite(fg, card)

    # Taskbar with centered icons (clipped to monitor screen).
    tb = Image.new("RGBA", (W, W), (0, 0, 0, 0))
    td = ImageDraw.Draw(tb)
    td.rectangle(sbox((58, 270 + 17, 314, 292 + 17)), fill=(255, 255, 255, 209))
    for x, col in [(142, "#0f6cbd"), (160, "#ffb900"), (178, "#4cc2ff"), (196, "#8a8f98")]:
        td.rounded_rectangle(sbox((x, 274 + 17, x + 14, 288 + 17)), radius=3 * SS, fill=(*hex_rgb(col), 255))
    tb.putalpha(Image.fromarray((np.array(tb.split()[3], dtype=np.uint32) * np.array(mon_mask) // 255).astype(np.uint8), "L"))
    fg = Image.alpha_composite(fg, tb)

    # Slightly tighter crop for small-size legibility while keeping the plate.
    out = Image.alpha_composite(canvas, fg)
    return out


def main() -> None:
    full = compose()
    os.makedirs(os.path.join(CPP_REPO, "assets"), exist_ok=True)
    os.makedirs(os.path.join(GUI_REPO, "assets"), exist_ok=True)

    sizes = [(16, 16), (24, 24), (32, 32), (40, 40), (48, 48), (64, 64), (128, 128), (256, 256)]
    ico_cpp = os.path.join(CPP_REPO, "assets", "app.ico")
    full.save(ico_cpp, format="ICO", sizes=sizes)
    full.resize((256, 256), Image.LANCZOS).save(os.path.join(CPP_REPO, "assets", "logo-256.png"))

    gui_assets = os.path.join(GUI_REPO, "assets")
    full.save(os.path.join(gui_assets, "app.ico"), format="ICO", sizes=sizes)
    full.resize((256, 256), Image.LANCZOS).save(os.path.join(gui_assets, "icon-256.png"))
    with open(os.path.join(gui_assets, "icon-64.rgba"), "wb") as f:
        f.write(full.resize((64, 64), Image.LANCZOS).tobytes("raw", "RGBA"))
    with open(os.path.join(gui_assets, "icon-32.rgba"), "wb") as f:
        f.write(full.resize((32, 32), Image.LANCZOS).tobytes("raw", "RGBA"))
    print("wrote", ico_cpp, "and GUI assets")


if __name__ == "__main__":
    main()
