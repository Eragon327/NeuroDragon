"""Replay the FG sanitizer on a fixed point lattice of an FG recorder clip."""
import json, sys
from pathlib import Path
import numpy as np


def replay(path):
    h = json.loads((path/'header.json').read_text())
    w,H = h['width'],h['height']; W,Y = h['srcWidth'],h['srcHeight']
    offsets = {name:offset for name,_,offset,_ in h['layout']}
    meta = [json.loads(l) for l in (path/'index.jsonl').read_text().splitlines()]
    data=np.memmap(path/'frames.bin',dtype='u1',mode='r')
    y,x=np.mgrid[:H:4,:w:4]; px=2*x+.5; py=2*y+.5
    rows=[]; examples=[]
    for f in meta:
        if f['reset'] or not f.get('clipToPrev'): continue
        def arr(name,dtype,shape):
            return np.ndarray(shape,dtype,buffer=data,offset=f['i']*h['frameBytes']+offsets[name])[::4,::4].astype('f4')
        m=arr('mv','<f2',(H,w,2)); z=arr('depth','<f4',(H,w)); R=np.reshape(f['clipToPrev'],(4,4)); q=np.stack([2*px/W-1,1-2*py/Y,z,np.ones_like(z)],axis=-1)@R
        with np.errstate(invalid='ignore',divide='ignore'):
            cx=(q[:,:,0]/q[:,:,3]+1)*W/2-px; cy=(1-q[:,:,1]/q[:,:,3])*Y/2-py
            bad=(~np.isfinite(m).all(axis=2))|np.where(q[:,:,3]>1e-6,np.hypot(cx-m[:,:,0],cy-m[:,:,1])>np.maximum(96,np.hypot(cx,cy)),np.hypot(m[:,:,0],m[:,:,1])>W/2)
        rows.append([bad.mean(),(bad&(y>=H/2)).mean(),(bad&(~np.isfinite(m).all(axis=2))).mean(),(bad&(z>=.99999)).mean()]);
        if bad.mean()>.1: examples.append((f['i'],round(float(bad.mean()),3),np.round(np.nanmedian(m[bad],axis=0),1).tolist(),round(float(np.nanmedian(z[bad])),6)))
    a=np.array(rows); print(path,'frames',len(a),'flag fraction mean/max',a[:,0].mean(),a[:,0].max(),'share of flags in bottom half/nonfinite/sky-depth',a[:,1:].sum(axis=0)/max(a[:,0].sum(),1e-12),'first high frames',examples[:8])

if __name__=='__main__':
    for arg in sys.argv[1:]: replay(Path(arg))
