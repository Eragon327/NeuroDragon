import numpy as np, fg_actor_pose as P
from fg_rec import Run
E='../../docs/agent/evidence/EXP-0247/'
for name in ('strafe','still'):
    run=Run(E+name); rng=np.random.default_rng(0); S=[];D=[];Y=[]
    for m in run.meta[1:]:
        f=P.fit_frame(run,m['seq'],rng,0.985,0.9985,rows=(100,300))
        if 'yaw' not in f or np.abs(f['singular']-1).max()>0.01 or f['frac']<0.9: continue
        c=f['centroid']; d=f['delta']; S.append(c-(c@f['linear']+f['translation']+d)); D.append(d); Y.append(f['yaw'])
    S=np.array(S);D=np.array(D);Y=np.array(Y); ok=abs(Y)<60
    print(name,'frames',len(S),'ordinary',ok.sum())
    S,D=S[ok][:,[0,2]],D[ok][:,[0,2]]
    print('  mean world step (x,z)',np.round(S.mean(0),4),' mean camera step',np.round(D.mean(0),4),' |camera step| median %.3f'%np.median(np.linalg.norm(D,axis=1)))
    if (D**2).sum()>1e-6:
        k=(S*D).sum()/(D*D).sum()
        # bootstrap
        rng2=np.random.default_rng(1); ks=[]
        for _ in range(500):
            j=rng2.integers(0,len(S),len(S)); ks.append((S[j]*D[j]).sum()/(D[j]*D[j]).sum())
        print('  k = sum(step.delta)/sum(delta.delta) = %.3f  (bootstrap 5-95%%: %.3f .. %.3f)'%(k,*np.percentile(ks,[5,95])))
        mov=np.linalg.norm(D,axis=1)>0.05
        print('  step length: camera moving median %.3f (n=%d) | camera still median %.3f (n=%d)'%(np.median(np.linalg.norm(S[mov],axis=1)),mov.sum(),np.median(np.linalg.norm(S[~mov],axis=1)) if (~mov).any() else -1,(~mov).sum()))
