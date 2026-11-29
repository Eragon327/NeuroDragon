"""Tabulate the FG MV sanitiser's 2 s windows from game logs (plain or .gz).

    python scripts/analysis/fg_sanitize_windows.py <log> [...] --out <dir>
        -> windows.tsv (one row per `[fg] mv sanitize: window`, joined with the preceding
           `[fg] diag shift: window` of the same session) and summary.txt

Each window is classed by what the camera did in it, from the logged origin delta:
    still  no frame moved          walk   mean delta < 0.1 block/frame
    ride   mean delta >= 0.1       jump   peak delta >= 1 block in one frame
`rot` is set when the two reprojection candidates disagreed on > 5e6 pixels, which only
happens while the camera turns. Read-only on the logs.
"""
import argparse
import gzip
import re
from collections import defaultdict
from pathlib import Path

SANITIZE = re.compile(
    r'\[(\S+) (\S+) \w+\]\[NeuroDragon\] \[fg\] mv sanitize: window frames=(\d+) flaggedFrames=(\d+) '
    r'maxFlaggedPx=(\d+) meanFlaggedPx=(\d+) noMatrix=(\d+) floor=\d+(?: onlyA=(\d+) onlyB=(\d+))?')
SHIFT = re.compile(r'\[fg\] diag shift: window mode=\d scale=\S+ frames=(\d+) moving=(\d+) meanDelta=(\S+) peakDelta=(\S+)')
SIZE = re.compile(r'\[fg\] mv sanitize: active size=(\d+)x(\d+)')
ROTATING = 5_000_000


def motion_class(shift):
    if shift is None:
        return 'unknown'
    _, moving, mean, peak = shift
    if peak >= 1.0:
        return 'jump'
    if mean >= 0.1:
        return 'ride'
    return 'walk' if moving else 'still'


def windows(path):
    opener = gzip.open if path.suffix == '.gz' else open
    shift = None
    with opener(path, 'rt', encoding='utf-8', errors='replace') as handle:
        for line in handle:
            if 'diag shift: window' in line:
                m = SHIFT.search(line)
                if m:
                    shift = (int(m.group(1)), int(m.group(2)), float(m.group(3)), float(m.group(4)))
            elif 'mv sanitize: window' in line:
                m = SANITIZE.search(line)
                if m:
                    yield dict(log=path.name, date=m.group(1), time=m.group(2), frames=int(m.group(3)),
                               flagged_frames=int(m.group(4)), max_px=int(m.group(5)), mean_px=int(m.group(6)),
                               no_matrix=int(m.group(7)), only_a=int(m.group(8) or 0), only_b=int(m.group(9) or 0),
                               motion=motion_class(shift), mean_delta=shift[2] if shift else '',
                               peak_delta=shift[3] if shift else '')


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('logs', nargs='+')
    parser.add_argument('--out', required=True)
    args = parser.parse_args()
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    rows = [row for log in sorted(args.logs) for row in windows(Path(log))]
    columns = ['log', 'date', 'time', 'frames', 'flagged_frames', 'max_px', 'mean_px', 'no_matrix', 'only_a', 'only_b',
               'motion', 'mean_delta', 'peak_delta']
    with open(out / 'windows.tsv', 'w', encoding='utf-8', newline='\n') as handle:
        handle.write('\t'.join(columns) + '\n')
        for row in rows:
            handle.write('\t'.join(str(row[c]) for c in columns) + '\n')

    lines = [f'windows {len(rows)} from {len({r["log"] for r in rows})} logs, '
             f'{rows[0]["date"]} {rows[0]["time"]} .. {rows[-1]["date"]} {rows[-1]["time"]}' if rows else 'no windows']
    only_a, only_b = sum(r['only_a'] for r in rows), sum(r['only_b'] for r in rows)
    lines.append(f'onlyA {only_a} onlyB {only_b} ratio {only_a / only_b:.1f}' if only_b else f'onlyA {only_a} onlyB 0')
    turning = [r for r in rows if r['only_a'] + r['only_b'] > ROTATING]
    lines.append(f'turning windows {len(turning)}: onlyA > 10*onlyB in {sum(r["only_a"] > 10 * r["only_b"] for r in turning)}, '
                 f'onlyB > onlyA in {sum(r["only_b"] > r["only_a"] for r in turning)}')
    million = [r for r in rows if r['max_px'] >= 1_000_000]
    lines.append(f'windows with maxFlaggedPx >= 1e6: {len(million)}')
    for r in million:
        lines.append(f'  {r["log"]} {r["time"]} max_px={r["max_px"]} flagged_frames={r["flagged_frames"]}/{r["frames"]} '
                     f'motion={r["motion"]} peak_delta={r["peak_delta"]} only_a={r["only_a"]}')
    lines.append('by camera motion: windows / with any flag / with >30% of frames flagged / largest single-frame flag')
    groups = defaultdict(list)
    for r in rows:
        groups[(r['motion'], 'rot' if r['only_a'] + r['only_b'] > ROTATING else 'norot')].append(r)
    for key in sorted(groups):
        g = groups[key]
        lines.append(f'  {key[0]:8s}{key[1]:6s} {len(g):6d} {sum(r["flagged_frames"] > 0 for r in g):6d} '
                     f'{sum(r["frames"] and r["flagged_frames"] / r["frames"] > 0.3 for r in g):6d} {max(r["max_px"] for r in g):9d}')
    (out / 'summary.txt').write_text('\n'.join(lines) + '\n', encoding='utf-8')
    print('\n'.join(lines))


if __name__ == '__main__':
    main()
