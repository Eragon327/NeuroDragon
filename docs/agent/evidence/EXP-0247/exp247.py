import numpy as np, fg_actor_pose as P, fg_mv_rules as R
from fg_rec import Run, luminance
E='../../docs/agent/evidence/EXP-0247/'
def warp(old,mv):
    h,w=old.shape; y,x=np.mgrid[0:h,0:w].astype(np.float32); sx,sy=x+mv[...,0]/2,y+mv[...,1]/2
    ok=(sx>=0)&(sx<=w-1)&(sy>=0)&(sy<=h-1); xi=np.clip(sx,0,w-1).round().astype(int); yi=np.clip(sy,0,h-1).round().astype(int); return old[yi,xi],ok
for name in ('still','strafe'):
    run=Run(E+name); rng=np.random.default_rng(0); rows=[]; prevc=None
    for i,m in enumerate(run.meta):
        c,z,v=run.frame(i); c=np.array(c)
        if i==0: prevc=c; continue
        f=P.fit_frame(run,m['seq'],rng,0.985,0.9985,min_pixels=1500,rows=(100,300))
        fin=np.isfinite(v).all(-1); cam=R.camera_mv(m,z,run.w,run.h)
        with np.errstate(all='ignore'): res=np.hypot(*(v-cam).transpose(2,0,1))
        mask=fin&(z>0.985)&(z<0.9985)&(res>4); mask[:100]=False; mask[300:]=False
        old,new=luminance(prevc),luminance(c); prevc=c
        if 'yaw' in f and mask.sum()>1500:
            wm,ok=warp(old,np.where(fin[...,None],v,0)); wc,_=warp(old,np.nan_to_num(cam))
            e_mv=np.abs(wm-new)[mask&ok].mean(); e_zero=np.abs(old-new)[mask].mean(); e_cam=np.abs(wc-new)[mask].mean()
            d=f['delta']; cen=f['centroid']; step=cen-(cen@f['linear']+f['translation']+d)   # world displacement, cur - prev
            rigid=np.abs(f['singular']-1).max()<0.01
            rows.append((m['seq'],f['frac'],rigid,f['yaw'],f['tilt'],np.hypot(step[0],step[2]),step[1],np.linalg.norm(d),e_mv,e_zero,e_cam,mask.sum(),np.dot(step,d)/(np.linalg.norm(d)*np.linalg.norm(step)+1e-9)))
    a=np.array(rows,float); good=(a[:,2]==1)&(a[:,1]>0.9)
    print('=====',name,'frames fitted',len(a),'exact rigid & >90% explained:',int(good.sum()))
    g=a[good]
    print('  yaw/frame: median %.1f p10 %.1f p90 %.1f ; |yaw|>150: %d ; tilt<1deg: %d/%d'%(np.median(g[:,3]),*np.percentile(g[:,3],[10,90]),(abs(a[:,3])>150).sum(),(g[:,4]<1).sum(),len(g)))
    print('  horizontal world step/frame (blocks): median %.3f p10 %.3f p90 %.3f std %.3f ; vertical median %.4f'%(np.median(g[:,5]),*np.percentile(g[:,5],[10,90]),g[:,5].std(),np.median(g[:,6])))
    print('  camera step median %.3f'%np.median(a[:,7]))
    print('  colour error on cart px: through engine MV %.4f | not moving %.4f | camera-only %.4f  (medians over frames)'%(np.median(a[:,8]),np.median(a[:,9]),np.median(a[:,10])))
    print('  frames where engine MV explains the cart better than "not moving": %d/%d'%((a[:,8]<a[:,9]).sum(),len(a)))
    if name=='strafe':
        mv_=g[(g[:,7]>0.05)&(abs(g[:,3])<60)]; print('  while strafing: corr(step length, cos(angle step vs camera step)) = %.2f over %d frames'%(np.corrcoef(mv_[:,5],mv_[:,12])[0,1],len(mv_)))
    np.save('../../../_local/scratch/exp247-%s.npy'%name,a)
    flips=a[abs(a[:,3])>150][:,0].astype(int).tolist(); print('  half-turn frames seq:',flips[:30])
