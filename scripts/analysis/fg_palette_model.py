"""EXP-0258: compare logged skinning poses to raw MV; test symmetry about displaced bone origin on colour."""
from pathlib import Path
import numpy as np
from fg_rec import Run
p=Path('docs/agent/evidence/EXP-0258'); r=Run(p/'45956-171752859'); tracks={}; pal={}
for l in (p/'2026-11-29.15.log').read_text(encoding='utf8').splitlines():
 if 'turnPose: ' in l or 'turnPalette: ' in l:
  d=dict(x.split('=',1) for x in l.split('Pose: ' if 'turnPose:' in l else 'Palette: ')[1].split()); g=int(d['generation']); vec=lambda k:np.fromstring(d[k],sep=','); w=vec('cur' if 'cur' in d else 'curWorld').reshape(4,3)
  if abs(w[1,1]+.0625)>1e-4:continue
  if 'cur' in d: tracks[g]=(vec('eye'),vec('step'),w,vec('sentPrev').reshape(4,3),vec('rawPrev').reshape(4,3),d['turn']=='true')
  else: pal[g]=[np.frombuffer(bytes.fromhex(d[k].split(':')[1]),'<f4').reshape(-1,4,4) for k in ('curBones','prevBones')]
gs=np.array(list(tracks)); eyes=np.array([tracks[g][0] for g in gs]); steps=np.array([tracks[g][1] for g in gs]); rows=[]
for i,m in enumerate(r.meta):
 if not i or m['reset']:continue
 cam=np.array(m['camera']); hits=gs[(np.linalg.norm(eyes+cam[:3],axis=1)<1e-4)&(np.linalg.norm(eyes-steps+cam[3:],axis=1)<1e-4)];
 if len(hits)!=1 or hits[0]-1 not in pal:continue
 g=hits[0]-1; eye,st,w,s,raw,turn=tracks[g]; bc,bp=pal[g]; c,d,v=r.frame(i); old,od,_=r.frame(i-1); y,x=np.mgrid[4:r.h:8,4:r.w:8]; mask=(d[y,x]<.98)&(y>270)&(x<665)&(c[y,x,2].astype(float)>c[y,x,0].astype(float)+5)&np.isfinite(v[y,x]).all(-1); x,y=x[mask],y[mask];
 if len(x)<30:continue
 W,H=m['render']; M=np.array(m['current']).reshape(4,4); P=np.array(m['previous']).reshape(4,4); X=np.c_[2*(2*x+.5)/W-1,1-2*(2*y+.5)/H,d[y,x],np.ones(len(x))]@np.linalg.inv(M); X=X[:,:3]/X[:,3:]; local=(X-w[3])@np.linalg.inv(w[:3]); target=np.c_[x,y]+v[y,x]/2
 def project(Y):
  q=np.c_[Y,np.ones(len(x))]@P;return np.c_[((q[:,0]/q[:,3]+1)*W/2-.5)/2,((1-q[:,1]/q[:,3])*H/2-.5)/2]
 def score(pred):
  e=np.linalg.norm(pred-target,axis=1); xx,yy=np.clip(np.rint(pred),-1,2000).astype(int).T; ok=(xx>=0)&(xx<r.w)&(yy>=0)&(yy<r.h); col=np.ones(len(x))*255; col[ok]=np.abs(old[yy[ok],xx[ok]].astype(float)-c[y[ok],x[ok]]).mean(1); same=np.zeros(len(x),bool); same[ok]=np.abs(od[yy[ok],xx[ok]]-d[y[ok],x[ok]])<.005;return [np.median(e),np.mean(e<3),np.mean(ok),np.mean(col<8),np.mean((col<8)&same)]
 bone=(local-bc[0,3,:3])@np.linalg.inv(bc[0,:3,:3])@bp[0,:3,:3]+bp[0,3,:3]; world=local@s[:3]+s[3]; base=bone@s[:3]+s[3]; shift=bp[0,3,:3]@(raw[:3]-s[:3]);
 variants=[('world',world),('bone',base),('pivot',base+shift)]
 # Also reconstruct both actual endpoints from consecutive current draws, testing the adjacent draw alignment.
 for lag in (-1,0,1,2):
  h=g+lag
  if h not in pal or h-1 not in pal:continue
  wc=tracks[h][2]; wp=tracks[h-1][2]; a=pal[h][0][0]; b=pal[h-1][0][0]; C=wc[:3]; B=wp[:3]; center=a[3,:3]@C+wc[3]; prior=b[3,:3]@B+wp[3]; localX=(X-center)@np.linalg.inv(a[:3,:3]@C); flip=np.dot(C[0],B[0])<0; sym=np.diag([-1,1,-1]) if flip else np.eye(3)
  pred=(localX@sym)@(b[:3,:3]@B)+prior; variants.append((f'actual{lag}',pred));
 for name,Y in variants:
  for j,off in enumerate([st,-(cam[:3]-cam[3:]),np.zeros(3)]):rows.append((i,g,int(turn),name,j,*score(project(Y+off))))
import csv
with (p/'palette-model.csv').open('w',newline='') as f:
 w=csv.writer(f);w.writerow('i g turn model off medianError under3 inside color8 color8Depth'.split());w.writerows(rows)
for half in (0,1):
 for t in (0,1):
  for model in ('world','bone','pivot'):
   for j in range(3):
    b=np.array([v[5:] for v in rows if (v[0]>=232)==half and v[2:5]==(t,model,j)]); print(half,t,model,j,len(b),'median',np.round(np.median(b,axis=0),3),'majority pass',sum(b[:,1]>.5))
