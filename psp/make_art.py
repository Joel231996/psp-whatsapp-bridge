#!/usr/bin/env python3
"""Genera ICON0.PNG (144x80) y PIC1.PNG (480x272) para el EBOOT."""
from PIL import Image, ImageDraw, ImageFont, ImageFilter
import os

HERE = os.path.dirname(os.path.abspath(__file__))
BG_TOP, BG_BOT = (11, 20, 26), (17, 40, 38)
GREEN, GREEN_D = (0, 168, 132), (0, 92, 75)
TEXT, DIM = (233, 237, 239), (134, 150, 160)
FONT_B = "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf"
FONT_R = "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"


def gradient(w, h, a, b):
    img = Image.new("RGB", (w, h))
    d = ImageDraw.Draw(img)
    for y in range(h):
        t = y / max(h - 1, 1)
        d.line([(0, y), (w, y)], fill=tuple(int(a[i] + (b[i] - a[i]) * t) for i in range(3)))
    return img


def bubble(d, box, fill, tail_left=True, r=10):
    x0, y0, x1, y1 = box
    d.rounded_rectangle(box, r, fill=fill)
    if tail_left:
        d.polygon([(x0 + 6, y1 - 8), (x0 - 6, y1 + 6), (x0 + 18, y1 - 2)], fill=fill)
    else:
        d.polygon([(x1 - 6, y1 - 8), (x1 + 6, y1 + 6), (x1 - 18, y1 - 2)], fill=fill)


def logo(size):
    """Burbuja de chat con una PSP estilizada dentro."""
    s = size * 4
    img = Image.new("RGBA", (s, s), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    d.ellipse([s * .04, s * .04, s * .96, s * .90], fill=GREEN)
    d.polygon([(s * .18, s * .70), (s * .08, s * .97), (s * .38, s * .84)], fill=GREEN)
    # PSP dentro
    cx, cy, w, h = s * .5, s * .47, s * .58, s * .26
    d.rounded_rectangle([cx - w / 2, cy - h / 2, cx + w / 2, cy + h / 2], int(h / 2) - 1, fill=TEXT)
    d.rectangle([cx - w * .27, cy - h * .32, cx + w * .27, cy + h * .32], fill=GREEN_D)
    for dx in (-w * .39, w * .39):
        d.ellipse([cx + dx - s * .02, cy - s * .02, cx + dx + s * .02, cy + s * .02], fill=GREEN_D)
    return img.resize((size, size), Image.LANCZOS)


def icon0():
    img = gradient(144, 80, BG_TOP, BG_BOT).convert("RGBA")
    img.alpha_composite(logo(62), (6, 9))
    d = ImageDraw.Draw(img)
    d.text((72, 22), "PSP", font=ImageFont.truetype(FONT_B, 17), fill=TEXT)
    d.text((72, 42), "WhatsApp", font=ImageFont.truetype(FONT_B, 12), fill=GREEN)
    img.convert("RGB").save(os.path.join(HERE, "ICON0.PNG"), optimize=True)


def pic1():
    img = gradient(480, 272, BG_TOP, BG_BOT)
    glow = Image.new("RGB", (480, 272), (0, 0, 0))
    ImageDraw.Draw(glow).ellipse([250, 20, 520, 290], fill=(0, 70, 55))
    img = Image.blend(img, glow.filter(ImageFilter.GaussianBlur(60)), 0.35)
    d = ImageDraw.Draw(img)
    f = ImageFont.truetype(FONT_R, 13)
    bubble(d, (270, 60, 440, 92), (32, 44, 51), True)
    d.text((282, 69), "Hola! Que tal?", font=f, fill=TEXT)
    d.text((402, 76), "21:40", font=ImageFont.truetype(FONT_R, 9), fill=DIM)
    bubble(d, (300, 112, 455, 144), GREEN_D, False)
    d.text((312, 121), "Desde la PSP :)", font=f, fill=TEXT)
    d.text((418, 128), "21:41", font=ImageFont.truetype(FONT_R, 9), fill=DIM)
    bubble(d, (270, 164, 410, 196), (32, 44, 51), True)
    d.text((282, 173), "No puede ser xD", font=f, fill=TEXT)
    img = img.convert("RGBA")
    img.alpha_composite(logo(96), (40, 150))
    d = ImageDraw.Draw(img)
    d.text((148, 172), "PSP", font=ImageFont.truetype(FONT_B, 30), fill=TEXT)
    d.text((148, 206), "WhatsApp", font=ImageFont.truetype(FONT_B, 18), fill=GREEN)
    img.convert("RGB").save(os.path.join(HERE, "PIC1.PNG"), optimize=True)


if __name__ == "__main__":
    icon0()
    pic1()
    print("ICON0.PNG y PIC1.PNG generados")
