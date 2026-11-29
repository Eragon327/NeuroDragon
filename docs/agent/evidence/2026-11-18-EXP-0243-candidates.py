"""Static-pixel fit of candidate clip->prev matrices on the EXP-0240 run (translation only;
rotation cannot be judged on this run because the view direction never changed)."""
import sys
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(sys.argv[1]) / 'scripts/agentflow'))
from fg_rec import Run  # noqa: E402

run = Run(sys.argv[2])
W, H = run.w, run.h
rw, rh = run.meta[0]['render']
ys, xs = np.mgrid[0:H, 0:W].astype(np.float64)
px, py = xs * 2 + 0.5, ys * 2 + 0.5


def T(d):
    t = np.eye(4)
    t[3, :3] = d
    return t


def cam(m, depth):
    clip = np.stack([2 * px / rw - 1, 1 - 2 * py / rh, depth, np.ones_like(depth)], -1)
    p = clip @ m
    with np.errstate(all='ignore'):
        return np.stack([(p[..., 0] / p[..., 3] + 1) * rw / 2 - px, (1 - p[..., 1] / p[..., 3]) * rh / 2 - py], -1)


res = {k: [] for k in ('A_cur^-1 T(-d) prev', 'B_prev^-1 T(-d) cur', 'C_cur^-1 T(+d) prev', 'sent')}
for m in run.meta[::10]:
    color, depth, mv = run.frame(m['i'])
    cur = np.reshape(m['current'], (4, 4)).astype(np.float64)
    prev = np.reshape(m['previous'], (4, 4)).astype(np.float64)
    c = np.array(m['camera'], dtype=np.float64)
    d = c[:3] - c[3:]
    mats = {'A_cur^-1 T(-d) prev': np.linalg.inv(cur) @ T(-d) @ prev,
            'B_prev^-1 T(-d) cur': np.linalg.inv(prev) @ T(-d) @ cur,
            'C_cur^-1 T(+d) prev': np.linalg.inv(cur) @ T(d) @ prev,
            'sent': np.reshape(m['clipToPrev'], (4, 4)).astype(np.float64)}
    z = depth.astype(np.float64)
    mag = np.hypot(mv[..., 0], mv[..., 1])
    static = (z < 0.999) & (z > 0.985) & (mag < 400)
    for k, mat in mats.items():
        e = np.hypot(*(cam(mat, z) - mv).transpose(2, 0, 1))
        res[k].append(float(np.nanmedian(e[static])))
for k, v in res.items():
    print(f'{k:22s} median static error px {np.median(v):.4f}')
