from pathlib import Path
import subprocess
colors=['t.rgb','prm.rgb * t.rgb','lerp(prm.rgb, float3(1.0,1.0,1.0), t.rgb)',
        'lerp(env.rgb, prm.rgb, t.rgb)','env.rgb + prm.rgb * t.rgb','prm.rgb']
out=['/* Generated exact simple particle variants; general shader remains fallback. */']
names=[];sizes=[]
for mode in range(6):
 for alpha in range(2):
  for child in range(2):
   i=mode*4+alpha*2+child;stem=Path('particle_fast%d'%i)
   code='''void main(float4 prm : COLOR0, float4 env : COLOR1, float4 uv : TEXCOORD0,
uniform sampler2D tex : TEXUNIT%d, out float4 outColor : COLOR) {
const float4 t=tex2D(tex,uv.xy);
outColor=float4(saturate(%s),%s);
}
'''%(child,colors[mode],'t.a * prm.a' if alpha==0 else 'prm.a')
   stem.with_suffix('.fcg').write_text(code)
   subprocess.run(['cgcomp','-f',str(stem.with_suffix('.fcg')),str(stem.with_suffix('.fpo'))],check=True,stdout=subprocess.DEVNULL)
   blob=stem.with_suffix('.fpo').read_bytes();name='smg_particle_fast%d'%i;names.append(name);sizes.append(str(len(blob)))
   out.append('static const unsigned char %s[%d] __attribute__((aligned(64)))={%s};'%(name,len(blob),','.join(map(str,blob))))
out.append('static const unsigned char *const smg_particle_fast[]={%s};'%','.join(names))
out.append('static const unsigned smg_particle_fast_size[]={%s};'%','.join(sizes))
Path('particle_fast_shaders.h').write_text('\n'.join(out)+'\n')
