"""EXP-0257: fixed measured rotation -> solve unknown 3D translation from raw MV rays. Time holdout."""
from pathlib import Path
import numpy as np
from fg_rec import Run
p=Path('docs/agent/evidence/EXP-0257'); r=Run(p/'39920-169635015'); tr={}
for line in (p/'2026-11-29.14.log').read_text(encoding='utf8').splitlines():
 if 'turnPose: ' not in line:continue
 d=dict(x.split('=',1) for x in line.split('turnPose: ')[1].split()); g=int(d['generation']); vec=lambda k:np.fromstring(d[k],sep=','); w=vec('cur').reshape(4,3); s=vec('sentPrev').reshape(4,3)
 if abs(w[1,1]+.0625)<1e-4:tr[g]=(vec('eye'),vec('step'),w,s,d['turn']=='true')
gs=np.array(list(tr)); eyes=np.array([tr[g][0] for g in gs]); steps=np.array([tr[g][1] for g in gs]); rows=[]; rays={}
for i,m in enumerate(r.meta):
 cam=np.array(m['camera']); hits=gs[(np.linalg.norm(eyes+cam[:3],axis=1)<1e-4)&(np.linalg.norm(eyes-steps+cam[3:],axis=1)<1e-4)];
 if len(hits)!=1 or hits[0]-1 not in tr:continue
 g=hits[0]-1; eye,step,w,s,turn=tr[g]; R=np.linalg.solve(w[:3],s[:3]); P=np.array(m['previous']).reshape(4,4); M=np.array(m['current']).reshape(4,4); c,d,v=r.frame(i); y,x=np.mgrid[4:r.h:12,4:r.w:12]; mask=(d[y,x]<.98)&(y>270)&(x<665)&(c[y,x,2].astype(float)>c[y,x,0].astype(float)+5)&np.isfinite(v[y,x]).all(-1); x,y=x[mask],y[mask];
 if len(x)<30:continue
 z=d[y,x]; W,H=m['render']; pix=np.c_[x,y]; X=np.c_[2*(2*x+.5)/W-1,1-2*(2*y+.5)/H,z,np.ones(len(x))]@np.linalg.inv(M); X=X[:,:3]/X[:,3:]; tar=pix+v[y,x]/2; u=2*(2*tar[:,0]+.5)/W-1; v0=1-2*(2*tar[:,1]+.5)/H; A=np.stack([P[:3,0]-u[:,None]*P[:3,3],P[:3,1]-v0[:,None]*P[:3,3]],axis=1); B=-np.einsum('nij,nj->ni',A,X@R)-P[3,:2]+np.c_[u,v0]*P[3,3]; ok=np.ones(len(x),bool)
 def proj(T):
  q=np.c_[X@R+T,np.ones(len(X))]@P;return np.c_[((q[:,0]/q[:,3]+1)*W/2-.5)/2,((1-q[:,1]/q[:,3])*H/2-.5)/2]
 for rep in range(4):
  T=np.linalg.lstsq(A[ok].reshape(-1,3),B[ok].ravel(),rcond=None)[0]; err=np.linalg.norm(proj(T)-tar,axis=1); ok=err<=np.quantile(err,.7)
 rows.append((i,g,turn,T,R,w,s,step,cam[:3]-cam[3:],np.mean(err<3))); rays[i]=(X,P,tar)
print('solved',len(rows),'majority within3',sum(z[-1]>.5 for z in rows));
# Fixed local bone origin b: b @ (rawPrevBasis - sentPrevBasis) when parity flips. Ordinary rotation-centre shift, camera steps, and basis histories as separate predictors.
blocks=[]
for i,g,t,T,R,w,s,st,delta,f in rows:
 lookup=lambda h:tr.get(h,tr[g]); ob=lambda h:lookup(h)[2][:3]; step=lambda h:lookup(h)[1]; I=np.eye(3); B=s[:3]; A=w[:3]; D=I-R; prev=ob(g-1); prev2=ob(g-2); older=ob(g-3)
 blocks.append([D,*(q.reshape(1,3) for q in (st,delta,step(g-1),step(g-2))), A,B,prev,prev2,older,(prev-B),(prev2-prev)@R, (step(g-1)@R).reshape(1,3),(st@R).reshape(1,3)])
i=np.array([z[0] for z in rows]); t=np.array([z[2] for z in rows]); Y=np.array([z[3] for z in rows]); good=np.array([z[-1]>.5 for z in rows]); train=(i<230)&good; test=(i>=230)&good
for name,ids,noFlip in [('pivot',[0],True),('pivot-steps',[0,1,2,3,4,12,13],True),('basis-history',[0,1,2,3,4,5,6,7,8,9,11,12,13],False),('flip-offset',[0,1,2,3,4,10,12,13],False)]:
 a=np.array([np.concatenate([b[j] for j in ids],axis=0).T for b in blocks]); sel=train&(~t if noFlip else True); coef=np.linalg.lstsq(a[sel].reshape(-1,a.shape[-1]),Y[sel].ravel(),rcond=1e-7)[0]; pred=a@coef; err=np.linalg.norm(Y-pred,axis=1); print(name,'coef',coef.round(4));
 for flip in (False,True):
  use=test&(t==flip); print(' test turn',flip,'n',sum(use),'3d err 50/90%',np.quantile(err[use],[.5,.9]));
np.savez(p/'ray-fit.npz',i=i,g=[z[1] for z in rows],turn=t,T=Y,R=[z[4] for z in rows],w=[z[5] for z in rows],s=[z[6] for z in rows],step=[z[7] for z in rows],delta=[z[8] for z in rows],good=good,frac=[z[-1] for z in rows]);
