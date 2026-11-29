"""Per recorded frame: how many pixels carry an implausibly large engine MV, and where."""
import json
import sys
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(sys.argv[1]) / 'scripts/agentflow'))
from fg_rec import Run  # noqa: E402

run = Run(sys.argv[2])
rows = []
for m in run.meta:
    color, depth, mv = run.frame(m['i'])
    mag = np.hypot(mv[..., 0], mv[..., 1])
    finite = np.isfinite(mag)
    big = finite & (mag > 480)
    mid = finite & (mag > 128) & ~big
    ys, xs = np.nonzero(big)
    rows.append(dict(seq=m['seq'], big=int(big.sum()), mid=int(mid.sum()), nonfinite=int((~finite).sum()),
                     p99=float(np.percentile(mag[finite], 99)), max=float(mag[finite].max()),
                     bigDepthMed=float(np.median(depth[big])) if big.any() else None,
                     bigBox=[int(xs.min()) * 2, int(ys.min()) * 2, int(xs.max()) * 2, int(ys.max()) * 2] if big.any() else None))
out = Path(sys.argv[3])
out.write_text(json.dumps(rows, indent=0), encoding='utf-8')
withbig = [r for r in rows if r['big'] > 0]
print('frames', len(rows), 'with |mv|>480px:', len(withbig), 'nonfinite frames:', sum(r['nonfinite'] > 0 for r in rows))
runs, cur = [], []
for r in rows:
    if r['big'] > 0:
        cur.append(r['seq'])
    elif cur:
        runs.append((cur[0], cur[-1], len(cur)))
        cur = []
if cur:
    runs.append((cur[0], cur[-1], len(cur)))
print('bursts (first,last,len):', runs)
print('quiet-frame p99 median:', float(np.median([r['p99'] for r in rows if r['big'] == 0])))
for r in withbig[:8]:
    print(r)
