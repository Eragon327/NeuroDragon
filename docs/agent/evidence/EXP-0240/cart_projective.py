"""EXP-0240 independent offline probe. Fit on alternate pixels, test withheld pixels.
Usage: python cart_projective.py <main worktree> <FGRec run directory>
"""
import sys
from pathlib import Path
import numpy as np
sys.path.insert(0,str(Path(sys.argv[1])/'scripts/agentflow'))
from fg_rec import Run
r=Run(sys.argv[2]); sat=65504
print('seq,large,large_clipped,patches,median_holdout_error_affine_px,median_holdout_error_projective_px,median_heldout_motion_px')
for m in r.meta:
    _,z,v=r.frame(m['i']); mag=np.linalg.norm(v,axis=-1); big=mag>480
    if not np.any(big): continue
    clip=(abs(v)>=sat).any(axis=-1); errs=[]
    # Fixed non-overlapping 32x32 recorded-pixel tiles, only unclipped outliers.
    for y,x in sorted(set(zip(*(np.array(np.nonzero(big))//32)))):
        yy,xx=np.nonzero((big&~clip)[y*32:y*32+32,x*32:x*32+32]);
        if len(xx)<400: continue
        xy=np.stack([(xx-16)/16,(yy-16)/16,np.ones_like(xx)],axis=1); p=xy[:,:2]; test=(xx+yy)%2==1
        if test.sum()<100 or (~test).sum()<100: continue
        vel=v[yy+y*32,xx+x*32].astype(float); dst=p+vel/32; a,b=dst.T; O=xy*0
        A=np.stack([np.column_stack([xy,O,-p*a[:,None]]),np.column_stack([O,xy,-p*b[:,None]])],axis=1)
        h=np.linalg.lstsq(A[~test].reshape(-1,8),dst[~test].ravel(),rcond=None)[0]; aff=np.linalg.lstsq(xy[~test],dst[~test],rcond=None)[0]
        proj=xy[test]@h[:6].reshape(2,3).T/(1+p[test]@h[6:])[:,None]; norm=lambda d: np.median(np.linalg.norm(d,axis=1)); errs.append([32*norm(xy[test]@aff-dst[test]),32*norm(proj-dst[test]),norm(vel[test])]);
    print(m['seq'],big.sum(),(big&clip).sum(),len(errs),*(np.round(np.median(errs,axis=0),2) if errs else []),sep=',')
