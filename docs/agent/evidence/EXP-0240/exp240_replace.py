"""On flagged pixels, which replacement MV best explains the real colour change N-1 -> N?"""
import sys
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(sys.argv[1]) / 'scripts/agentflow'))
from fg_rec import Run, luminance  # noqa: E402

run = Run(sys.argv[2])
W, H = run.w, run.h
rw, rh = run.meta[0]['render']
ys, xs = np.mgrid[0:H, 0:W].astype(np.float64)
px, py = xs * 2 + 0.5, ys * 2 + 0.5


def cam_mv(meta, depth):
    m = np.linalg.inv(np.reshape(meta['clipToPrev'], (4, 4)).astype(np.float64))
    clip = np.stack([2 * px / rw - 1, 1 - 2 * py / rh, depth, np.ones_like(depth)], -1)
    p = clip @ m
    with np.errstate(all='ignore'):
        return np.stack([(p[..., 0] / p[..., 3] + 1) * rw / 2 - px, (1 - p[..., 1] / p[..., 3]) * rh / 2 - py], -1)


def warp_err(old, new, mv, mask):
    x = np.clip(xs + mv[..., 0] / 2, 0, W - 1)
    y = np.clip(ys + mv[..., 1] / 2, 0, H - 1)
    x0, y0 = np.floor(x).astype(int), np.floor(y).astype(int)
    x1, y1 = np.minimum(x0 + 1, W - 1), np.minimum(y0 + 1, H - 1)
    fx, fy = x - x0, y - y0
    w = (old[y0, x0] * (1 - fx) * (1 - fy) + old[y0, x1] * fx * (1 - fy) + old[y1, x0] * (1 - fx) * fy + old[y1, x1] * fx * fy)
    return np.abs(w - new)[mask]


sums = {k: [] for k in ('raw', 'zero', 'cam', 'clamp480')}
prev = None
for m in run.meta:
    color, depth, mv = run.frame(m['i'])
    lum = luminance(color)
    if prev is not None and prev[0] + 1 == m['seq']:
        d = depth.astype(np.float64)
        cam = cam_mv(m, d)
        mag = np.hypot(mv[..., 0], mv[..., 1])
        resid = np.hypot(*(cam - mv).transpose(2, 0, 1))
        flag = np.isfinite(mag) & (resid > np.maximum(96, np.hypot(cam[..., 0], cam[..., 1])))
        if flag.sum() > 200:
            scale = np.minimum(1, 480 / np.maximum(mag, 1e-6))[..., None]
            cands = {'raw': mv, 'zero': np.zeros_like(mv), 'cam': np.nan_to_num(cam), 'clamp480': mv * scale}
            for k, v in cands.items():
                sums[k].append(float(warp_err(prev[1], lum, v, flag).mean()))
    prev = (m['seq'], lum)
print('pairs with >200 flagged px:', len(sums['raw']))
for k, v in sums.items():
    print(f'{k:9s} mean luminance error on flagged pixels: {np.mean(v):.4f}  (median over pairs {np.median(v):.4f})')
wins = np.argmin(np.array([sums[k] for k in sums]), axis=0)
print('best per pair:', {k: int((wins == i).sum()) for i, k in enumerate(sums)})
