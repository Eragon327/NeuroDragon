"""Offline tests for the FG MV rule scorer on a synthetic recorder run; no game or GPU."""
import json
from pathlib import Path
import sys
import tempfile
import unittest

import numpy as np
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import fg_mv_rules

W, H = 256, 160           # stored size; render size is twice that
# A camera-relative view-projection taken from a real frame (EXP-0240 seq 8288).
MATRIX = [-0.755670607, 0.226360828, 0.466124475, 0.466119796, 0, 1.46856487, -0.300771058, -0.300768048,
          0.423342735, 0.404056162, 0.832036436, 0.832028091, 0, 0, -0.0250002481, 0]


def texture(seed):
    rng = np.random.default_rng(seed)
    coarse = rng.random((H // 4 + 2, W // 4 + 2))
    return np.kron(coarse, np.ones((4, 4)))[:H, :W]


class RulesTest(unittest.TestCase):
    """Still camera. One object moves 120 render px with a correct vector (out of the block
    search's reach), one region does not move but carries a garbage vector."""

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.run = Path(tmp.name)
        background, mover, cart = texture(1), texture(2), texture(3)
        frames, index = [], []
        for i in range(2):
            lum = background.copy()
            x0 = 40 + 60 * i                      # 60 stored px = 120 render px per frame
            lum[32:64, x0:x0 + 48] = mover[32:64, 40:88]
            lum[112:144, 96:192] = cart[112:144, 96:192]
            mv = np.zeros((H, W, 2), np.float16)
            mv[32:64, x0:x0 + 48] = (-120, 0)     # current -> previous
            mv[112:144, 96:192] = (3000, 1500)
            colour = np.repeat((lum * 255).astype(np.uint8)[..., None], 3, -1)
            depth = np.full((H, W), 0.99, np.float32)
            frames.append(colour.tobytes() + depth.tobytes() + mv.tobytes())
            index.append(dict(i=i, seq=100 + i, reset=False, render=[2 * W, 2 * H], camera=[0, 64, 0, 0, 64, 0],
                              current=MATRIX, previous=MATRIX, forward=[0, 0, 1]))
        (self.run / 'frames.bin').write_bytes(b''.join(frames))
        (self.run / 'index.jsonl').write_text('\n'.join(json.dumps(m) for m in index), encoding='utf-8')
        (self.run / 'header.json').write_text(json.dumps(dict(width=W, height=H, frameBytes=len(frames[0]))), encoding='utf-8')

    def test_scores(self):
        report = fg_mv_rules.score_run(self.run)
        self.assertEqual(report['pairs'], 1)
        rules = report['rules']
        # 12 tiles of garbage (96x32 stored px) plus the one tile the mover uncovered: no
        # vector can explain a disocclusion, so that tile stays wrong under every rule.
        self.assertEqual(rules['raw']['rawWrong'], 13)
        self.assertEqual(rules['raw']['repaired'], 0)
        self.assertEqual(rules['raw']['falseKill'], 0)
        for rule in ('current', 'colour', 'colour-cam', 'offscreen'):
            self.assertEqual(rules[rule]['repaired'], 12, rule)
            self.assertEqual(rules[rule]['left'], 1, rule)
        self.assertGreater(rules['current']['falseKill'], 0)     # 120 px > 96: the mover is zeroed
        self.assertEqual(rules['colour']['falseKill'], 0)        # its colour verifies, so it stays
        self.assertEqual(rules['offscreen']['falseKill'], 0)
        self.assertEqual(rules['nonfinite']['flaggedPx'], 0)

    def test_camera_mv_is_zero_for_a_still_camera(self):
        meta = dict(render=[2 * W, 2 * H], camera=[0, 64, 0, 0, 64, 0], current=MATRIX, previous=MATRIX)
        cam = fg_mv_rules.camera_mv(meta, np.full((H, W), 0.99, np.float32), W, H)
        self.assertLess(float(np.nanmax(np.abs(cam))), 0.05)


if __name__ == '__main__':
    unittest.main()
