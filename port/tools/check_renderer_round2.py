from pathlib import Path
import subprocess,tempfile,re,sys,shutil
r=Path('~/smg-ps3/nebula-ps3');n=r.parent/'ref/nebula'
s=(r/'host/render_rsx.c').read_text()
def run(name,code,cpp=False):
 with tempfile.TemporaryDirectory(prefix='smg-round2-') as folder:
  d=Path(folder);src=d/('test.cpp' if cpp else 'test.c');src.write_text(code)
  subprocess.run(['clang++' if cpp else 'clang','-O2','-std=c++17' if cpp else '-std=gnu11','-ffp-contract=off','-fsanitize=address,undefined','-fno-omit-frame-pointer','-I'+str(r/'host'),'-I'+str(n/'native/include'),'-I'+str(n/'native/math/include'),str(src),'-lm','-o',str(d/'test')],check=True)
  subprocess.run([str(d/'test')],check=True)
 print('PASS '+name,flush=True)

mesh=s[s.index('typedef struct GpuMeshCopy {'):s.index('} GpuMeshCopy;')+len('} GpuMeshCopy;')]
fn=s[s.index('static GpuMeshCopy* mesh_copy(const'):s.index('\nstatic const float* varying_field')]
code=r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include "render.h"
#undef RENDER_AT
#define RENDER_AT(a,b,c) ((void)0)
#define GCM_INDEX_TYPE_16B 0
#define GCM_INDEX_TYPE_32B 1
typedef struct {uint32_t input_mask;} rsxVertexProgram;
'''+mesh+r'''
#include "gpu_input.h"
static GpuMeshCopy entry;
static uint32_t gMeshCopyCount,gMeshUploads,gMeshUploadKB;
static uint64_t gGpuPackedBytes,gGpuLegacyBytes,gGpuIndexBytes,gGpuLegacyIndexBytes;
static GpuMeshCopy*mesh_copy_find(uint64_t key,int add){return add||entry.key==key?&entry:NULL;}
static void *rsxMemalign(unsigned a,size_t n){void*p=NULL;assert(!posix_memalign(&p,a,n?n:a));return p;}
static void rsxFree(void*p){free(p);}
static int rsxAddressToOffset(void*p,uint32_t*out){*out=128;return 0;}
static void fetch(const void*ctx,uint32_t i,float*out){for(unsigned k=0;k<22;k++){uint32_t b=(i*27+k)*2654435761u;memcpy(out+k,&b,4);}}
'''+fn+r'''
int main(void){
 const unsigned at[8]={0,1,2,3,4,8,9,10},source[8]={0,3,4,8,12,16,18,20},sizes[8]={3,1,3,4,4,2,2,2};
 for(unsigned test=0;test<260;test++){
  unsigned n=test<256?17:test==256?65535:test==257?65536:test==258?65537:17;
  unsigned bits=test<256?test:255,mask=0;for(unsigned k=0;k<8;k++)if(bits&(1u<<k))mask|=1u<<at[k];
  rsxVertexProgram vp={mask};uint32_t ix[9]={0,1,n-1,n,n+1,0xffffffffu,5,3,2};
  uint16_t ix16[9];for(unsigned k=0;k<9;k++)ix16[k]=ix[k];
  RGpuMesh g={0};g.key=test+1;g.pipeline=1;g.vertex_count=n;g.index_count=9;g.index_bytes=test%2?2:4;
  g.indices=(void*)(test%2?(void*)ix16:(void*)ix);g.fetch=fetch;g.dynamic=test==259;
  memset(&entry,0,sizeof(entry));GpuMeshCopy *m=mesh_copy(&g,g.dynamic?NULL:&vp);assert(m==&entry);
  assert(m->stride<=88&&m->stride>=4);assert(m->index_type==(n<=65536?0:1));
  for(unsigned i=0;!g.dynamic&&i<n;i++){
   float raw[22];fetch(NULL,i,raw);
   for(unsigned k=0;k<8;k++)if(mask&(1u<<at[k]))assert(!memcmp((uint8_t*)m->vertices+(size_t)i*m->stride+m->attrib_offset[k]*4,raw+source[k],sizes[k]*4));
  }
  for(unsigned k=0;k<9;k++){
   unsigned expected=test%2?ix16[k]:ix[k];if(expected>=n)expected=0;
   unsigned actual=m->index_type?((uint32_t*)m->indices)[k]:((uint16_t*)m->indices)[k];assert(actual==expected);
  }
  if(g.dynamic){assert(!m->vertices&&m->stride==88);for(unsigned k=0;k<8;k++)assert(m->attrib_offset[k]==source[k]);}
  assert(mesh_copy(&g,&vp)==m);free(m->vertices);free(m->indices);
 }
 printf("260 actual mesh uploads:all 256 input masks,raw NaN bits,16/32-bit source indices,65535/65536/65537 boundaries,dynamic layout passed; static bytes %llu/%llu\n",(unsigned long long)gGpuPackedBytes,(unsigned long long)gGpuLegacyBytes);
}
'''
run('packed GPU meshes and index widths',code)

fn=s[s.index('static void bind_fragment('):s.index('#define SMG_BIND_FRAGMENT')]
code=r'''
#include <stdint.h>
#include <assert.h>
#include <stdio.h>
#define GCM_LOCATION_RSX 0
typedef struct {unsigned id;} rsxFragmentProgram;
static void*ctx;static const void*gFragmentBound;static uint32_t gFragmentOffset,gFragmentBindSent,gFragmentBindAddress,gFragmentBindSkipped;
static const rsxFragmentProgram *actual;static unsigned actualOffset,full,partial;
static void rsxLoadFragmentProgramLocation(void*c,rsxFragmentProgram*p,unsigned offset,unsigned location){actual=p;actualOffset=offset;full++;}
static void rsxUpdateFragmentProgramLocation(void*c,unsigned offset,unsigned location){assert(actual);actualOffset=offset;partial++;}
'''+fn+r'''
int main(void){rsxFragmentProgram programs[3]={{0},{1},{2}};
 for(unsigned i=0;i<100000;i++){
  unsigned p=(i/32)%3,offset=(i/8)%4*128;
  if(i%997==0)gFragmentBound=NULL;
  bind_fragment(programs+p,offset);assert(actual==programs+p&&actualOffset==offset);
 }
 assert(full==gFragmentBindSent&&partial==gFragmentBindAddress);
 assert(gFragmentBindSkipped>87000&&full<3400);
 printf("100000 fragment transitions: %u full,%u address-only,%u skipped; invalidation and reused offsets passed\n",full,partial,gFragmentBindSkipped);
}
'''
run('fragment metadata/address binding',code)

p=n/'native/petari/src/Game/Render/Transform.cpp'
def transforms(text):
 a=text.index('void Skeleton::translateRotateMtx(const TransformInfo&');b=text.index('\nvoid textureMtx(',a)
 return text[a:b].replace('Skeleton::','')
actual=transforms(p.read_text()).replace('NebulaSinCos3(', 'counted_sincos(')
original=transforms(p.with_name(p.name+'.before_renderer_round2').read_text())
code=r'''
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <assert.h>
#include "nebula_types.h"
#include "nebula_math.h"
#define NEBULA_PS3 1
struct TransformInfo {Vec mScale,mRotation,mTranslate;};
static int smg_animation_matrix(float,float,float,float*){return 0;}
static unsigned trigCalls;
static void counted_sincos(float x,float y,float z,float*s,float*c){trigCalls++;NebulaSinCos3(x,y,z,s,c);}
namespace actual {void translateRotateMtx(f32,f32,f32,f32,f32,f32,Mtx);
'''+actual+'}\nnamespace original {\n'+original+r'''
}
static unsigned seed=17;static unsigned rnd(){seed=seed*1664525u+1013904223u;return seed;}
static float rf(){return (int)(rnd()%20000)*.001f-10;}
int main(){
 float x=0,y=0,z=0;
 for(unsigned i=0;i<100000;i++){
  if(i%32==0){x=rf();y=rf();z=rf();}
  float a[16],b[16];memset(a,0xa5,sizeof(a));memset(b,0xa5,sizeof(b));unsigned off=i&3;
  TransformInfo t={};t.mRotation={x,y,z};t.mTranslate={rf(),rf(),rf()};
  actual::translateRotateMtx(t,(float(*)[4])(a+off));original::translateRotateMtx(t,(float(*)[4])(b+off));
  assert(!memcmp(a,b,sizeof(a)));
 }
 assert(trigCalls<=3125);
 unsigned calls=trigCalls;
 for(unsigned i=0;i<20000;i++){
  float a[3][4],b[3][4],tx=rf(),ty=rf(),tz=rf();x=rf();y=rf();z=rf();
  if(i%4==0){uint32_t bits=(i&4)?0x80000000:0;memcpy(&x,&bits,4);}
  actual::translateRotateMtx(x,y,z,tx,ty,tz,a);original::translateRotateMtx(x,y,z,tx,ty,tz,b);assert(!memcmp(a,b,sizeof(a)));
 }
 printf("120000 exact local transforms:translation changes,signed zero,cache collisions,4-byte alignment; repeated-rotation trig %u/100000\n",calls);
}
'''
run('animation rotation cache',code,True)

p=n/'native/petari/src/Game/Render/FrameList.cpp';text=p.read_text()
a=text.index('    u32 addConstants(');b=text.index('\n    u32 addBlock',a);fn=text[a:b]
code=r'''
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <stdio.h>
#include <vector>
#include "nebula_frame_list.h"
#define NEBULA_PS3 1
using u32=uint32_t;using f32=float;
template<class T>struct List{T*mData;u32 mCount;T&add(){return mData[mCount++];}};
struct Store{List<NebulaFrameConstants>mConstants;};
static Store current;static u32 sNumber;static std::vector<void*>allocated;
static Store*store(){return &current;}
namespace Frame {template<class T>T*alloc(u32 n){void*p=malloc(n*sizeof(T));allocated.push_back(p);return (T*)p;}}
'''+fn+r'''
int main(){
 NebulaFrameConstants constants[8192];current.mConstants.mData=constants;
 float rows[8][4]={0};unsigned checks=0;
 for(unsigned frame=0;frame<100;frame++){
  current.mConstants.mCount=0;sNumber=frame;unsigned last=0xffffffffu;
  for(unsigned i=0;i<1000;i++){
   u32 coords[4]={0,3,6,i/16%2?9u:12u};unsigned count=i%5;
   unsigned slot=(i/32)%32;if(i%19==0)slot=0xffffffffu;
   const float(*data)[4]=i%23==0?rows:nullptr;
   unsigned before=current.mConstants.mCount,id=addConstants(slot,4,3,data,coords,count);
   assert(id<current.mConstants.mCount);auto &c=constants[id];
   assert(c.slot==slot&&c.vertex_rows==4&&c.pixel_rows==3&&c.rows==data&&c.coord_row_count==count);
   assert(!count||!memcmp(c.coord_rows,coords,count*4));
   if(slot==0xffffffffu||data)assert(before+1==current.mConstants.mCount);
   if(slot!=0xffffffffu&&!data){unsigned again=addConstants(slot,4,3,data,coords,count);assert(again==id);assert(current.mConstants.mCount==before+(id==before));}
   last=id;checks++;
  }
  for(void*p:allocated)free(p);allocated.clear();
 }
 printf("%u actual frame material records:content-checked reuse,frame reset,mutable coordinate arrays,hash collisions,inline/sentinel fallback passed\n",checks);
}
'''
run('frame material-slot deduplication',code,True)

sys.path.insert(0,str(r/'tools'))
import hlsl_to_cpp as tr
src=(r/'host/shaders/sun_material.fcg').read_text();src=src[src.index('uniform float4 m[1]'):]
src=re.sub(r'\s*:\s*(?:COLOR\d*|TEXCOORD\d*|TEXUNIT\d*)','',src)
src=src.replace('uniform ','').replace('sampler2D','int').replace('out float4 outColor','float4& outColor').replace('void main(','void run(')
tr.used_swizzles.clear();src=tr.translate_body(src)
code=r'''
#include "shader_rt.h"
#include <assert.h>
#include <stdio.h>
#include <cmath>
using namespace sh;
#define NATIVE_STAGE(a,b)
static float4 sampled;
static float4 tex2D(int sampler,float2 uv){assert(sampler==0&&uv.x==.25f&&uv.y==.75f);return sampled;}
'''+tr.swizzle_defs()+'\n'+src+r'''
int main(){
 Varyings i;i.uv0=float2(.25f,.75f);unsigned seed=17;
 for(unsigned trial=0;trial<20000;trial++){
  float vals[8];for(unsigned k=0;k<8;k++){seed=seed*1664525u+1013904223u;vals[k]=(seed>>16)/65535.f;}
  sampled=float4(vals[0],vals[1],vals[2],vals[3]);m[0]=float4(vals[4],vals[5],vals[6],vals[7]);float4 result;run(i,0,result);
  assert(result.x==sampled.x&&result.y==sampled.y&&result.z==sampled.z);
  assert(fabsf(result.w-sampled.w*m[0].w)<1e-7);
 }
 puts("20000 Sun material cases:original texture RGB independent of constant RGB;texture alpha times animated constant alpha;UV0 preserved");
}
'''
run('original Sun material math',code,True)
assert 'rsxLoadVertexProgram(ctx' not in s
sdk=Path('~/ps3dev/build/PSL1GHT/ppu/librsx/commands_impl.h').read_text()
block=sdk[sdk.index('void RSX_FUNC(LoadVertexProgramBlock)'):sdk.index('void RSX_FUNC(LoadFragmentProgramLocation)')]
assert 'LoadVertexProgramParameterBlock' not in block
print('PASS SDK block-load semantics and exclusive constant uploader')
if Path(__file__).resolve()!=r/'tools/check_renderer_round2.py':shutil.copy2(__file__,r/'tools/check_renderer_round2.py')
