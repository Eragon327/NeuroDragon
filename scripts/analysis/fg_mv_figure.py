"""Draw where the engine's motion vectors say a near object came from, on an FG recorder run.

    python scripts/analysis/fg_mv_figure.py <run dir> --seq N [N ...] --out <png> [--near 0.98]

One row per frame. Left: the current frame with the near object's outline now, its outline
in the previous frame (where a correct vector must land) and the engine vectors drawn from
sampled object pixels. Right: the previous frame fetched through the engine vectors, which
is the picture a consumer of those vectors reconstructs. Read-only on the run.
"""
import argparse
from pathlib import Path

import numpy as np
from PIL import Image, ImageDraw, ImageFont

from fg_rec import Run

SURFACE, INK, MUTED = (26, 26, 25), (240, 239, 236), (195, 194, 183)
NOW, BEFORE, VECTOR = (57, 135, 229), (25, 158, 112), (217, 89, 38)   # validated dark slots 1, 3, 2
VOID = (56, 56, 53)
PW, PH, GAP, PAD, HEAD = 960, 540, 24, 32, 150


def font(size, bold=False):
    for name in (('msyhbd.ttc', 'msyh.ttc') if bold else ('msyh.ttc',)):
        try:
            return ImageFont.truetype(f'C:/Windows/Fonts/{name}', size)
        except OSError:
            pass
    return ImageFont.load_default()


def outline(mask):
    edge = np.zeros_like(mask)
    edge[1:-1, 1:-1] = mask[1:-1, 1:-1] & ~(mask[:-2, 1:-1] & mask[2:, 1:-1] & mask[1:-1, :-2] & mask[1:-1, 2:])
    thick = edge.copy()
    for dy, dx in ((0, 1), (1, 0), (0, -1), (-1, 0)):
        thick |= np.roll(edge, (dy, dx), (0, 1))
    return thick


def clip_segment(x0, y0, x1, y1, w, h):
    """End point of the segment clipped to the panel, and whether it was cut."""
    t = 1.0
    for p, q in ((x1 - x0, w - 1 - x0), (x0 - x1, x0), (y1 - y0, h - 1 - y0), (y0 - y1, y0)):
        if p > 0:
            t = min(t, q / p)
    return x0 + (x1 - x0) * t, y0 + (y1 - y0) * t, t < 1.0


def arrow(draw, x0, y0, x1, y1, colour, cut):
    for width, fill in ((6, SURFACE), (2, colour)):
        draw.line((x0, y0, x1, y1), fill=fill, width=width)
    draw.ellipse((x0 - 4, y0 - 4, x0 + 4, y0 + 4), fill=colour, outline=SURFACE, width=1)
    if cut:   # left the screen: a bar across the border instead of a head
        draw.rectangle((x1 - 5, y1 - 5, x1 + 5, y1 + 5), fill=colour, outline=SURFACE, width=1)
    else:
        angle = np.arctan2(y1 - y0, x1 - x0)
        head = [(x1 - 12 * np.cos(angle + s), y1 - 12 * np.sin(angle + s)) for s in (0.45, -0.45)]
        draw.polygon([(x1, y1), *head], fill=colour, outline=SURFACE)


def row(run, seq, near):
    i = run.by_seq[seq]
    colour, depth, mv = run.frame(i)
    before, depth_before, _ = run.frame(i - 1)
    colour, before = np.array(colour), np.array(before)
    h, w = depth.shape
    scale = run.meta[i]['render'][0] / w
    cart, cart_before = depth < near, depth_before < near
    finite = np.isfinite(mv).all(-1)
    step = np.where(finite[..., None], mv, 0) / scale
    ys, xs = np.mgrid[0:h, 0:w].astype(np.float32)
    sx, sy = xs + step[..., 0], ys + step[..., 1]
    inside = finite & (sx >= 0) & (sx <= w - 1) & (sy >= 0) & (sy <= h - 1)
    xi, yi = np.clip(sx, 0, w - 1).round().astype(int), np.clip(sy, 0, h - 1).round().astype(int)
    lands = inside & cart_before[yi, xi]
    stats = dict(pixels=int(cart.sum()), off=float((cart & ~inside).sum() / max(cart.sum(), 1)),
                 on_cart=float((cart & lands).sum() / max(cart.sum(), 1)))

    left = (colour * 0.55).astype(np.uint8)
    left[outline(cart_before)] = BEFORE
    left[outline(cart)] = NOW
    left = Image.fromarray(left)
    draw = ImageDraw.Draw(left)
    points = [(x, y) for y in range(8, h, 44) for x in range(8, w, 64) if cart[y, x] and finite[y, x]]
    for x, y in points:
        ex, ey, cut = clip_segment(x, y, float(sx[y, x]), float(sy[y, x]), w, h)
        arrow(draw, x, y, ex, ey, VECTOR, cut)

    right = before[yi, xi].copy()
    right[~inside] = VOID
    right[outline(cart)] = NOW
    return left, Image.fromarray(right), stats


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('run')
    parser.add_argument('--seq', type=int, nargs='+', required=True)
    parser.add_argument('--out', required=True)
    parser.add_argument('--near', type=float, default=0.98)
    parser.add_argument('--title', default='引擎写给被骑乘矿车的运动矢量指向哪里')
    args = parser.parse_args()
    run = Run(args.run)
    rows = [(seq, *row(run, seq, args.near)) for seq in args.seq]
    width = PAD * 2 + PW * 2 + GAP
    sheet = Image.new('RGB', (width, HEAD + len(rows) * (PH + 64) + PAD), SURFACE)
    draw = ImageDraw.Draw(sheet)
    draw.text((PAD, 24), args.title, font=font(30, True), fill=INK)
    x = PAD
    for colour, label in ((NOW, '矿车现在的轮廓'), (BEFORE, '矿车上一帧的轮廓（正确的矢量应落在这里面）'),
                          (VECTOR, '引擎矢量：从当前像素指向它声称的上一帧位置；方块 = 指出了屏幕')):
        draw.rectangle((x, 86, x + 22, 98), fill=colour)
        draw.text((x + 30, 78), label, font=font(18), fill=MUTED)
        x += 30 + int(draw.textlength(label, font=font(18))) + 36
    draw.text((PAD, 112), '左：当前帧（压暗）　右：把上一帧按引擎矢量取回来的画面，灰色 = 取样点在屏幕外，取不到任何东西',
              font=font(18), fill=MUTED)
    for k, (seq, left, right, stats) in enumerate(rows):
        top = HEAD + k * (PH + 64)
        note = (f'帧 {seq}　矿车 {stats["pixels"] * 4:,} 个渲染像素：'
                f'{stats["off"]:.0%} 的矢量指到屏幕外，只有 {stats["on_cart"]:.0%} 落在上一帧的矿车上')
        draw.text((PAD, top), note, font=font(20, True), fill=INK)
        sheet.paste(left, (PAD, top + 36))
        sheet.paste(right, (PAD + PW + GAP, top + 36))
    Path(args.out).parent.mkdir(parents=True, exist_ok=True)
    sheet.save(args.out)
    for seq, _, _, stats in rows:
        print(seq, stats)


if __name__ == '__main__':
    main()
