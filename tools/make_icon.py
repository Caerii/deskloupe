"""Draws app/deskloupe.ico (a loupe over a pixel grid). Needs Pillow.

    python tools/make_icon.py
"""
from pathlib import Path

from PIL import Image, ImageDraw

S = 1024  # draw large, downsample for anti-aliasing
img = Image.new("RGBA", (S, S), (0, 0, 0, 0))
d = ImageDraw.Draw(img)

cx, cy, r = 420, 420, 300
# lens: soft blue fill with a magnified pixel grid inside
lens = Image.new("RGBA", (S, S), (0, 0, 0, 0))
ld = ImageDraw.Draw(lens)
ld.ellipse((cx - r, cy - r, cx + r, cy + r), fill=(222, 236, 255, 255))
cell = 120
for gx in range(cx - r, cx + r, cell):
    for gy in range(cy - r, cy + r, cell):
        if ((gx - cx + r) // cell + (gy - cy + r) // cell) % 2 == 0:
            ld.rectangle((gx, gy, gx + cell - 1, gy + cell - 1), fill=(150, 190, 245, 255))
mask = Image.new("L", (S, S), 0)
ImageDraw.Draw(mask).ellipse((cx - r, cy - r, cx + r, cy + r), fill=255)
img.paste(lens, (0, 0), mask)

# handle
d.line((cx + 215, cy + 215, 900, 900), fill=(40, 48, 64, 255), width=150)
d.ellipse((900 - 75, 900 - 75, 900 + 75, 900 + 75), fill=(40, 48, 64, 255))
# rim
d.ellipse((cx - r, cy - r, cx + r, cy + r), outline=(40, 48, 64, 255), width=70)

out = Path(__file__).resolve().parent.parent / "app" / "deskloupe.ico"
img.resize((256, 256), Image.Resampling.LANCZOS).save(out, sizes=[(16, 16), (20, 20), (24, 24), (32, 32), (40, 40), (48, 48), (64, 64), (256, 256)])
print(out)
