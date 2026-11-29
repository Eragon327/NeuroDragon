"""Offline tests for the FG capture analyzer; no game, GPU or flow ledger needed."""
import json
from pathlib import Path
import struct
import sys
import tempfile
import unittest

import numpy as np
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import fg_pair


class PairTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        w, h = 8, 6
        y, x = np.mgrid[:h, :w]
        mat = np.eye(4)
        # At z=0.5, sample the previous image one pixel right, half a pixel up.
        # Put X offset in the depth coefficient to detect transposition or NDC Z mistakes.
        mat[2, 0], mat[3, 1] = 4/w, 1/h
        self.frames = [dict(frame=40+i, sr=10+i, taa=3+i, gen=9, token=12+i, reset=False,
                            render=[w,h], jitter=[0,0], clipToPrev=(mat if i else np.eye(4)).ravel().tolist()) for i in range(2)]
        self.manifest()
        for i in range(2):
            r, g = x+i, y-i*.5
            self.tex(40+i, 'color', np.stack([r, g, 3*r+2*g, 0*x+i], axis=-1).astype('<f2'),10,i)
            self.tex(40+i, 'depth', (.5+0*x).astype('<f4')[...,None],41,i)
            mv = np.stack([0*x+1,0*y-.5],axis=-1).astype('<f2')
            self.tex(40+i, 'rawMv', mv,34,i)
            self.tex(40+i, 'fgMv', -mv,34,i)

    def manifest(self):
        (self.root/'pair.json').write_text(json.dumps({'frames':self.frames}),encoding='utf8')

    def tex(self, frame, kind, array, fmt, full):
        h,w,c = array.shape
        bpp = array.itemsize*c
        pitch = w*bpp+16
        with (self.root/f'{frame}-{kind}.ndrw').open('wb') as f:
            f.write(struct.pack('<4s7I',b'NDRW',1,w,h,fmt,pitch,bpp,0))
            for i, row in enumerate(array):
                f.write(row.tobytes())
                if i+1 < h or full:
                    f.write(bytes([255])*16)

    def test_shifted_fractional_reprojection(self):
        out = fg_pair.analyze(self.root)
        self.assertEqual(out['commonPixels'], 24)  # intersection excludes each 1px border
        self.assertEqual(out['commonCoverage'], .5)
        self.assertEqual(out['validPixels'], {'inPlace':48,'matrix':35,'rawMv':35,'fgMv':35})
        scores = out['commonLinearRgbMAE']
        self.assertAlmostEqual(scores['matrix'],0)
        self.assertAlmostEqual(scores['rawMv'],0)
        self.assertAlmostEqual(scores['inPlace'],(1+.5+2)/3)
        self.assertAlmostEqual(scores['fgMv'],2*scores['inPlace'])
        self.assertEqual(fg_pair.analyze(self.root,(1,1,7,5))['commonCoverage'],1)

    def test_prep_witness(self):
        from fg_prep_compare import compare
        with self.assertRaises(FileNotFoundError):
            compare(self.root)
        far = np.ones((6, 8, 1), dtype='<f4')
        for frame in (40, 41):
            self.tex(frame, 'depth', far, 41, False)
            self.tex(frame, 'prepDepth', far, 41, True)
        early = far.copy()
        early[2, 3] = .25
        self.tex(41, 'prepDepth', early, 41, True)
        a, b = compare(self.root)
        self.assertEqual((a['outcome'], a['bitDifferences']), ('already-all-far-after-prep', 0))
        self.assertEqual((b['outcome'], b['bitDifferences']), ('became-all-far-after-prep', 1))
        self.tex(41, 'depth', early, 41, False)
        self.assertEqual(compare(self.root)[1]['outcome'], 'late-not-all-far')
        early[2, 3] = np.nan
        self.tex(41, 'prepDepth', early, 41, True)
        self.assertEqual(compare(self.root)[1]['outcome'], 'invalid-depth')

    def test_empty_common_roi(self):
        out = fg_pair.analyze(self.root,(0,0,1,1))
        self.assertEqual(out['commonPixels'],0)
        self.assertTrue(all(v is None for v in out['commonLinearRgbMAE'].values()))
        with self.assertRaisesRegex(ValueError,'ROI'):
            fg_pair.analyze(self.root,(0,0,9,52))

    def test_corrupt_streams(self):
        path = self.root/'40-depth.ndrw'  # even unused previous depth must match the contract
        data = path.read_bytes()
        for bad in [data[:10],data[:-1],data+b'extra',b'BAD!'+data[4:],data[:16]+bytes(4)+data[20:],
                    data[:8]+bytes(4)+data[12:],data[:20]+bytes(4)+data[24:],data[:24]+bytes(4)+data[28:]]:
            with self.subTest(length=len(bad)):
                path.write_bytes(bad)
                with self.assertRaisesRegex(ValueError,'40-depth.ndrw'):
                    fg_pair.analyze(self.root)
        path.unlink()
        with self.assertRaisesRegex(FileNotFoundError,'40-depth.ndrw'):
            fg_pair.analyze(self.root)

    def test_metadata(self):
        f = self.frames[1]
        for k,v in [('frame',43),('taa',8),('sr',9),('gen',77),('token',12),('reset',True),('render',[0,6]),
                    ('clipToPrev',[0]*16),('clipToPrev',[float('nan')]*16),('jitter',[1]),('reset',0)]:
            with self.subTest(key=k):
                original = f[k]
                f[k] = v
                self.manifest()
                with self.assertRaises(ValueError):
                    fg_pair.analyze(self.root)
                f[k] = original


if __name__ == '__main__':
    unittest.main()
