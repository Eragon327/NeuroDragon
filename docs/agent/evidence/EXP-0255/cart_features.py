"""Independent SIFT matches on inspected near cart interior, bidirectional ratio test."""
import sys
from pathlib import Path
sys.path.insert(0,str(Path('scripts/analysis').resolve()))
import cv2 as cv
import numpy as np
from fg_rec import Run
r=Run(sys.argv[1]); sf=cv.SIFT_create(contrastThreshold=.012); bf=cv.BFMatcher();
def features(i):
    c,d,m=r.frame(i); k,v=sf.detectAndCompute(cv.cvtColor(c,cv.COLOR_RGB2GRAY),None); return k,v,d,m,c
for i in (34,35,36,37):
    a,va,da,_,ca=features(i-1); b,vb,db,m,cb=features(i)
    def ratio(x,y): return {u.queryIdx:u.trainIdx for u,v in bf.knnMatch(x,y,k=2) if u.distance<.7*v.distance}
    forward,back=ratio(vb,va),ratio(va,vb); rows=[]
    for j,l in forward.items():
        if back.get(l)!=j:continue
        x,y=map(round,b[j].pt); X,Y=map(round,a[l].pt)
        if not (y>300 and 50<x<650 and db[y,x]<.981 and abs(db[y,x]-da[Y,X])<.003):continue
        # Blue metal at both ends; exclude foreground silhouettes by 7x7 depth range.
        if not all(int(c[yy,xx,2])>int(c[yy,xx,0])+5 and np.ptp(d[yy-3:yy+4,xx-3:xx+4])<.003 for c,d,yy,xx in [(ca,da,Y,X),(cb,db,y,x)]):continue
        u,v=m[y,x]/2; rows.append((x,y,X,Y,round(float(u),1),round(float(v),1),round(float(np.hypot(x+u-X,y+v-Y)),1)))
    if i==35:
        for x,y,X,Y,u,v,g in sorted(set(rows)):
            mx,my=round(x+u),round(y+v); print('xy',x,y,'z',db[y,x],da[Y,X],'rgbMatchMAE',np.abs(cb[y,x].astype(float)-ca[Y,X]).mean(),'rawTarget',mx,my,'rgbRawMAE',np.abs(cb[y,x].astype(float)-ca[my,mx]).mean() if 0<=mx<r.w and 0<=my<r.h else 'outside')
    print(r.meta[i]['seq'],len(rows),sorted(set(rows),key=lambda k:-k[-1])[:6])
