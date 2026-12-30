#!/usr/bin/env python3
"""Render the original spec client S mark (Pillow, no external assets)."""

from pathlib import Path

from PIL import Image, ImageDraw


def render(size=256):
    scale = 4
    image = Image.new('RGBA', (size * scale, size * scale))
    draw = ImageDraw.Draw(image)
    unit = size * scale / 256

    def box(values):
        return tuple(round(value * unit) for value in values)

    draw.rounded_rectangle(box((8, 8, 248, 248)), radius=round(52 * unit), fill='#151c24')
    draw.rounded_rectangle(box((9, 9, 247, 247)), radius=round(51 * unit),
                           outline='#3db8b0', width=max(1, round(4 * unit)))
    # A single angular S, readable even at the 16px nameplate size.
    points = [(180, 57), (84, 57), (57, 84), (57, 120), (83, 145),
              (159, 145), (159, 163), (75, 163), (75, 199),
              (172, 199), (199, 172), (199, 135), (173, 110),
              (97, 110), (97, 93), (180, 93)]
    draw.polygon([(round(x * unit), round(y * unit)) for x, y in points], fill='#f1f7fa')
    draw.polygon([box((75, 163)), box((159, 163)), box((159, 199)), box((75, 199))],
                 fill='#3db8b0')
    return image.resize((size, size), Image.Resampling.LANCZOS)


if __name__ == '__main__':
    root = Path(__file__).resolve().parents[1]
    target = root / 'data/spec_client_icon.png'
    icon = render()
    icon.save(target)
    icon.save(root / 'other/icons/spec_client.ico', sizes=[(s, s) for s in (16, 24, 32, 48, 64, 128, 256)])
    print(target)
