"""Describe non-far depth support without inferring which object wrote it."""
import argparse
import json
from pathlib import Path

import numpy as np
from fg_pair import frames, texture


def support(z):
    valid = np.isfinite(z) & (z >= 0) & (z <= 1)
    y, x = np.nonzero(valid & (z < 1))
    return dict(pixels=z.size, invalid=int(z.size-np.count_nonzero(valid)), nonFar=int(x.size),
                bboxXYXY=[int(x.min()), int(y.min()), int(x.max()+1), int(y.max()+1)] if x.size else None,
                upperHalf=int(np.count_nonzero(y < z.shape[0]//2)),
                rightLowerQuadrant=int(np.count_nonzero((y >= z.shape[0]//2) & (x >= z.shape[1]//2))))


if __name__ == '__main__':
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('capture', type=Path)
    p = cli.parse_args().capture
    print(json.dumps([dict(frame=f['frame'], **support(texture(p/f"{f['frame']}-depth.ndrw", 'depth', f['render'])[..., 0]))
                      for f in frames(p/'pair.json')], indent=2))
