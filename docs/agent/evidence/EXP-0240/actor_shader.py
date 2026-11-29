"""Disassemble one distinct prev-bones VS and one motion-output PS from ActorPrepass DXBC (Windows)."""
import ctypes as C,struct,sys,re
from pathlib import Path
b=Path(sys.argv[1]).read_bytes(); d=C.WinDLL('d3dcompiler_47').D3DDisassemble; P=C.c_void_p; seen=set()
for hit in re.finditer(b'DXBC',b):
 i=hit.start(); n=int.from_bytes(b[i+24:i+28],'little'); s=b[i:i+n]; out=P();
 if len(s)!=n or d(s,C.c_size_t(n),0,None,C.byref(out))!=0:continue
 vt=C.cast(out,C.POINTER(C.POINTER(P)))[0]; text=C.string_at(C.WINFUNCTYPE(P,P)(vt[3])(out)).decode(errors='replace'); C.WINFUNCTYPE(C.c_ulong,P)(vt[2])(out)
 stage='VS' if 'vs_5_' in text else 'PS' if 'ps_5_' in text and 'div ' in text else None
 if stage and stage not in seen:
  print(stage,'material byte offset',i);print(text);seen.add(stage)
 if len(seen)==2:break
