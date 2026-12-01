"""Draw the lisaOS app icon and write every size the asset catalog needs.

Usage: make_app_icon.py <AppIcon.appiconset directory>
Requires Pillow.
"""
import json
import os
import sys

from PIL import Image, ImageDraw, ImageFilter

S = 2048  # supersampled canvas; final master is 1024


def rounded(draw, box, radius, fill):
    draw.rounded_rectangle(box, radius=radius, fill=fill)


def vertical_gradient(size, top, bottom):
    img = Image.new("RGB", (1, size))
    for y in range(size):
        t = y / (size - 1)
        img.putpixel((0, y), tuple(round(top[i] + (bottom[i] - top[i]) * t) for i in range(3)))
    return img.resize((size, size))


def draw_master():
    icon = Image.new("RGBA", (S, S), (0, 0, 0, 0))

    # macOS icon grid: 824pt rounded square inside a 1024pt canvas.
    m, r = 200, 370
    plate = (m, m, S - m, S - m)

    shadow = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    rounded(ImageDraw.Draw(shadow), (m, m + 24, S - m, S - m + 24), r, (0, 0, 0, 90))
    icon.alpha_composite(shadow.filter(ImageFilter.GaussianBlur(28)))

    mask = Image.new("L", (S, S), 0)
    rounded(ImageDraw.Draw(mask), plate, r, 255)
    background = vertical_gradient(S, (58, 110, 150), (24, 52, 84)).convert("RGBA")
    icon.paste(background, (0, 0), mask)

    d = ImageDraw.Draw(icon)

    # Computer case: wide, low, off-white, with a darker base strip.
    case = (410, 600, 1638, 1330)
    rounded(d, (case[0] + 14, case[1] + 26, case[2] + 14, case[3] + 26), 56, (0, 0, 0, 70))
    rounded(d, case, 56, (232, 224, 204))
    rounded(d, (case[0], case[3] - 150, case[2], case[3]), 56, (206, 197, 174))
    d.rectangle((case[0], case[3] - 150, case[2], case[3] - 96), fill=(206, 197, 174))
    d.rectangle((case[0] + 40, case[3] - 152, case[2] - 40, case[3] - 146), fill=(180, 171, 148))

    # Screen bezel and 1-bit display.
    bezel = (480, 660, 1240, 1150)
    rounded(d, bezel, 40, (70, 66, 60))
    screen = (520, 696, 1200, 1114)
    rounded(d, screen, 22, (244, 246, 240))

    ink = (28, 30, 30)
    sx0, sy0, sx1, sy1 = screen
    # Menu bar
    d.rectangle((sx0 + 14, sy0 + 44, sx1 - 14, sy0 + 50), fill=ink)
    for i, w in enumerate((70, 110, 60, 130)):
        x = sx0 + 34 + sum((70, 110, 60, 130)[:i]) + i * 34
        d.rectangle((x, sy0 + 18, x + w, sy0 + 30), fill=ink)
    # Window with title bar
    win = (sx0 + 70, sy0 + 92, sx1 - 150, sy1 - 90)
    d.rectangle(win, outline=ink, width=8)
    d.rectangle((win[0], win[1], win[2], win[1] + 44), fill=ink)
    d.rectangle((win[0] + 150, win[1] + 12, win[2] - 150, win[1] + 32), fill=(244, 246, 240))
    for row in range(3):
        y = win[1] + 84 + row * 44
        d.rectangle((win[0] + 36, y, win[2] - 36 - row * 90, y + 12), fill=ink)
    # Desktop icons along the bottom
    for i in range(3):
        x = sx1 - 330 + i * 100
        d.rectangle((x, sy1 - 66, x + 56, sy1 - 22), outline=ink, width=7)
        d.rectangle((x + 14, sy1 - 52, x + 42, sy1 - 44), fill=ink)

    # Drive bay on the right: slot and eject button.
    bay = (1300, 700, 1570, 1110)
    rounded(d, bay, 26, (219, 210, 188))
    rounded(d, (1330, 870, 1540, 904), 12, (60, 56, 52))
    rounded(d, (1486, 934, 1540, 966), 8, (150, 142, 122))
    for i in range(4):
        y = 740 + i * 26
        d.rectangle((1330, y, 1540, y + 8), fill=(196, 187, 164))

    # Power light on the base strip.
    d.ellipse((470, 1226, 506, 1262), fill=(120, 214, 120))

    # Keyboard hint below the case.
    kb = (520, 1392, 1528, 1500)
    rounded(d, (kb[0] + 10, kb[1] + 18, kb[2] + 10, kb[3] + 18), 30, (0, 0, 0, 60))
    rounded(d, kb, 30, (226, 218, 198))
    for row in range(2):
        for col in range(14):
            x = kb[0] + 36 + col * 68
            y = kb[1] + 22 + row * 38
            rounded(d, (x, y, x + 50, y + 26), 6, (196, 187, 164))

    return icon.resize((1024, 1024), Image.LANCZOS)


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    out_dir = sys.argv[1]
    contents_path = os.path.join(out_dir, "Contents.json")
    with open(contents_path) as f:
        contents = json.load(f)

    master = draw_master()
    for image in contents["images"]:
        points = int(image["size"].split("x")[0])
        scale = int(image["scale"].rstrip("x"))
        pixels = points * scale
        name = f"icon_{points}x{points}@{scale}x.png"
        master.resize((pixels, pixels), Image.LANCZOS).save(os.path.join(out_dir, name))
        image["filename"] = name

    with open(contents_path, "w") as f:
        json.dump(contents, f, indent=2)
        f.write("\n")


if __name__ == "__main__":
    main()
