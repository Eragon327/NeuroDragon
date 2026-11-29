"""EXP-0235: compare both full-resolution depth snapshots for each captured real frame."""
import argparse
import json
from pathlib import Path

import numpy as np
from fg_pair import frames, texture


def compare(directory):
    directory = Path(directory)
    rows = []
    for record in frames(directory / 'pair.json'):
        frame = record['frame']
        early, late = (texture(directory / f'{frame}-{name}.ndrw', 'depth', record['render'])[..., 0]
                       for name in ('prepDepth', 'depth'))
        invalid = [int(np.count_nonzero(~np.isfinite(z) | (z < 0) | (z > 1))) for z in (early, late)]
        far = [int(np.count_nonzero(z == 1)) for z in (early, late)]
        changed = int(np.count_nonzero(early.view('<u4') != late.view('<u4')))
        if any(invalid):
            outcome = 'invalid-depth'
        elif far[1] != late.size:
            outcome = 'late-not-all-far'
        elif far[0] == early.size:
            outcome = 'already-all-far-after-prep'
        else:
            outcome = 'became-all-far-after-prep'
        rows.append(dict(frame=frame, pixels=late.size, earlyFar=far[0], lateFar=far[1],
                         earlyInvalid=invalid[0], lateInvalid=invalid[1], bitDifferences=changed, outcome=outcome))
    return rows


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('capture', type=Path)
    args = parser.parse_args()
    try:
        print(json.dumps(compare(args.capture), indent=2))
    except (ValueError, OSError) as exc:
        parser.exit(2, f'fg_prep_compare: {exc}\n')
