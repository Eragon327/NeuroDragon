"""Compare adjacent FG render inputs offline. Read-only; see --help for the ROI convention."""
import argparse
import json
from pathlib import Path
import struct

try:
    import numpy as np
except ImportError as exc:
    raise SystemExit('fg_pair needs NumPy; install it for this Python with: python -m pip install numpy') from exc

HEADER = struct.Struct('<4s7I')
LAYOUT = {'color': (10, '<f2', 4), 'depth': (41, '<f4', 1),
          'rawMv': (34, '<f2', 2), 'fgMv': (34, '<f2', 2)}


def frames(path):
    data = json.loads(path.read_text(encoding='utf-8-sig'))
    pair = data.get('frames') if isinstance(data, dict) else None
    if not isinstance(pair, list) or len(pair) != 2:
        raise ValueError('pair.json: expected exactly two frames, previous first')
    for i, f in enumerate(pair):
        label = f'pair.json frames[{i}]'
        if not isinstance(f, dict):
            raise ValueError(f'{label}: expected an object')
        for key in ('frame', 'sr', 'taa', 'gen', 'token'):
            if type(f.get(key)) is not int or f[key] < 0:
                raise ValueError(f'{label}.{key}: expected nonnegative integer')
        if type(f.get('reset')) is not bool:
            raise ValueError(f'{label}.reset: expected boolean')
        size = f.get('render')
        if not isinstance(size, list) or len(size) != 2 or not all(type(v) is int and v > 0 for v in size):
            raise ValueError(f'{label}.render: expected positive [width,height]')
        for key, n in [('jitter', 2), ('clipToPrev', 16)]:
            a = f.get(key)
            if not isinstance(a, list) or len(a) != n or not all(type(v) in (int, float) for v in a):
                raise ValueError(f'{label}.{key}: expected {n} numbers')
            if not np.isfinite(np.array(a, dtype=float)).all():
                raise ValueError(f'{label}.{key}: non-finite value')
        if np.linalg.matrix_rank(np.reshape(f['clipToPrev'], (4, 4))) < 4:
            raise ValueError(f'{label}.clipToPrev: singular matrix')
    prev, cur = pair
    for key in ('frame', 'sr', 'taa'):
        if cur[key] != prev[key] + 1:
            raise ValueError(f'nonconsecutive {key}: {prev[key]} -> {cur[key]}')
    if prev['gen'] != cur['gen'] or prev['render'] != cur['render'] or cur['reset'] or prev['token'] == cur['token']:
        raise ValueError('invalid pair: generation/size change, current reset, or repeated SL token')
    return pair


def texture(path, kind, size):
    fmt, dtype, channels = LAYOUT[kind]
    with path.open('rb') as file:
        h = file.read(HEADER.size)
        if len(h) != HEADER.size:
            raise ValueError(f'{path.name}: truncated NDRW header')
        magic, version, w, height, actual, pitch, bpp, _ = HEADER.unpack(h)
        if (magic, version) != (b'NDRW', 1) or [w, height] != size or actual != fmt:
            raise ValueError(f'{path.name}: expected NDRW v1, size={size}, format={fmt}; got {HEADER.unpack(h)}')
        dt = np.dtype(dtype)
        if bpp != dt.itemsize * channels or pitch < w*bpp:
            raise ValueError(f'{path.name}: invalid bpp={bpp} or row pitch={pitch}')
        total = file.seek(0, 2) - HEADER.size
        if total not in ((height-1)*pitch+w*bpp, height*pitch):
            raise ValueError(f'{path.name}: invalid payload length {total} for pitch {pitch}')
        buf = np.memmap(file, mode='r', dtype='u1', offset=HEADER.size, shape=(total,))
    return np.ndarray((height, w, channels), dtype=dt, buffer=buf, strides=(pitch, bpp, dt.itemsize))


def color_error(previous, target, x, y, valid):
    h, w = previous.shape[:2]
    # Allow roundoff in the NDC -> pixel round trip at exact edge centers only.
    valid = valid & np.isfinite(x) & np.isfinite(y) & (x >= -1e-8) & (x <= w-1+1e-8) & (y >= -1e-8) & (y <= h-1+1e-8)
    x, y = (np.where(valid, a, 0).clip(0, limit-1) for a, limit in ((x, w), (y, h)))
    x0, y0 = x.astype(np.intp), y.astype(np.intp)
    fx, fy = x-x0, y-y0
    result = np.zeros_like(target, dtype=float)
    for yy, wy in [(y0, 1-fy), (np.minimum(y0+1, h-1), fy)]:
        for xx, wx in [(x0, 1-fx), (np.minimum(x0+1, w-1), fx)]:
            weight = (wy*wx)[..., None]
            rgb = previous[yy, xx, :3]
            result += weight * np.where(weight > 0, rgb, 0.)
    err = np.abs(result-target).mean(axis=-1)
    return err, valid & np.isfinite(err)


def analyze(directory, roi=None, *, non_far_only=False):
    directory = Path(directory)
    prev, cur = frames(directory/'pair.json')
    def load(f):
        return {k: texture(directory/f"{f['frame']}-{k}.ndrw", k, f['render']) for k in LAYOUT}
    old, new = load(prev), load(cur)  # validate all eight textures, even those not sampled
    w, h = cur['render']
    left, top, right, bottom = roi if roi is not None else (0, 0, w, h)
    if not (0 <= left < right <= w and 0 <= top < bottom <= h):
        raise ValueError(f'ROI must lie within [0,{w}) x [0,{h}) and be nonempty')
    methods = ('inPlace', 'matrix', 'rawMv', 'fgMv')
    sums, counts = dict.fromkeys(methods, 0.), dict.fromkeys(methods, 0)
    common_count = 0
    speeds = [] if non_far_only else None
    mat = np.reshape(cur['clipToPrev'], (4, 4))
    for row in range(top, bottom, 128):
        s = np.s_[row:min(row+128, bottom), left:right]
        y, x = np.mgrid[s].astype(float)
        target = new['color'][s][..., :3].astype(float)
        z = new['depth'][s][..., 0].astype(float)
        # D3D pixel centers, top-left origin, device Z (not linearized), row vectors.
        clip = np.stack((2*(x+.5)/w-1, 1-2*(y+.5)/h, z, np.ones_like(z)), axis=-1)
        with np.errstate(invalid='ignore', divide='ignore', over='ignore'):
            p = clip @ mat
            denom = p[..., 3]
            pz = p[..., 2]/denom
            valid = (z >= 0) & (z <= 1) & (denom > 0) & (pz >= 0) & (pz <= 1)
            coords = {'inPlace': (x, y, True), 'matrix': ((p[..., 0]/denom+1)*w/2-.5, (1-p[..., 1]/denom)*h/2-.5, valid)}
            for k in ('rawMv', 'fgMv'):
                mv = new[k][s]
                coords[k] = x+mv[..., 0], y+mv[..., 1], True
            errors = {k: color_error(old['color'], target, *coords[k]) for k in methods}
        common = np.logical_and.reduce([v for _, v in errors.values()])
        if non_far_only:
            common &= (z >= 0) & (z < 1)
            if common.any():
                mv = new['fgMv'][s][common].astype(float)
                speeds.append(np.hypot(mv[:, 0], mv[:, 1]))
        common_count += int(common.sum())
        for k, (e, mask) in errors.items():
            counts[k] += int(mask.sum())
            sums[k] += float(e[common].sum())
    area = (right-left)*(bottom-top)
    non_far = [int(np.count_nonzero((z >= 0) & (z < 1))) for z in
               (sample['depth'][top:bottom, left:right, 0] for sample in (old, new))]
    detail = {}
    if non_far_only:
        speed = float(np.median(np.concatenate(speeds))) if speeds else None
        eligible = non_far[0] > 0 and common_count > area/2 and speed is not None and speed > 10
        agrees = sums['matrix'] <= 1.5*sums['fgMv'] and sums['matrix'] < sums['inPlace']
        detail = dict(sampleMask='current non-far and valid for every method', commonMedianFgSpeedPx=speed,
                      cartCriterion='inconclusive' if not eligible else ('meets' if agrees else 'misses'))
    return {**detail, 'nonFarDepthPixels': non_far, 'hasCurrentSceneDepth': non_far[1] > 0,
            'frames': [prev['frame'], cur['frame']], 'render': [w,h], 'roiXYXY': [left,top,right,bottom],
            'roiPixels': area, 'commonPixels': common_count, 'commonCoverage': common_count/area,
            'validPixels': counts, 'commonLinearRgbMAE': {k: s/common_count if common_count else None for k,s in sums.items()},
            'jitterPixels': [prev['jitter'], cur['jitter']],
            'interpretation': 'Current -> previous, bilinear RGB; no added jitter correction or occlusion rejection. Residuals alone do not identify a cause.'}


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('capture', type=Path)
    cli.add_argument('--roi', type=int, nargs=4, metavar=('X0','Y0','X1','Y1'), help='render pixels, top-left origin, end exclusive')
    cli.add_argument('--cart-criterion', action='store_true', help='EXP-0234: score non-far common pixels in the preregistered 1080p cart ROI')
    args = cli.parse_args()
    try:
        if args.cart_criterion:
            if args.roi or frames(args.capture/'pair.json')[1]['render'] != [1920, 1080]:
                raise ValueError('cart criterion requires 1920x1080 and the fixed ROI, no --roi override')
            args.roi = (1100, 903, 1430, 1040)
        print(json.dumps(analyze(args.capture, args.roi, non_far_only=args.cart_criterion), indent=2, allow_nan=False))
    except (ValueError, OSError, OverflowError) as exc:
        cli.exit(2, f'fg_pair: {exc}\n')


if __name__ == '__main__':
    main()
