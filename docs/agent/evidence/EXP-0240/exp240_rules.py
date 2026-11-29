"""Offline: which camera-only reprojection matches the engine MV on static pixels, and how
candidate FG-MV sanitising rules behave on the EXP-0240 recording."""
import json
import sys
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(sys.argv[1]) / 'scripts/agentflow'))
from fg_rec import Run  # noqa: E402

run = Run(sys.argv[2])
W, H = run.w, run.h
rw, rh = run.meta[0]['render']
ys, xs = np.mgrid[0:H, 0:W].astype(np.float64)
px, py = xs * 2 + 0.5, ys * 2 + 0.5   # render-pixel centres of the stored samples


def cam_mv(meta, depth, inverse):
    m = np.reshape(meta['clipToPrev'], (4, 4)).astype(np.float64)
    if inverse:
        m = np.linalg.inv(m)
    clip = np.stack([2 * px / rw - 1, 1 - 2 * py / rh, depth, np.ones_like(depth)], -1)
    p = clip @ m
    with np.errstate(all='ignore'):
        x = (p[..., 0] / p[..., 3] + 1) * rw / 2
        y = (1 - p[..., 1] / p[..., 3]) * rh / 2
    return np.stack([x - px, y - py], -1)


report = {'frames': []}
fit = {'matrix': [], 'inverse': []}
for m in run.meta:
    color, depth, mv = run.frame(m['i'])
    d = depth.astype(np.float64)
    mag = np.hypot(mv[..., 0], mv[..., 1])
    static = (d < 0.999) & (d > 0.985) & (mag < 400)   # mid-distance world, not the cart
    row = {'seq': m['seq'], 'big': int((mag > 480).sum())}
    best = None
    for name, inv in (('matrix', False), ('inverse', True)):
        c = cam_mv(m, d, inv)
        e = np.hypot(*(c - mv).transpose(2, 0, 1))
        med = float(np.nanmedian(e[static])) if static.any() else None
        row[name + 'StaticErr'] = med
        if med is not None:
            fit[name].append(med)
        if name == 'inverse':
            best = c
    cmag = np.hypot(best[..., 0], best[..., 1])
    resid = np.hypot(*(best - mv).transpose(2, 0, 1))
    near = d < 0.98
    for label, flag in {
        'abs480': mag > 480,
        'abs240': mag > 240,
        'resid96': resid > np.maximum(96, cmag),
        'resid64': resid > np.maximum(64, 0.75 * cmag),
    }.items():
        flag = flag & np.isfinite(mag)
        row[label] = int(flag.sum())
        row[label + 'Far'] = int((flag & ~near).sum())
    report['frames'].append(row)
print('median static-pixel |camMV - engineMV| px: matrix', np.median(fit['matrix']), 'inverse', np.median(fit['inverse']))
fr = report['frames']
quiet = [r for r in fr if r['big'] == 0]
burst = [r for r in fr if r['big'] > 0]
for label in ('abs480', 'abs240', 'resid96', 'resid64'):
    print(f"{label:8s} quiet frames flagged px median={np.median([r[label] for r in quiet]):8.0f} "
          f"max={max(r[label] for r in quiet):7d} farMax={max(r[label + 'Far'] for r in quiet):6d} | "
          f"burst median={np.median([r[label] for r in burst]):8.0f} farMax={max(r[label + 'Far'] for r in burst):6d}")
Path(sys.argv[3]).write_text(json.dumps(report, indent=0), encoding='utf-8')
