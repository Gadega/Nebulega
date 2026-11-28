from pathlib import Path
import sys,re,hashlib,tempfile,subprocess,shutil
r=Path('~/smg-ps3/nebula-ps3');sys.path.insert(0,str(r/'tools'));import hlsl_to_cpp as tr
ids=['e879ed4207415262','7517c1df3fedd974','db47d82d48518f9d','aa14bdcb6981c4d9']
tr.used_swizzles.clear();blocks=[]
for index,pid in enumerate(ids):
 hlsl=(r/f'host/shaders/recovered_{pid}.hlsl').read_text()
 assert int.from_bytes(hashlib.sha1(hlsl.replace('\r','').encode()).digest()[:8],'little')==int(pid,16)
 src=(r/f'host/shaders/recovered_{pid}.fcg').read_text()
 at=src.index('uniform float4 m[') if '\nuniform float4 m[' in src else src.index('struct Varyings {')
 src=src[at:];src=re.sub(r'\s*:\s*(?:COLOR\d*|TEXCOORD\d*|TEXUNIT\d*)','',src)
 src=src.replace('uniform ','').replace('sampler2D','int').replace('out float4 outColor','float4& outColor').replace('void main(','void run(')
 blocks.append('namespace p%d {\n%s\n}\n'%(index,tr.translate_body(src)))
code=r'''
#include "shader_rt.h"
#include <assert.h>
#include <cmath>
#include <stdio.h>
using namespace sh;
#define NATIVE_STAGE(a,b)
static float4 texel;
static float4 tex2D(int sampler,float2 uv){assert(sampler==0);return texel;}
'''+tr.swizzle_defs()+'\n'+'\n'.join(blocks)+r'''
static unsigned seed=19;static float rnd(){seed=seed*1664525u+1013904223u;return (seed>>16)/65535.f;}
static float sat(float x){return x<0?0:x>1?1:x;}
int main(){
 for(unsigned trial=0;trial<20000;trial++){
  float4 c(rnd(),rnd(),rnd(),rnd()),m[3];for(auto &v:m)v=float4(rnd(),rnd(),rnd(),rnd());
  texel=float4(rnd(),rnd(),rnd(),rnd());float4 out[4],expected[4];
  p0::Varyings a;a.color=c;a.uv0=float2(.1f,.2f);p0::run(a,0,out[0]);
  p1::Varyings b;b.color=c;b.uv0=a.uv0;p1::run(b,0,out[1]);
  p2::Varyings d;d.color=c;d.uv0=a.uv0;for(int k=0;k<3;k++)p2::m[k]=m[k];p2::run(d,0,out[2]);
  p3::Varyings e;e.color=c;e.uv0=a.uv0;p3::m[0]=m[0];p3::run(e,0,out[3]);
  expected[0]=float4(texel.x*c.x,texel.y*c.y,texel.z*c.z,0);
  expected[1]=texel*c;
  float alpha=sat((m[1].w+(0-m[1].w)*c.w)*2);
  expected[2]=float4(0,0,0,c.w);
  for(int k=0;k<3;k++)expected[2][k]=sat(sat(sat(m[1][k]+(m[0][k]-m[1][k])*c[k])*texel[k])+m[2][k]*alpha);
  expected[3]=float4(sat(m[0].x+texel.x*c.x),sat(m[0].y+texel.y*c.y),sat(m[0].z+texel.z*c.z),texel.w*c.w);
  for(int j=0;j<4;j++)for(int k=0;k<4;k++)assert(fabsf(out[j][k]-expected[j][k])<1e-6f);
 }
 puts("80000 recovered sky/standard/crystal/data-planet shader cases match their material equations;all four source SHA-1 IDs match installed models");
}
'''
with tempfile.TemporaryDirectory(prefix='smg-recovered-') as folder:
 d=Path(folder);(d/'test.cpp').write_text(code)
 subprocess.run(['clang++','-std=c++17','-O2','-ffp-contract=off','-fsanitize=address,undefined','-I'+str(r/'host'),str(d/'test.cpp'),'-o',str(d/'test')],check=True)
 subprocess.run([str(d/'test')],check=True)
for stem,pid in [('sun_original','d21bc1528a941fb6'),('glare_line_original','99265d76e8ece1ef')]:
 text=(r/f'host/shaders/{stem}.hlsl').read_text();assert int.from_bytes(hashlib.sha1(text.replace('\r','').encode()).digest()[:8],'little')==int(pid,16)
print('Sun and lens-flare original SHA-1 IDs match installed models')
if Path(__file__).resolve()!=r/'tools/check_recovered_shaders.py':shutil.copy2(__file__,r/'tools/check_recovered_shaders.py')
