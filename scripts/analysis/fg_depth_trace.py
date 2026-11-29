"""Summarize DSV evidence up to one FG capture (identities are local to a process)."""
import argparse
import json
import re
from pathlib import Path


def summarize(log, before, width, height):
    candidates, views, binds = [], {}, []
    changes = []
    pick = None
    for n, line in enumerate(log.splitlines(), 1):
        if f'pair capture: manifest=true frames={before},' in line:
            return dict(frame=before, captureLine=n, observedMatchingDsvs=candidates, lastPick=pick,
                        recordedSceneBinds=binds, observedHandleReassignments=changes,
                        note='Mappings apply at the logged bind, not necessarily at execution or capture. Missing binds are unknown.')
        m = re.search(r'\[vv\] dsv res=(0x\w+) (\d+)x(\d+) fmt=(\d+)', line)
        if m and (int(m[2]), int(m[3])) == (width, height):
            candidates.append(dict(line=n, resource=m[1], format=int(m[4])))
        m = re.search(r'depth view: handle=(0x\w+) resource=(0x\w+)', line)
        if m:
            previous = views.get(m[1])
            if previous is not None and previous != m[2]:
                changes.append(dict(line=n, handle=m[1], previous=previous, resource=m[2]))
            views[m[1]] = m[2]
        m = re.search(r'scene color bind: gen=(\d+) color=(0x\w+) dsv=(0x\w+)', line)
        if m:
            binds.append(dict(line=n, gen=int(m[1]), color=m[2], handle=m[3], observedResource=views.get(m[3])))
        m = re.search(r'depth pick: gen=(\d+) color=(0x\w+) selected=(0x\w+) candidates=(\d+)', line)
        if m:
            pick = dict(line=n, gen=int(m[1]), color=m[2], resource=m[3], count=int(m[4]))
    raise ValueError('requested capture marker not found')


if __name__ == '__main__':
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('log', type=Path)
    cli.add_argument('pair', type=Path)
    args = cli.parse_args()
    frame = json.loads(args.pair.read_text())['frames'][0]
    print(json.dumps(summarize(args.log.read_text(encoding='utf8', errors='replace'), frame['frame'], *frame['render']), indent=2))
