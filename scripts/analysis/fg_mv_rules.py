"""Score candidate FG motion-vector validity rules on an FG recorder run.

    python scripts/analysis/fg_mv_rules.py <run dir> [...] --out <dir>
        -> rules.json + rules.txt: per rule, how many MV-wrong tiles it repairs, how many
           it leaves, how many correct tiles it damages ("false kill"), and the mean summed
           warp error per pair of its output ("error", lower is better)

The judge is the picture, not a threshold: a tile's vector is *wrong* when warping the
previous frame by it explains the current frame clearly worse than the best searched
displacement (same test as fg_rec.py scan). A rule is then judged per tile by what its
output does to that warp error. Tiles the search cannot judge (untextured, frame border)
are left out of every count. Unlike fg_rec.py scan, a tile that did not change between
the two frames is still judged: a still object with a wild vector is the case that matters.

Rules (flagged vectors are replaced by `zero`, the release behaviour, unless noted):
    raw        nothing flagged
    current    |mv - camMV| > max(96, |camMV|), or not finite          (EXP-0243 build)
    nonfinite  only vectors that are inf/nan or saturate float16
    offscreen  source outside the previous frame AND |mv - camMV| > 96
    colour     the colour fetched through the vector is outside the current 3x3
               neighbourhood range AND |mv - camMV| > 8 (off-screen source counts as
               unverifiable)
    colour-cam same flags as `colour`, replaced by the camera reprojection instead of zero
    photo      the vector must explain the picture at least as well as "did not move":
               flagged when the 3x3 colour error through the vector exceeds the unmoved
               error by 0.03; a vector whose source is off screen cannot be checked and is
               flagged when |mv - camMV| > 96. Vectors under 8 px are never flagged.

camMV is M_cur^-1 * T(-delta) * M_prev from the recorded TAA matrices and camera origins
(row vectors), the ordering 399 turning windows of EXP-0243 agree on. Read-only on the run.
"""
import argparse
import json
import sys
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from fg_rec import RADIUS, TILE, Run, luminance  # noqa: E402

SATURATED = 65504.0
RULES = ('raw', 'current', 'nonfinite', 'offscreen', 'colour', 'colour-cam', 'photo')


def camera_mv(meta, depth, width, height):
    """Camera-only reprojection (current -> previous, render pixels) at the stored samples."""
    rw, rh = meta['render']
    cur = np.reshape(meta['current'], (4, 4)).astype(np.float64)
    prev = np.reshape(meta['previous'], (4, 4)).astype(np.float64)
    cam = np.asarray(meta['camera'], np.float64)
    shift = np.eye(4)
    shift[3, :3] = -(cam[:3] - cam[3:])
    matrix = np.linalg.inv(cur) @ shift @ prev
    ys, xs = np.mgrid[0:height, 0:width].astype(np.float64)
    px, py = xs * (rw / width) + 0.5, ys * (rh / height) + 0.5
    clip = np.stack([2 * px / rw - 1, 1 - 2 * py / rh, depth.astype(np.float64), np.ones_like(px)], -1) @ matrix
    with np.errstate(all='ignore'):
        x = (clip[..., 0] / clip[..., 3] + 1) * rw / 2 - px
        y = (1 - clip[..., 1] / clip[..., 3]) * rh / 2 - py
    out = np.stack([x, y], -1)
    out[~(clip[..., 3] > 1e-6)] = np.nan
    return out.astype(np.float32)


def warp(old, mv, scale):
    """Previous-frame luminance fetched through mv; also whether the source was on screen."""
    h, w = old.shape
    y, x = np.mgrid[0:h, 0:w].astype(np.float32)
    sx, sy = x + mv[..., 0] / scale[0], y + mv[..., 1] / scale[1]
    inside = (sx >= 0) & (sx <= w - 1) & (sy >= 0) & (sy <= h - 1)
    px, py = np.clip(np.nan_to_num(sx), 0, w - 1), np.clip(np.nan_to_num(sy), 0, h - 1)
    x0, y0 = np.floor(px).astype(int), np.floor(py).astype(int)
    x1, y1 = np.minimum(x0 + 1, w - 1), np.minimum(y0 + 1, h - 1)
    fx, fy = px - x0, py - y0
    value = (old[y0, x0] * (1 - fx) * (1 - fy) + old[y0, x1] * fx * (1 - fy)
             + old[y1, x0] * (1 - fx) * fy + old[y1, x1] * fx * fy)
    return value, inside


def neighbourhood(new):
    pad = np.pad(new, 1, mode='edge')
    stack = np.stack([pad[1 + dy:1 + dy + new.shape[0], 1 + dx:1 + dx + new.shape[1]]
                      for dy in (-1, 0, 1) for dx in (-1, 0, 1)])
    return stack.min(0), stack.max(0)


def box(a):
    pad = np.pad(a, 1, mode='edge')
    return sum(pad[1 + dy:1 + dy + a.shape[0], 1 + dx:1 + dx + a.shape[1]] for dy in (-1, 0, 1) for dx in (-1, 0, 1)) / 9.0


def flags(rule, mv, cam, old, new, scale):
    finite = np.isfinite(mv).all(-1) & (np.abs(mv) < SATURATED).all(-1)
    safe = np.where(finite[..., None], mv, 0)
    have_cam = np.isfinite(cam).all(-1)
    cam0 = np.where(have_cam[..., None], cam, 0)
    resid = np.hypot(*(safe - cam0).transpose(2, 0, 1))
    if rule == 'raw':
        return np.zeros(finite.shape, bool)
    if rule == 'nonfinite':
        return ~finite
    if rule == 'current':
        return ~finite | (have_cam & (resid > np.maximum(96, np.hypot(cam0[..., 0], cam0[..., 1]))))
    fetched, inside = warp(old, safe, scale)
    if rule == 'offscreen':
        return ~finite | (~inside & (resid > 96))
    if rule == 'photo':
        moved = np.hypot(safe[..., 0], safe[..., 1]) > 8
        worse = box(np.abs(fetched - new)) > box(np.abs(old - new)) + 0.03
        return ~finite | (moved & np.where(inside, worse, resid > 96))
    lo, hi = neighbourhood(new)
    unverified = ~inside | (fetched < lo - 0.04) | (fetched > hi + 0.04)
    return ~finite | (unverified & (resid > 8))


def tile_error(old, new, mv, scale):
    th, tw = new.shape[0] // TILE, new.shape[1] // TILE
    fetched, _ = warp(old, mv, scale)
    return np.abs(fetched - new)[:th * TILE, :tw * TILE].reshape(th, TILE, tw, TILE).mean(axis=(1, 3))


def search(old, new):
    """Per tile: the error of the best searched block displacement, and the tile's contrast."""
    th, tw = new.shape[0] // TILE, new.shape[1] // TILE
    nt = new[:th * TILE, :tw * TILE]
    pad = np.pad(old, RADIUS, mode='edge')
    best = np.full((th, tw), np.inf, np.float32)
    for dy in range(-RADIUS, RADIUS + 1, 2):
        for dx in range(-RADIUS, RADIUS + 1, 2):
            sh = pad[RADIUS + dy:RADIUS + dy + th * TILE, RADIUS + dx:RADIUS + dx + tw * TILE]
            best = np.minimum(best, np.abs(sh - nt).reshape(th, TILE, tw, TILE).mean(axis=(1, 3)))
    contrast = nt.reshape(th, TILE, tw, TILE).std(axis=(1, 3))
    return best, contrast


def score_pair(prev_color, color, depth, mv, meta, scale):
    old, new = luminance(prev_color), luminance(color)
    cam = camera_mv(meta, depth, new.shape[1], new.shape[0])
    best, contrast = search(old, new)
    judged = contrast > 0.02   # a flat tile matches anywhere: no vector can be judged on it
    judged[0, :] = judged[-1, :] = judged[:, 0] = judged[:, -1] = False
    th, tw = best.shape
    finite = np.isfinite(mv).all(-1)
    raw_err = tile_error(old, new, np.where(finite[..., None], mv, 0), scale)
    # "wrong" needs a searched displacement that is clearly better; "fine" is its complement
    # within a margin, so a vector the +-56 px search cannot reach is judged by its own error.
    wrong = lambda err: err > 2.0 * best + 0.004
    out = {}
    for rule in RULES:
        flagged = flags(rule, mv, cam, old, new, scale)
        replacement = np.where(np.isfinite(cam).all(-1)[..., None], cam, 0) if rule.endswith('-cam') else 0.0
        result = np.where(flagged[..., None], replacement, np.where(finite[..., None], mv, 0)).astype(np.float32)
        err = tile_error(old, new, result, scale)
        touched = flagged[:th * TILE, :tw * TILE].reshape(th, TILE, tw, TILE).mean(axis=(1, 3)) >= 0.5
        raw_wrong = judged & wrong(raw_err)
        out[rule] = dict(flaggedPx=int(flagged.sum()),
                         rawWrong=int(raw_wrong.sum()),
                         repaired=int((raw_wrong & ~wrong(err)).sum()),
                         left=int((raw_wrong & wrong(err)).sum()),
                         falseKill=int((judged & ~wrong(raw_err) & touched & (err > raw_err + 0.004)).sum()),
                         touched=int((judged & touched).sum()),
                         # summed warp error over judged tiles: one number for "how well
                         # does this rule's output explain the picture"
                         error=float(err[judged].sum()))
    return out


def score_run(directory, stride=1):
    """Score every `stride`-th adjacent pair (pairs are always consecutive frames)."""
    run = Run(directory)
    totals = {rule: dict(flaggedPx=0, rawWrong=0, repaired=0, left=0, falseKill=0, touched=0, error=0.0) for rule in RULES}
    pairs, prev = 0, None
    for meta in run.meta:
        color, depth, mv = run.frame(meta['i'])
        if prev is not None and prev[0]['seq'] + 1 == meta['seq'] and not meta['reset'] and meta['i'] % stride == 0:
            rw, rh = meta['render']
            scores = score_pair(prev[1], color, depth, mv, meta, (rw / run.w, rh / run.h))
            for rule, values in scores.items():
                for key, value in values.items():
                    totals[rule][key] += value
            pairs += 1
        prev = (meta, np.array(color))
    return dict(run=str(directory), pairs=pairs, rules=totals)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('runs', nargs='+')
    parser.add_argument('--out', required=True)
    parser.add_argument('--stride', type=int, default=1, help='score every Nth pair')
    args = parser.parse_args()
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    reports = [score_run(run, args.stride) for run in args.runs]
    (out / 'rules.json').write_text(json.dumps(reports, indent=1), encoding='utf-8')
    lines = []
    for report in reports:
        lines.append(f'{report["run"]}  pairs={report["pairs"]}')
        lines.append(f'  {"rule":11s}{"flaggedPx":>12s}{"rawWrong":>10s}{"repaired":>10s}{"left":>8s}{"falseKill":>11s}{"touched":>9s}{"error":>10s}')
        for rule, v in report['rules'].items():
            lines.append(f'  {rule:11s}{v["flaggedPx"]:12d}{v["rawWrong"]:10d}{v["repaired"]:10d}{v["left"]:8d}'
                         f'{v["falseKill"]:11d}{v["touched"]:9d}{v["error"] / max(report["pairs"], 1):10.2f}')
    (out / 'rules.txt').write_text('\n'.join(lines) + '\n', encoding='utf-8')
    print('\n'.join(lines))


if __name__ == '__main__':
    main()
