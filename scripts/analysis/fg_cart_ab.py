"""EXP-0259 measured MV A/B: camera pair join per recording, fixed g-1 cart turn; do not infer endpoints from matrices."""
from pathlib import Path
import sys,csv
import numpy as np
from fg_rec import Run
p=Path(sys.argv[1]); clips=sorted(p.glob('*/header.json')); lines=next(p.glob('*.log')).read_text(encoding='utf8').splitlines(); windows=[]
for line in lines:
 if 'recorder: armed' in line: windows.append([]); active=True
 if windows and active:windows[-1].append(line)
 if 'recorder: stop' in line:active=False
assert len(clips)==len(windows)==2
for arm,(clip,log) in enumerate(zip(clips,windows)):
 r=Run(clip.parent); gs={}; rows=[]; prev=None
 for l in log:
  if 'turnPalette: ' in l:
   d=dict(v.split('=',1) for v in l.split('turnPalette: ')[1].split()); w=np.fromstring(d['curWorld'],sep=',');
   if abs(w[4]+.0625)<1e-4:
    g=int(d['generation']); bone=np.frombuffer(bytes.fromhex(d['prevBones'].split(':')[1]),'<f4').reshape(-1,4,4)[0,3,:3]; gs[g]['shift']=bone@(gs[g]['raw'][:3]-gs[g]['sent'][:3]);gs[g]['bp']=bone; gs[g]['bc']=np.frombuffer(bytes.fromhex(d['curBones'].split(':')[1]),'<f4').reshape(-1,4,4)[0,3,:3];
   continue
  if 'turnPose: ' not in l:continue
  d=dict(v.split('=',1) for v in l.split('turnPose: ')[1].split()); w=np.fromstring(d['cur'],sep=',');
  if abs(w[4]+.0625)<1e-4:gs[int(d['generation'])]={0:np.fromstring(d['eye'],sep=','),1:np.fromstring(d['step'],sep=','),2:d['turn']=='true','raw':np.fromstring(d['rawPrev'],sep=',').reshape(4,3),'sent':np.fromstring(d['sentPrev'],sep=',').reshape(4,3),'w':w.reshape(4,3)}
 keys=np.array(list(gs)); eye=np.array([gs[k][0] for k in keys]); step=np.array([gs[k][1] for k in keys]);
 for i,m in enumerate(r.meta):
  c,d,v=r.frame(i); cam=np.array(m['camera']); hits=keys[(np.linalg.norm(eye+cam[:3],axis=1)<1e-4)&(np.linalg.norm(eye-step+cam[3:],axis=1)<1e-4)]
  if prev is not None and not m['reset'] and m['seq']==r.meta[i-1]['seq']+1 and len(hits)==1 and hits[0]-1 in gs:
   old,z=prev; y,x=np.mgrid[4:r.h:8,4:r.w:8]; mask=(d[y,x]<.98)&(y>270)&(x<665)&(c[y,x,2].astype(float)>5+c[y,x,0].astype(float))&np.isfinite(v[y,x]).all(-1); x,y=x[mask],y[mask];
   if len(x)>=30:
    pos=np.c_[x,y]+v[y,x]/2; X,Y=np.clip(pos.round(),-1,2000).astype(int).T; ok=(X>=0)&(X<r.w)&(Y>=0)&(Y<r.h); u,h=X[ok],Y[ok]; rgb=np.abs(old[h,u].astype(float)-c[y[ok],x[ok]]).mean(1); dep=np.abs(z[h,u]-d[y[ok],x[ok]]); n=len(x); rows.append([m['seq'],gs[hits[0]-1][2],n,np.mean(ok),sum((rgb<8)&(dep<.005))/n]);
    t=gs[hits[0]-1]; w,s,raw=t['w'],t['sent'],t['raw']; W,H=m['render']; M=np.array(m['current']).reshape(4,4); P=np.array(m['previous']).reshape(4,4); X=np.c_[2*(2*x+.5)/W-1,1-2*(2*y+.5)/H,d[y,x],np.ones(n)]@np.linalg.inv(M); X=X[:,:3]/X[:,3:]; L=(X-w[3])@np.linalg.inv(w[:3])-t['bc']+t['bp']; base=L@s[:3]+raw[3]-t[1]-(cam[:3]-cam[3:]);
    for j in (0,1):
     q=np.c_[base+j*t['shift'],np.ones(n)]@P; pred=np.c_[((q[:,0]/q[:,3]+1)*W/2-.5)/2,((1-q[:,1]/q[:,3])*H/2-.5)/2]; xx,yy=np.clip(pred.round(),-1,2000).astype(int).T; k=(xx>=0)&(xx<r.w)&(yy>=0)&(yy<r.h); cc=np.abs(old[yy[k],xx[k]].astype(float)-c[y[k],x[k]]).mean(1); zz=np.abs(z[yy[k],xx[k]]-d[y[k],x[k]]);rows[-1].extend([np.median(np.linalg.norm(pred-pos,axis=1)),sum((cc<8)&(zz<.005))/n]);
  prev=(c,d)
 print(clip.parent.name,'applied',sum(('cartPivot: applied' in l) or ('prevworld offset: applied' in l) for l in log),'seq gaps',sum(np.diff([v['seq'] for v in r.meta])!=1),'reset',sum(v['reset'] for v in r.meta),'frames',len(r.meta));
 with (p/f'raw-warp-{arm}.csv').open('w',newline='') as f: w=csv.writer(f);w.writerow(['seq','turn','pixels','inside','rgb8depth','baselineEndErr','baselineMatch','correctedEndErr','correctedMatch']);w.writerows(rows)
 a=np.array(rows); 
 for turn in [0,1]:
  b=a[a[:,1]==turn]; print('turn',turn,'frames',len(b),'median inside & rgbDepth',np.median(b[:,3:],axis=0),'rgbDepth p10/p90',np.quantile(b[:,4],[.1,.9]))
