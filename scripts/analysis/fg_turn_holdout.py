"""EXP-0256: held-out cart landmarks, independently fitted MV pose and colour+depth pose."""
import sys
from pathlib import Path
import numpy as np
from fg_actor_pose import fit_frame
from fg_rec import Run

r=Run(sys.argv[1]); seq=13429; i=r.by_seq[seq]; _,d,m=r.frame(i); _,old,_=r.frame(i-1); meta=r.meta[i]; W,H=meta['render']; k=W/r.w
xy=np.array([[558,381],[593,353],[590,379],[606,325]])
prev=np.array([[406,416],[439,378],[442,402],[452,345]])
class Held:
    meta=r.meta; by_seq=r.by_seq; w=r.w; h=r.h
    def frame(self,i):
        c,d,m=r.frame(i); d=d.copy()
        for x,y in xy: d[y-12:y+13,x-12:x+13]=1
        return c,d,m
f=fit_frame(Held(),seq,np.random.default_rng(0)); print('train pixels, consensus fraction, singular values, yaw, translation:',f['pixels'],f['frac'],f['singular'],f['yaw'],f['translation'])
def unproject(xy,z,M):
    x,y=xy.T; a=np.c_[2*(k*x+.5)/W-1,1-2*(k*y+.5)/H,z,np.ones(len(x))]@np.linalg.inv(M); return a[:,:3]/a[:,3:]
M=np.reshape(meta['current'],(4,4)); P=np.reshape(meta['previous'],(4,4)); X=unproject(xy,d[xy[:,1],xy[:,0]],M); Y=unproject(prev,old[prev[:,1],prev[:,0]],P)
def project(X):
    q=np.c_[X,np.ones(len(X))]@P; return np.c_[((q[:,0]/q[:,3]+1)*W/2-.5)/k,((1-q[:,1]/q[:,3])*H/2-.5)/k]
raw=xy+m[xy[:,1],xy[:,0]]/k; Xp=X@f['linear']+f['translation']; pred=project(Xp)
print('held model-to-raw px',np.linalg.norm(raw-pred,axis=1)); print('held model-to-colour px',np.linalg.norm(prev-pred,axis=1)); print('3D model - observed prev position, blocks:\n',Xp-Y)
# Fit yaw about world up, with a free translation, to colour+depth only.
a=X[:,[0,2]]; b=Y[:,[0,2]]; a=a-a.mean(0); b=b-b.mean(0); ang=np.arctan2(np.sum(a[:,1]*b[:,0]-a[:,0]*b[:,1]),np.sum(a*b)); c,s=np.cos(ang),np.sin(ang); R=np.array([[c,0,-s],[0,1,0],[s,0,c]]); t=(Y-X@R).mean(0); print('colour/depth yaw, translation, residual blocks',np.rad2deg(ang),t,np.linalg.norm(X@R+t-Y,axis=1)); print('translation-only refit with engine rotation, residual px',np.linalg.norm(project(X@f['linear']+(Y-X@f['linear']).mean(0))-prev,axis=1))
