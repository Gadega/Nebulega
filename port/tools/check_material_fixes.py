from pathlib import Path
import sys,re,tempfile,subprocess
r=Path('~/smg-ps3/nebula-ps3');sys.path.insert(0,str(r/'tools'))
import hlsl_to_cpp as tr
pairs=[('3cfbd10ca5507e11','waterfall_exact',5,2),('c6c870633469b505','water_surface_exact',2,2),('056bbfd4e15b15ae','water_back_exact',3,3),('99265d76e8ece1ef','glare_line_exact',2,2)]
tr.used_swizzles.clear();blocks=[]
for i,(pid,name,rows,uvn) in enumerate(pairs):
 for version in ['old','new']:
  source=(r/(f'programs/cg/p{pid}.fcg' if version=='old' else f'host/shaders/{name}.fcg')).read_text()
  if version=='old' or source.startswith('// p'):source=source[source.index('uniform float4 m['):]
  else:
   source=re.sub(r',\s*uniform float4 m\[\d+\]','',source)
   source='float4 m[%d];\n'%rows+source
  source=re.sub(r'\s*:\s*(?:COLOR\d*|TEXCOORD\d*|TEXUNIT\d*)','',source)
  source=source.replace('uniform ','').replace('sampler2D','int').replace('out float4 outColor','float4& outColor').replace('void main(','void run(').replace('discard;','throw Rejected{};')
  source=tr.translate_body(source)
  blocks.append('namespace %s%d {\n%s\n}\n'%(version,i,source))
cpp=r'''#include "shader_rt.h"
#include <cmath>
#include <cassert>
#include <cstdio>
using namespace sh;
struct Rejected{};
#define NATIVE_STAGE(n,value)
static float fractf(float x){return x-std::floor(x);}
static float phase;
float4 tex2D(int sampler,float2 uv) {
 float x=fractf(uv.x*.73f+uv.y*.17f+sampler*.11f+phase), y=fractf(uv.y*.61f-uv.x*.07f+phase*.37f);
 return float4(x,y,fractf(x*.3f+y*.7f),fractf(x*.9f+y*.1f));
}
'''+tr.swizzle_defs()+'\n'+'\n'.join(blocks)+r'''
static unsigned rng=19;static float rnd(){rng=rng*1664525+1013904223;return float(rng>>8)*(1.0f/16777215);}
int main(){
 unsigned checked=0,bad=0;
'''
for i,(pid,name,rows,uvn) in enumerate(pairs):
 cpp+=''' for(unsigned trial=0;trial<20000;trial++) {
  phase=rnd();old%d::Varyings a;new%d::Varyings b;
  a.color=b.color=float4(rnd(),rnd(),rnd(),rnd());
  a.uv0=b.uv0=float2(rnd()*16-8,rnd()*16-8);
  a.uv1=b.uv1=%s;
  for(int k=0;k<%d;k++)old%d::m[k]=new%d::m[k]=float4(rnd(),rnd(),rnd(),rnd());
'''%(i,i,'float3(rnd()*16-8,rnd()*16-8,trial%7==0?0:rnd()+.01f)' if uvn==3 else 'float2(rnd()*16-8,rnd()*16-8)',rows,i,i)
 if i==0:cpp+='old0::m[1]=new0::m[1]=float4(128,128,128,128);\n'
 if i==2:cpp+='old2::m[0]=new2::m[0]=float4(640,456,1280,720);\n'
 cpp+='''  float4 x,y;bool rx=false,ry=false;
  try {old%d::run(a,0,1,x);}catch(Rejected&){rx=true;}
  try {new%d::run(b,0,1,y);}catch(Rejected&){ry=true;}
  if(rx!=ry){bad++;if(bad<5)std::printf("discard mismatch shader%d trial%%u\\n",trial);}
  if(!rx&&!ry)for(int k=0;k<4;k++)if(std::fabs(x[k]-y[k])>2e-5f){bad++;if(bad<5)std::printf("color mismatch shader%d trial%%u field%%d %%g %%g\\n",trial,k,x[k],y[k]);}
  checked++;
 }
'''%(i,i,i,i)
cpp+='std::printf("Specialized water/glare shaders: %u original-Cg comparisons, %u differences\\n",checked,bad);return bad?1:0;\n}\n'
with tempfile.TemporaryDirectory(prefix='smg-materials-') as tmp:
 d=Path(tmp);(d/'check.cpp').write_text(cpp)
 subprocess.run(['clang++','-std=c++17','-O2','-ffp-contract=off','-I'+str(r/'host'),str(d/'check.cpp'),'-o',str(d/'check')],check=True)
 subprocess.run([str(d/'check')],check=True)
