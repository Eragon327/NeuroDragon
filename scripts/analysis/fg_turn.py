"""EXP-0239: where does the engine MV disagree with the real colour motion in a frame pair?

Read-only. For every pair directory (written by the TEST pair capture) this reports, per
32x32 render-pixel tile: the median engine MV, the displacement that best explains the
colour change (block search on a 4x downsampled luminance, current -> previous, the same
direction as the MV), both errors, and the tile's depth. Tiles where the MV is clearly
worse than the searched displacement are "MV-wrong" candidates; a heat map marks them.

    python scripts/analysis/fg_turn.py <pair dir> [<pair dir> ...] --out <dir>
"""
import argparse
import json
from pathlib import Path

import numpy as np

from fg_pair import frames, texture

TILE = 32          # render pixels per tile edge
DOWN = 4           # downsample factor for the block search
RADIUS = 28        # search radius in downsampled pixels (= 112 render pixels)


def luminance(rgb):
    return 0.2126 * rgb[..., 0] + 0.7152 * rgb[..., 1] + 0.0722 * rgb[..., 2]


def pool(a, f):
    h, w = a.shape[0] // f * f, a.shape[1] // f * f
    return a[:h, :w].reshape(h // f, f, w // f, f, *a.shape[2:]).mean(axis=(1, 3))


def analyze(directory):
    directory = Path(directory)
    prev, cur = frames(directory / 'pair.json')
    meta = json.loads((directory / 'pair.json').read_text(encoding='utf-8-sig'))
    w, h = cur['render']
    load = lambda f, k: texture(directory / f"{f['frame']}-{k}.ndrw", k, [w, h])
    old = luminance(np.asarray(load(prev, 'color'), dtype=np.float32)[..., :3])
    new = luminance(np.asarray(load(cur, 'color'), dtype=np.float32)[..., :3])
    depth = np.asarray(load(cur, 'depth'), dtype=np.float32)[..., 0]
    mv = np.asarray(load(cur, 'rawMv'), dtype=np.float32)
    # Tone-compress so bright sky does not dominate.
    old, new = old / (1 + old), new / (1 + new)
    o, n = pool(old, DOWN), pool(new, DOWN)
    th, tw = h // TILE, w // TILE
    k = TILE // DOWN
    nt = n[:th * k, :tw * k]
    best = np.full((th, tw), np.inf, dtype=np.float32)
    flow = np.zeros((th, tw, 2), dtype=np.float32)
    pad = np.pad(o, RADIUS, mode='edge')
    for dy in range(-RADIUS, RADIUS + 1):
        for dx in range(-RADIUS, RADIUS + 1):
            shifted = pad[RADIUS + dy:RADIUS + dy + th * k, RADIUS + dx:RADIUS + dx + tw * k]
            err = np.abs(shifted - nt).reshape(th, k, tw, k).mean(axis=(1, 3))
            better = err < best
            best = np.where(better, err, best)
            flow[better] = (dx * DOWN, dy * DOWN)
    # Error of the engine MV, evaluated the same way (per-pixel bilinear on full res).
    y, x = np.mgrid[0:h, 0:w].astype(np.float32)
    px = np.clip(x + mv[..., 0], 0, w - 1)
    py = np.clip(y + mv[..., 1], 0, h - 1)
    x0, y0 = np.floor(px).astype(int), np.floor(py).astype(int)
    x1, y1 = np.minimum(x0 + 1, w - 1), np.minimum(y0 + 1, h - 1)
    fx, fy = px - x0, py - y0
    warped = (old[y0, x0] * (1 - fx) * (1 - fy) + old[y0, x1] * fx * (1 - fy)
              + old[y1, x0] * (1 - fx) * fy + old[y1, x1] * fx * fy)
    mv_err = pool(np.abs(warped - new), TILE)[:th, :tw]
    still_err = pool(np.abs(old - new), TILE)[:th, :tw]
    tiles_mv = np.stack([np.median(mv[:th * TILE, :tw * TILE, c].reshape(th, TILE, tw, TILE), axis=(1, 3))
                         for c in (0, 1)], axis=-1)
    tiles_depth = np.median(depth[:th * TILE, :tw * TILE].reshape(th, TILE, tw, TILE), axis=(1, 3))
    gap = np.hypot(*(tiles_mv - flow).transpose(2, 0, 1))
    textured = still_err > 0.01           # tiles that changed enough to judge
    wrong = textured & (mv_err > 2.0 * best + 0.004) & (gap > 8)
    near = tiles_depth < np.quantile(tiles_depth[tiles_depth < 1], 0.2) if (tiles_depth < 1).any() else tiles_depth < 0
    tiles = []
    for ty, tx in zip(*np.nonzero(wrong)):
        tiles.append({'tile': [int(tx * TILE), int(ty * TILE)], 'depth': float(tiles_depth[ty, tx]),
                      'mv': [round(float(v), 1) for v in tiles_mv[ty, tx]],
                      'flow': [int(v) for v in flow[ty, tx]],
                      'mvErr': round(float(mv_err[ty, tx]), 4), 'flowErr': round(float(best[ty, tx]), 4)})
    summary = {
        'pair': [prev['frame'], cur['frame']], 'trigger': meta.get('trigger'), 'render': [w, h],
        'nonFarDepthPixels': int(np.count_nonzero(depth < 1)),
        'tiles': int(th * tw), 'texturedTiles': int(textured.sum()), 'mvWrongTiles': int(wrong.sum()),
        'mvWrongNear': int((wrong & near).sum()), 'nearTiles': int(near.sum()),
        'medianErr': {'mv': float(np.median(mv_err[textured])) if textured.any() else None,
                      'flow': float(np.median(best[textured])) if textured.any() else None,
                      'still': float(np.median(still_err[textured])) if textured.any() else None},
        'wrongTiles': sorted(tiles, key=lambda t: -t['mvErr'])[:60],
    }
    return summary, (new, wrong, near, TILE)


def heatmap(path, image, wrong, near, tile):
    from PIL import Image, ImageDraw
    rgb = (np.clip(image, 0, 1) ** (1 / 2.2) * 255).astype(np.uint8)
    im = Image.fromarray(np.stack([rgb] * 3, -1)).convert('RGB')
    d = ImageDraw.Draw(im)
    for ty, tx in zip(*np.nonzero(near)):
        d.rectangle([tx * tile, ty * tile, tx * tile + tile - 1, ty * tile + tile - 1], outline=(60, 120, 255))
    for ty, tx in zip(*np.nonzero(wrong)):
        d.rectangle([tx * tile + 2, ty * tile + 2, tx * tile + tile - 3, ty * tile + tile - 3], outline=(255, 40, 40), width=3)
    im.save(path)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('pairs', nargs='+')
    ap.add_argument('--out', required=True)
    args = ap.parse_args()
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    report = {}
    for p in args.pairs:
        name = Path(p).name
        try:
            summary, (image, wrong, near, tile) = analyze(p)
        except Exception as exc:  # report and keep going: one bad pair must not hide the rest
            report[name] = {'error': str(exc)}
            print(name, 'ERROR', exc)
            continue
        heatmap(out / f'{name}-mvwrong.png', image, wrong, near, tile)
        report[name] = summary
        print(name, {k: summary[k] for k in ('pair', 'trigger', 'nonFarDepthPixels', 'texturedTiles',
                                             'mvWrongTiles', 'mvWrongNear', 'nearTiles', 'medianErr')})
    (out / 'fg-turn-report.json').write_text(json.dumps(report, indent=2), encoding='utf-8')


if __name__ == '__main__':
    main()
