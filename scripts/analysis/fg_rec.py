"""EXP-0240: read the FG recorder's runs (TEST build, %TEMP%/NeuroDragon/FGRec/<dir>).

    python scripts/analysis/fg_rec.py decode <video frame image> [...]
        -> the real-frame sequence printed by the overlay barcode (top-left)
    python scripts/analysis/fg_rec.py scan <run dir> --out <dir>
        -> per adjacent pair: tiles whose engine MV explains the colour change clearly worse
           than a searched displacement ("MV-wrong"), as scan.csv + scan.json
    python scripts/analysis/fg_rec.py extract <run dir> --seq N [--around 2] --out <dir>
        -> colour / depth / MV images, MV-wrong overlay and the metadata of frames N-2..N+2

Read-only on the run. Stored frames are half-resolution point samples: colour is
tone-mapped rgb8, depth is standard-Z float32, MV is float16 in *render* pixels
(current -> previous), so a stored-pixel displacement is MV / 2.
"""
import argparse
import csv
import json
from pathlib import Path

import numpy as np
from PIL import Image, ImageDraw

TILE = 16      # stored pixels (= 32 render pixels)
RADIUS = 28    # stored pixels (= 56 render pixels each way)


class Run:
    def __init__(self, directory):
        self.dir = Path(directory)
        self.header = json.loads((self.dir / 'header.json').read_text(encoding='utf-8'))
        self.w, self.h = self.header['width'], self.header['height']
        self.frame_bytes = self.header['frameBytes']
        self.meta = [json.loads(line) for line in (self.dir / 'index.jsonl').read_text(encoding='utf-8').splitlines() if line]
        self.data = np.memmap(self.dir / 'frames.bin', dtype=np.uint8, mode='r')
        self.by_seq = {m['seq']: m['i'] for m in self.meta}

    def frame(self, i):
        px = self.w * self.h
        base = i * self.frame_bytes
        raw = self.data[base:base + self.frame_bytes]
        color = np.asarray(raw[:px * 3]).reshape(self.h, self.w, 3)
        depth = np.asarray(raw[px * 3:px * 7]).view(np.float32).reshape(self.h, self.w)
        mv = np.asarray(raw[px * 7:px * 11]).view(np.float16).reshape(self.h, self.w, 2).astype(np.float32)
        return color, depth, mv


def luminance(color):
    c = color.astype(np.float32) / 255.0
    return 0.2126 * c[..., 0] + 0.7152 * c[..., 1] + 0.0722 * c[..., 2]


def pair_analysis(prev_color, color, depth, mv):
    """Per tile: MV warp error vs best block-search displacement (both current -> previous)."""
    old, new = luminance(prev_color), luminance(color)
    h, w = new.shape
    th, tw = h // TILE, w // TILE
    nt = new[:th * TILE, :tw * TILE]
    pad = np.pad(old, RADIUS, mode='edge')
    best = np.full((th, tw), np.inf, np.float32)
    flow = np.zeros((th, tw, 2), np.float32)
    for dy in range(-RADIUS, RADIUS + 1, 2):
        for dx in range(-RADIUS, RADIUS + 1, 2):
            sh = pad[RADIUS + dy:RADIUS + dy + th * TILE, RADIUS + dx:RADIUS + dx + tw * TILE]
            err = np.abs(sh - nt).reshape(th, TILE, tw, TILE).mean(axis=(1, 3))
            better = err < best
            best = np.where(better, err, best)
            flow[better] = (dx * 2, dy * 2)  # in render pixels
    y, x = np.mgrid[0:h, 0:w].astype(np.float32)
    px = np.clip(x + mv[..., 0] / 2, 0, w - 1)
    py = np.clip(y + mv[..., 1] / 2, 0, h - 1)
    x0, y0 = np.floor(px).astype(int), np.floor(py).astype(int)
    x1, y1 = np.minimum(x0 + 1, w - 1), np.minimum(y0 + 1, h - 1)
    fx, fy = px - x0, py - y0
    warped = (old[y0, x0] * (1 - fx) * (1 - fy) + old[y0, x1] * fx * (1 - fy)
              + old[y1, x0] * (1 - fx) * fy + old[y1, x1] * fx * fy)
    tiles = lambda a: a[:th * TILE, :tw * TILE].reshape(th, TILE, tw, TILE)
    mv_err = tiles(np.abs(warped - new)).mean(axis=(1, 3))
    still = tiles(np.abs(old - new)).mean(axis=(1, 3))
    tmv = np.stack([np.median(tiles(mv[..., c]), axis=(1, 3)) for c in (0, 1)], -1)
    tdepth = np.median(tiles(depth), axis=(1, 3))
    gap = np.hypot(*(tmv - flow).transpose(2, 0, 1))
    textured = still > 0.01
    edge = np.zeros_like(textured)
    edge[0, :] = edge[-1, :] = edge[:, 0] = edge[:, -1] = True   # entering content
    wrong = textured & ~edge & (mv_err > 2.0 * best + 0.004) & (gap > 8)
    return dict(wrong=wrong, mv_err=mv_err, best=best, flow=flow, mv=tmv, depth=tdepth, textured=textured)


def mv_image(mv):
    mag = np.hypot(mv[..., 0], mv[..., 1])
    ang = (np.arctan2(mv[..., 1], mv[..., 0]) + np.pi) / (2 * np.pi)
    v = np.clip(mag / 64.0, 0, 1)
    hsv = np.stack([ang, np.ones_like(v), v], -1)
    return Image.fromarray((hsv * 255).astype(np.uint8), 'HSV').convert('RGB')


def depth_image(depth):
    d = np.where(depth < 1, depth, np.nan)
    lo, hi = np.nanpercentile(d, 1) if np.isfinite(d).any() else 0, np.nanpercentile(d, 99) if np.isfinite(d).any() else 1
    n = np.clip((depth - lo) / max(hi - lo, 1e-6), 0, 1)
    n = np.where(depth < 1, 1 - n, 0)  # near = bright, far plane = black
    return Image.fromarray((n * 255).astype(np.uint8))


def cmd_decode(args):
    for path in args.images:
        im = np.asarray(Image.open(path).convert('L'), dtype=np.float32)
        c = im.shape[0] / 60.0
        bits = []
        for k in range(18):
            x0, x1 = int(c * (1 + k) + 0.25 * c), int(c * (1 + k) + 0.65 * c)
            y0, y1 = int(c * 1.25), int(c * 1.75)
            bits.append(im[y0:y1, x0:x1].mean() > 128)
        if not bits[0] or bits[1]:
            print(f'{path}: no stamp (start marker {bits[0]}/{bits[1]})')
            continue
        value = 0
        for b in bits[2:]:
            value = value * 2 + int(b)
        print(f'{path}: seq={value} bits={"".join("1" if b else "0" for b in bits[2:])}')


def cmd_scan(args):
    run = Run(args.run)
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    rows = []
    prev = None
    for m in run.meta:
        color, depth, mv = run.frame(m['i'])
        if prev is not None and prev[0]['seq'] + 1 == m['seq'] and not m['reset']:
            a = pair_analysis(prev[1], color, depth, mv)
            near = a['depth'] < np.quantile(a['depth'][a['depth'] < 1], 0.2) if (a['depth'] < 1).any() else a['depth'] < 0
            cam = m['camera']
            rows.append({'seq': m['seq'], 'i': m['i'], 'tick': m['tick'],
                         'delta': float(np.hypot(np.hypot(cam[0] - cam[3], cam[1] - cam[4]), cam[2] - cam[5])),
                         'yawDeg': float(np.degrees(np.arccos(np.clip(np.dot(prev[0]['forward'], m['forward']), -1, 1)))),
                         'nonFar': int((depth < 1).sum()), 'textured': int(a['textured'].sum()),
                         'mvWrong': int(a['wrong'].sum()), 'mvWrongNear': int((a['wrong'] & near).sum()),
                         'medianMvErr': float(np.median(a['mv_err'][a['textured']])) if a['textured'].any() else 0.0})
        prev = (m, color)
    with open(out / 'scan.csv', 'w', newline='', encoding='utf-8') as f:
        if rows:
            wr = csv.DictWriter(f, fieldnames=list(rows[0]))
            wr.writeheader()
            wr.writerows(rows)
    top = sorted(rows, key=lambda r: -r['mvWrong'])[:20]
    (out / 'scan.json').write_text(json.dumps({'run': str(run.dir), 'pairs': len(rows), 'frames': len(run.meta),
                                               'top': top}, indent=2), encoding='utf-8')
    print(f'pairs={len(rows)} frames={len(run.meta)}')
    for r in top[:10]:
        print(r)


def cmd_extract(args):
    run = Run(args.run)
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    seqs = [s for s in range(args.seq - args.around, args.seq + args.around + 1) if s in run.by_seq]
    if not seqs:
        near = min(run.by_seq, key=lambda s: abs(s - args.seq)) if run.by_seq else None
        raise SystemExit(f'seq {args.seq} not recorded (closest {near}; range {min(run.by_seq)}..{max(run.by_seq)})')
    report = {}
    prev = None
    for s in seqs:
        i = run.by_seq[s]
        color, depth, mv = run.frame(i)
        Image.fromarray(color).save(out / f'{s}-color.png')
        depth_image(depth).save(out / f'{s}-depth.png')
        mv_image(mv).save(out / f'{s}-mv.png')
        entry = {'meta': run.meta[i]}
        if prev is not None and prev[0] + 1 == s:
            a = pair_analysis(prev[1], color, depth, mv)
            im = Image.fromarray(color).convert('RGB')
            d = ImageDraw.Draw(im)
            for ty, tx in zip(*np.nonzero(a['wrong'])):
                d.rectangle([tx * TILE, ty * TILE, tx * TILE + TILE - 1, ty * TILE + TILE - 1], outline=(255, 0, 0), width=2)
            im.save(out / f'{s}-mvwrong.png')
            entry['mvWrongTiles'] = [{'tile': [int(tx * TILE * 2), int(ty * TILE * 2)], 'depth': float(a['depth'][ty, tx]),
                                      'mv': a['mv'][ty, tx].round(1).tolist(), 'flow': a['flow'][ty, tx].tolist(),
                                      'mvErr': round(float(a['mv_err'][ty, tx]), 4), 'flowErr': round(float(a['best'][ty, tx]), 4)}
                                     for ty, tx in zip(*np.nonzero(a['wrong']))]
        report[s] = entry
        prev = (s, color)
    (out / f'extract-{args.seq}.json').write_text(json.dumps(report, indent=1), encoding='utf-8')
    print(f'wrote {len(seqs)} frames to {out}')


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='cmd', required=True)
    p = sub.add_parser('decode'); p.add_argument('images', nargs='+'); p.set_defaults(fn=cmd_decode)
    p = sub.add_parser('scan'); p.add_argument('run'); p.add_argument('--out', required=True); p.set_defaults(fn=cmd_scan)
    p = sub.add_parser('extract'); p.add_argument('run'); p.add_argument('--seq', type=int, required=True)
    p.add_argument('--around', type=int, default=2); p.add_argument('--out', required=True); p.set_defaults(fn=cmd_extract)
    args = ap.parse_args()
    args.fn(args)


if __name__ == '__main__':
    main()
