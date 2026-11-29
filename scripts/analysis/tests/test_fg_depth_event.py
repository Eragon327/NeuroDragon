"""Offline regression for the FG event-grid decision (no GPU or game needed)."""
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from fg_depth_event import compare_grid


class GridTests(unittest.TestCase):
    def run_grid(self, fn):
        return compare_grid([3, 7], 19, 11, fn)

    def test_all_far_vs_one_nonfar(self):
        points = {3: [], 7: []}
        def sample(r, x, y):
            points[r].append((x, y))
            return 0.5 if r == 7 and len(points[r]) == 1 else 1
        result = self.run_grid(sample)
        self.assertTrue(result['selectedGridFarOtherNonFar'])
        self.assertEqual(points[3], points[7])
        self.assertEqual(len(set(points[3])), 64)
        self.assertTrue(all(0 <= x < 19 and 0 <= y < 11 for x, y in points[3]))

    def test_negative_and_invalid_controls(self):
        for a, b in [(1, 1), (.4, .3), (.4, 1), (float('nan'), .4), (1, float('inf')), (1, -1)]:
            with self.subTest(a=a, b=b):
                self.assertFalse(self.run_grid(lambda r, x, y: a if r == 3 else b)['selectedGridFarOtherNonFar'])

    def test_reject_duplicate(self):
        with self.assertRaises(ValueError):
            compare_grid([1, 1], 8, 8, lambda *_: 1)


if __name__ == '__main__':
    unittest.main()
