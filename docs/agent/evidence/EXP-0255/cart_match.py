"""EXP-0255: independent, bidirectional texture correspondences inside the inspected cart ROI (stored pixels)."""
import sys
from pathlib import Path
import cv2 as cv
import numpy as np
sys.path.insert(0,str(Path('scripts/analysis').resolve()))
from fg_rec import Run
r=Run(sys.argv[1]); i=35
old,do,_=r.frame(i-1); cur,dc,mv=r.frame(i)
a,b=[cv.cvtColor(pic,cv.COLOR_RGB2GRAY) for pic in (old,cur)]
def match(image,template):
    s=cv.matchTemplate(image,template,cv.TM_CCOEFF_NORMED); y,x=np.unravel_index(s.argmax(),s.shape); best=s[y,x]; s[max(0,y-7):y+8,max(0,x-7):x+8]=-1
    return x+8,y+8,best,best-s.max()
for y in range(375,507,12):
    for x in range(200,603,16):
        # Stay inside the visible metal, below the rim, away from the hand and front corner.
        if y<477-(x-200)*.25: continue
        t=b[y-8:y+9,x-8:x+9];
        if t.std()<3:continue
        X,Y,s,g=match(a,t)
        if s<.90 or g<.03 or abs(do[Y,X]-dc[y,x])>.003:continue
        rx,ry,ss,gg=match(b,a[Y-8:Y+9,X-8:X+9]);
        if np.hypot(rx-x,ry-y)>2 or ss<.90 or gg<.03:continue
        u,v=mv[y,x]/2; print(f'seq={r.meta[i]["seq"]} xy={x},{y} match={X},{Y} NCC={s:.3f}/{ss:.3f} z={dc[y,x]:.5f}/{do[Y,X]:.5f} matchDelta={X-x},{Y-y} rawDelta={u:.1f},{v:.1f} gap={np.hypot(u-(X-x),v-(Y-y)):.1f}')
