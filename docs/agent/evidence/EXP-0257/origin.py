from pathlib import Path
import numpy as np
p=Path('docs/agent/evidence/EXP-0257'); a=np.load(p/'ray-fit.npz'); eyes={}
for line in (p/'2026-11-29.14.log').read_text(encoding='utf8').splitlines():
 if 'turnPose: ' in line:
  d=dict(x.split('=',1) for x in line.split('turnPose: ')[1].split()); eyes[int(d['generation'])]=np.fromstring(d['eye'],sep=',')
R=a['R']; I=np.eye(3); T=a['T']; t=a['turn']; idx=a['i'];g=a['g']; cross=lambda x,m:np.einsum('ni,nij->nj',x,m); e=np.array([eyes[h] for h in g]); e[:,1]=0
for sign in (1,-1):
 err=T-sign*cross(e,R-I); print(sign,np.quantile(np.linalg.norm(err,axis=1),[.5,.9]),np.quantile(np.linalg.norm(err[t],axis=1),[.5,.9]),err[13:19].round(3))
# Predict from world-origin rotation, estimate scale and subtract relative camera steps, fit on nonflip first half.
for lag in (-1,0,1):
 eye=np.array([eyes.get(h+lag,eyes[h]) for h in g]); eye[:,1]=0; psi=cross(eye,R-I); F=np.stack((psi,a['step'],a['delta'],cross(a['step'],R-I),cross(a['delta'],R-I)),axis=-1); train=(idx<230)&~t; beta=np.linalg.lstsq(F[train].reshape(-1,5),T[train].ravel(),rcond=None)[0]; print('lag',lag,'beta',beta.round(3)); E=np.linalg.norm(F@beta-T,axis=1); print('test err flip/nonflip',[(np.quantile(E[(idx>=230)&(t==v)],[.5,.9])) for v in (1,0)])
