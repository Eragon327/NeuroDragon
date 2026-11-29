"""Recover the previous-frame pose the engine used for a near object from its motion vectors.

    python scripts/analysis/fg_actor_pose.py <run dir> --first SEQ --last SEQ [--out file]

ActorPrepass writes mv = project_cur(World*Bones*v) - project_prev(PrevWorld*PrevBones*v):
for one rigid object the vectors of a frame are therefore one rigid transform (R, t) of the
object's camera-relative points, X_prev = X*R + t. This fits that transform per frame
(RANSAC over a projective DLT, inliers within 2 px) on the pixels that are near
(depth inside --depth-min/--depth-max, default < 0.98), moving, and do not follow the
camera reprojection, and prints it:

    frac     share of those pixels the one transform explains
    yaw      rotation about the vertical axis, degrees (the fits come out as pure yaw)
    advance  how far the object's axis moved, as a fraction of the camera's own step:
             0 = the engine says it stood still in the world, 1 = it moved with the camera.
             Only exact when yaw is 0; otherwise the unknown pivot leaks into it.

Read-only on the run. EXP-0244's ridden minecart: every frame is one exact rigid transform,
advance is 0 on the frames without rotation, and twice per loop yaw is about 180 degrees off.
"""
import argparse
import sys
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
import fg_mv_rules  # noqa: E402
from fg_rec import Run  # noqa: E402


def solve(points, u, v):
    """4x3 matrix P with [X,1]*P ~ (u*w, v*w, w) in the least-squares sense."""
    n = len(points)
    a = np.zeros((2 * n, 12))
    a[0::2, 0:4] = points
    a[0::2, 8:12] = -u[:, None] * points
    a[1::2, 4:8] = points
    a[1::2, 8:12] = -v[:, None] * points
    scale = np.linalg.norm(a, axis=0) + 1e-12
    p = np.linalg.svd(a / scale, full_matrices=False)[2][-1] / scale
    return np.stack([p[0:4], p[4:8], p[8:12]], 1)


def reprojection_error(points, u, v, p, render):
    q = points @ p
    with np.errstate(all='ignore'):
        return np.hypot((q[:, 0] / q[:, 2] - u) * render[0] / 2, (q[:, 1] / q[:, 2] - v) * render[1] / 2)


def fit_frame(run, seq, rng, depth_min=0.0, depth_max=0.98, min_pixels=1500, rows=None):
    """`rows` = (first, last) stored rows to look at, to keep a held item out of the fit."""
    meta = run.meta[run.by_seq[seq]]
    _, depth, mv = run.frame(meta['i'])
    rw, rh = meta['render']
    finite = np.isfinite(mv).all(-1) & (np.abs(mv) < fg_mv_rules.SATURATED).all(-1)
    cam = fg_mv_rules.camera_mv(meta, depth, run.w, run.h)
    with np.errstate(all='ignore'):
        off_camera = np.hypot(*(mv - cam).transpose(2, 0, 1)) > 4
    near = (depth > depth_min) & (depth < depth_max)
    if rows:
        near[:rows[0]] = False
        near[rows[1]:] = False
    mask = finite & near & off_camera & (np.hypot(mv[..., 0], mv[..., 1]) > 1)
    camera = np.asarray(meta['camera'], np.float64)
    out = dict(seq=seq, pixels=int(mask.sum()), nonfinite=int((~finite & near).sum()),
               delta=camera[:3] - camera[3:])
    if out['pixels'] < min_pixels:
        return out
    ys, xs = np.mgrid[0:run.h, 0:run.w].astype(np.float64)
    px, py = xs * (rw / run.w) + 0.5, ys * (rh / run.h) + 0.5
    current = np.reshape(meta['current'], (4, 4)).astype(np.float64)
    previous = np.reshape(meta['previous'], (4, 4)).astype(np.float64)
    clip = np.stack([2 * px / rw - 1, 1 - 2 * py / rh, depth.astype(np.float64), np.ones_like(px)], -1) @ np.linalg.inv(current)
    index = np.flatnonzero(mask)
    index = index[::max(1, len(index) // 6000)]
    world = (clip[..., :3] / clip[..., 3:4]).reshape(-1, 3)[index]
    points = np.c_[world, np.ones(len(world))]
    u = 2 * (px.ravel()[index] + mv[..., 0].ravel()[index]) / rw - 1
    v = 1 - 2 * (py.ravel()[index] + mv[..., 1].ravel()[index]) / rh
    best = np.empty(0, int)
    for _ in range(300):
        pick = rng.choice(len(index), 7, replace=False)
        inliers = np.flatnonzero(reprojection_error(points, u, v, solve(points[pick], u[pick], v[pick]), (rw, rh)) < 2.0)
        if len(inliers) > len(best):
            best = inliers
    out['frac'] = len(best) / len(index)
    if len(best) < 100:
        return out
    # P = A * K with K the x/y/w columns of the previous view-projection; A is the 4x3 affine.
    affine = solve(points[best], u[best], v[best]) @ np.linalg.inv(previous[:3][:, [0, 1, 3]])
    scale = np.cbrt(np.linalg.det(affine[:3]))
    linear, translation = affine[:3] / scale, affine[3] / scale
    left, singular, right = np.linalg.svd(linear)
    rotation = left @ right
    out.update(singular=singular, linear=linear, translation=translation,
               # row vectors: a yaw by a has rotation[0,2] = -sin(a), rotation[0,0] = cos(a)
               yaw=float(np.degrees(np.arctan2(-rotation[0, 2], rotation[0, 0]))),
               tilt=float(np.degrees(np.arccos(np.clip(rotation[1, 1], -1, 1)))),
               height=float(world[best][:, 1].mean()), centroid=world[best].mean(0))
    return out


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('run')
    parser.add_argument('--first', type=int, required=True)
    parser.add_argument('--last', type=int, required=True)
    parser.add_argument('--out')
    parser.add_argument('--depth-min', type=float, default=0.0, help='only pixels deeper than this')
    parser.add_argument('--depth-max', type=float, default=0.98, help='only pixels nearer than this')
    parser.add_argument('--rows', type=int, nargs=2, help='only stored rows FIRST..LAST (keeps a held item out)')
    args = parser.parse_args()
    run, rng = Run(args.run), np.random.default_rng(0)
    lines = ['seq    pixels nonfinite frac  rigid tilt     yaw  advance  cameraStep']
    for seq in range(args.first, args.last + 1):
        if seq not in run.by_seq:
            continue
        f = fit_frame(run, seq, rng, args.depth_min, args.depth_max, rows=args.rows)
        if 'yaw' not in f:
            lines.append(f'{seq} {f["pixels"]:8d} {f["nonfinite"]:9d}  -')
            continue
        delta = f['delta']
        axis = np.array([0.0, f['height'], 0.0])            # a point under the camera
        shift = axis @ f['linear'] + f['translation'] - axis  # engine's previous position minus the current one
        advance = float(np.dot(shift + delta, delta) / np.dot(delta, delta)) if np.dot(delta, delta) > 1e-8 else float('nan')
        rigid = 'yes' if np.abs(f['singular'] - 1).max() < 0.01 else 'NO'
        lines.append(f'{seq} {f["pixels"]:8d} {f["nonfinite"]:9d} {f["frac"]:4.2f}  {rigid:5s} {f["tilt"]:4.1f} {f["yaw"]:7.1f} '
                     f'{advance:8.2f}  {np.linalg.norm(delta):.3f}')
    text = '\n'.join(lines) + '\n'
    if args.out:
        Path(args.out).write_text(text, encoding='utf-8')
    print(text, end='')


if __name__ == '__main__':
    main()
