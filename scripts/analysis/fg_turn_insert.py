"""Join EXP-0257 by negated camera origin (not wall time), project single-insert transforms."""
from pathlib import Path
import sys,numpy as np
from fg_rec import Run
p=Path('docs/agent/evidence/EXP-0257'); r=Run(p/'39920-169635015'); tracks={}
for l in (p/'2026-11-29.14.log').read_text(encoding='utf8').splitlines():
 if 'turnPose: ' not in l:continue
 fields=dict(x.split('=',1) for x in l.split('turnPose: ')[1].split()); v={k:np.fromstring(fields[k],sep=',') for k in ('eye','cur','sentPrev','rawPrev','step')}; v['turn']=fields['turn']=='true'; tracks.setdefault(int(fields['generation']),[]).append(v)
gs=list(tracks); eyes=np.array([tracks[g][0]['eye'] for g in gs]); rows=[]
for i,meta in enumerate(r.meta):
 cam=np.array(meta['camera']); dist=np.linalg.norm(eyes+cam[:3],axis=1); matches=np.where(dist<1e-4)[0]; matches=[gs[j] for j in matches if np.linalg.norm(eyes[j]-tracks[gs[j]][0]['step']+cam[3:])<1e-4];
 if len(matches)!=1:continue
 g=matches[0]; c,d,m=r.frame(i); W,H=meta['render']; y,x=np.mgrid[4:r.h:8,4:r.w:8]; z=d[y,x]; mask=(z<.98)&(y>270)&(x<665)&(c[y,x,2].astype(float)>c[y,x,0].astype(float)+5)&np.isfinite(m[y,x]).all(-1); x,y,z=x[mask],y[mask],z[mask];
 if len(x)<30:continue
 pix=np.c_[x,y]; M=np.array(meta['current']).reshape(4,4); P=np.array(meta['previous']).reshape(4,4); X=np.c_[2*(2*x+.5)/W-1,1-2*(2*y+.5)/H,z,np.ones(len(x))]@np.linalg.inv(M); X=X[:,:3]/X[:,3:]; target=pix+m[y,x]/2
 for off in (-1,0,1):
  for v in tracks.get(g+off,[]):
   w=v['cur'].reshape(4,3); S=v['sentPrev'].reshape(4,3); cart=abs(w[1,1]+.0625)<1e-4; local=(X-w[3])@np.linalg.inv(w[:3]); Y=local@S[:3]+S[3]+v['step']; q=np.c_[Y,np.ones(len(Y))]@P; pred=np.c_[((q[:,0]/q[:,3]+1)*W/2-.5)/2,((1-q[:,1]/q[:,3])*H/2-.5)/2]; e=np.linalg.norm(pred-target,axis=1); rows.append([meta['seq'],g,off,int(cart),int(v['turn']),len(e),np.median(e),np.mean(e<3),np.median(np.linalg.norm(pred-pix,axis=1)),np.median(np.linalg.norm(target-pix,axis=1))]);
a=np.array(rows); np.savetxt(p/'model.csv',a,delimiter=',',header='seq,generation,offset,cartBasis,turn,N,medianError,shareUnder3,predMag,rawMag',comments=''); print('frames joined',len(set(a[:,0])),'seq gaps',np.unique(np.diff([v['seq'] for v in r.meta]),return_counts=True));
for off in (-1,0,1):
 for typ in (0,1):
  b=a[(a[:,2]==off)&(a[:,3]==typ)]; print(off,typ,'frames',len(b),'median err',np.median(b[:,6]),'frames majority within3',sum(b[:,7]>.5))
print('event',a[(a[:,0]>=25420)&(a[:,0]<=25424)&(a[:,2]==0)&(a[:,3]==1)])
