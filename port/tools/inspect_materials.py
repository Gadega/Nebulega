from pathlib import Path
import struct,subprocess,tempfile
r=Path('~/smg-ps3/nebula-ps3');pak=Path('/mnt/c/Users/<user>/Desktop/Mario galaxy ps3/game.pak')
src='#include <stddef.h>\n#include <stdio.h>\n#include "nebula_model.h"\nint main(){printf("%zu %zu %zu\\n",sizeof(NebulaModelMaterial),offsetof(NebulaModelMaterial,forms_at),sizeof(NebulaModelForm));}\n'
with tempfile.TemporaryDirectory() as t:
 d=Path(t);(d/'p.c').write_text(src);subprocess.run(['cc','-I'+str(r.parent/'ref/nebula/native/include'),str(d/'p.c'),'-o',str(d/'p')],check=True)
 msize,forms_off,fsize=map(int,subprocess.check_output([str(d/'p')]).split())
with pak.open('rb') as f:
 header=f.read(64);count=struct.unpack_from('>I',header,12)[0];nodes,_,names,ns=struct.unpack_from('>4Q',header,16)
 f.seek(nodes);raw=f.read(count*40);N=list(struct.iter_unpack('>QQ6I',raw));f.seek(names);S=f.read(ns)
 def name(n):return S[n[2]:S.find(b'\0',n[2])].decode(errors='replace')
 for n in N:
  s=name(n);parent=name(N[n[3]]) if n[3]<count else ''
  if not s.endswith(('.bdl','.bmd')):continue
  if not any(w in parent.lower() for w in ['honeybee','waterfall','rosetta','tico']):continue
  f.seek(n[0]);b=f.read(n[1]);v=struct.unpack_from('>28I',b)
  print(parent,s,'meshes',v[11], 'materials',v[12],flush=True)
  for j in range(v[12]):
   at=v[24]+j*msize;na=struct.unpack_from('>I',b,at)[0];mn=b[na:b.find(b'\0',na)].decode(errors='replace')
   fc=struct.unpack_from('>I',b,at+44)[0];fa=struct.unpack_from('>I',b,at+forms_off)[0]
   forms=[]
   for k in range(fc):
    vi,pi=struct.unpack_from('>QQ',b,fa+k*fsize);forms.append('v%016x/p%016x'%(vi,pi))
   print(' ',mn,','.join(forms),flush=True)
