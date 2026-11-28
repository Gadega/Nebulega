from pathlib import Path
import subprocess,tempfile,re
r=Path('~/smg-ps3/nebula-ps3');h=r/'host'
with tempfile.TemporaryDirectory(prefix='smg-pointer-particle-') as tmp:
 d=Path(tmp)
 backend=(h/'render_rsx.c').read_text();probe=backend[backend.index('enum { PROBE_SLOTS='):backend.index('enum { GPU_PROFILE_MAX=')]
 test=r'''#include "render.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdio.h>
#undef RENDER_AT
#define RENDER_AT(a,b,c) ((void)0)
typedef int gcmContextData;static gcmContextData *ctx;
#define GCM_TRANSFER_LOCAL_TO_MAIN 2
static unsigned W=32,H=16,gFrames=1,gTargetDepthPitch,gTargetDepthOffset,gDepthPitch=128,gDepthOffset;
static unsigned frameLabel;static volatile unsigned *gFrameLabel=&frameLabel;
static unsigned *mapped;static unsigned localDepth[512],transferCount;
void *memalign(size_t a,size_t n){void *p;return posix_memalign(&p,a,n)?NULL:p;}
int gcmMapMainMemory(void *p,unsigned n,unsigned *off){mapped=p;*off=1024;return 0;}
void rsxSetWriteBackendLabel(void *a,unsigned b,unsigned c){}
void rsxSetWaitLabel(void *a,unsigned b,unsigned c){}
void rsxSetWaitForIdle(void *a){}
static void flush_cpu_batch(void){}
static unsigned transferStage,transferWords;
void rsxSetTransferDataMode(void *ctx,unsigned mode){assert(mode==2 && transferStage==0);transferStage=1;transferWords+=3;}
void rsxSetTransferDataFormat(void *ctx,int sp,int dp,unsigned bytes,unsigned lines,unsigned ib,unsigned ob){
 assert(transferStage==1 && sp==4 && dp==4 && bytes==4 && lines==1 && ib==1 && ob==1);transferStage=2;transferWords+=6;
}
void rsxSetTransferDataOffset(void *ctx,unsigned dst,unsigned src){
 assert(transferStage==2 && src<sizeof(localDepth));transferStage=0;transferWords+=8;
 memcpy((char*)mapped+dst-1024,(char*)localDepth+src,4);transferCount++;
}
uint64_t smg_now_ns(void){return 0;}
void smg_log(const char *fmt,...){}
'''+probe+r'''
int main(void) {
 for(unsigned i=0;i<512;i++)localDepth[i]=(i*32767u<<8)|0x5a;
 NebulaScreenProbe q[3]={{0,0,0,0,0,0},{NEBULA_FRAME_UNITS/2,NEBULA_FRAME_UNITS/2,0,0,0,0},{-1,-1,123,0,0,0}},out[3];
 rsx_probe(7,q,3);assert(transferCount==2 && transferWords==34 && transferStage==0);assert(!rsx_probe_results(7,out,3));
 frameLabel=1;poll_probes();assert(rsx_probe_results(7,out,3)==3);assert(out[0].value==0);assert(out[2].user_x==123 && out[2].x==-1);
 float expected=(float)(localDepth[8*32+16]>>8)/16777215.0f;assert(fabsf(out[1].value-expected)<1e-7f);
 assert(!rsx_probe_results(7,out,2));assert(!rsx_probe_results(8,out,3));
 gFrames=2;localDepth[0]=0xffffff00;rsx_probe(7,q,3);assert(rsx_probe_results(7,out,3)==3 && out[0].value==0);
 frameLabel=2;poll_probes();assert(rsx_probe_results(7,out,3)==3 && out[0].value==1);
 gFrames=3;for(int i=0;i<17;i++)rsx_probe(7,q,3);assert(gProbeSkipped==1);
 frameLabel=3;poll_probes();for(int i=0;i<16;i++)assert(!gProbeFlight[i].count);
 rsx_probe(7,q,257);assert(gProbeSkipped==2);
 q[0].x=NAN;gFrames=4;rsx_probe(7,q,3);frameLabel=4;poll_probes();assert(rsx_probe_results(7,out,3)==3 && out[0].x==-1);
 puts("Actual screen-probe code: async fence, Z24S8 endpoints/coordinates, marker preservation, channel/capacity isolation, ring exhaustion and invalid inputs passed");
}
'''
 (d/'probes.c').write_text(test)
 inc=['-I'+str(h),'-I'+str(r.parent/'ref/nebula/native/include')]
 subprocess.run(['cc','-O2',*inc,str(d/'probes.c'),'-lm','-o',str(d/'probes')],check=True);subprocess.run([str(d/'probes')],check=True)
 coretest=r'''#include "'''+str(h/'render_core.c')+'''"
#include <assert.h>
#include <stdio.h>
int sh_vertex(uint64_t a,const ShIn*b,const float(*c)[4],RVarying*d){return 0;}
int main(void) {
 ShIn in={0};in.pos[0]=2;in.pos[1]=3;in.pos[2]=-5;in.uv[0][0]=.3f;in.uv[0][1]=.7f;
 in.uv[1][0]=.2f;in.uv[1][1]=.8f;in.uv[2][0]=.125f;
 for(int k=0;k<4;k++){in.color0[k]=(k+1)*.2f;in.color1[k]=(k+1)*.1f;}
 Pipeline pl={0};pl.desc.pixel=NEBULA_PROGRAM_SITE | (uint64_t)NEBULA_SHADER_PARTICLE<<1;
 pl.desc.vertex=pl.desc.pixel;gPipelines=&pl;gPipelinesCount=1;
 NebulaFrameItem item={0};item.pipeline=1;item.flags=NEBULA_ITEM_RING|NEBULA_ITEM_PARTICLE;
 assert(item_drawable(&item));item.flags|=NEBULA_ITEM_WIDE;assert(!item_drawable(&item));
 item.flags=NEBULA_ITEM_PARTICLE;assert(!item_drawable(&item));item.flags=NEBULA_ITEM_RING|NEBULA_ITEM_PARTICLE;item.pipeline=2;assert(!item_drawable(&item));
 Proj p={0};for(int k=0;k<4;k++)p.m[k][k]=1;p.vw=1280;p.vh=720;
 float rows[6][4]={{1,0,0,0},{0,1,0,0},{0,0,1,0}};gRows=rows;
 RVertex out;shade_vertex(&in,0,&pl,NULL,NULL,0,0,1,&p,&out);
 assert(!memcmp(out.v.color,in.color0,16));assert(!memcmp(out.v.color1,in.color1,16));
 assert(out.v.uv[0][0]==.3f && out.v.uv[0][1]==.7f && out.v.uv[0][2]==.125f);
 assert(out.v.uv[1][0]==.2f && out.v.uv[1][1]==.8f && out.v.uv[1][2]==1);
 puts("Actual stripe/ring particle vertex path preserves primary/secondary colors, projected q and corner coordinates");
}
'''
 (d/'core.c').write_text(coretest)
 subprocess.run(['clang','-O2','-ffunction-sections','-fdata-sections','-Wl,--gc-sections',*inc,str(d/'core.c'),'-lm','-o',str(d/'core')],check=True);subprocess.run([str(d/'core')],check=True)
 cpp='#include "shader_rt.h"\n#include "particle_fast.h"\n#include <cassert>\n#include <cstdio>\nusing namespace sh;\nfloat3 sw_rgb(float4 v){return float3(v.x,v.y,v.z);}\nfloat2 sw_xy(float4 v){return float2(v.x,v.y);}\nstatic float4 samples[2];\nfloat4 tex2D(int tex,float2 uv){return samples[tex];}\n'
 for i in range(24):
  s=(h/f'shaders/particle_fast{i}.fcg').read_text()
  s=s.replace('void main(',f'void fast{i}(').replace('uniform ','').replace('sampler2D','int').replace('out float4 outColor','float4& outColor')
  s=re.sub(r'\s*:\s*(?:COLOR\d*|TEXCOORD\d*|TEXUNIT\d*)','',s)
  s=re.sub(r'\b(\w+)\.rgb',r'sw_rgb(\1)',s)
  s=re.sub(r'\b(\w+)\.xy',r'sw_xy(\1)',s)
  s=re.sub(r'\b(\w+)\.a\b',r'\1.w',s)
  cpp+=s+'\n'
 cpp+='typedef void(*Fast)(float4,float4,float4,int,float4&);\nFast funcs[]={'+','.join('fast%d'%i for i in range(24))+'};\n'
 cpp+=r'''
static unsigned rng=1;static float rnd(){rng=rng*1664525+1013904223;return float(rng>>8)*(3.0f/16777215)-1;}
static bool compare(int op,int a,int ref){return op==0?false:op==1?a<ref:op==2?a==ref:op==3?a<=ref:op==4?a>ref:op==5?a!=ref:op==6?a>=ref:true;}
int main(){
 float m[23][4]={};m[22][0]=m[22][1]=7;
 for(int mode=0;mode<6;mode++)for(int alpha=0;alpha<2;alpha++)for(int child=0;child<2;child++){
  m[21][0]=mode;m[21][1]=alpha;m[21][2]=child*8;int index=particle_fast_variant(m,23);assert(index==mode*4+alpha*2+child);
  for(int k=0;k<1000;k++){
   float4 prm(rnd(),rnd(),rnd(),rnd()),env(rnd(),rnd(),rnd(),rnd()),uv(.2f,.7f,1,0),actual;
   samples[0]=float4(rnd(),rnd(),rnd(),rnd());samples[1]=float4(rnd(),rnd(),rnd(),rnd());
   funcs[index](prm,env,uv,child,actual);float4 t=samples[child];
   for(int c=0;c<3;c++){float e=mode==0?t[c]:mode==1?prm[c]*t[c]:mode==2?prm[c]+(1-prm[c])*t[c]:mode==3?env[c]+(prm[c]-env[c])*t[c]:mode==4?env[c]+prm[c]*t[c]:prm[c];assert(actual[c]==saturate(e));}
   assert(actual.w==(alpha==0?t.w*prm.w:prm.w));
  }
 }
 m[21][2]=0;
 for(int a=0;a<8;a++)for(int b=0;b<8;b++)for(int logic=0;logic<4;logic++){
  m[22][0]=a;m[22][1]=b;m[22][2]=logic;
  if(particle_fast_variant(m,23)<0)continue;
  for(int ref0=0;ref0<256;ref0+=51)for(int ref1=0;ref1<256;ref1+=51)for(int val=0;val<256;val++){
   bool x=compare(a,val,ref0),y=compare(b,val,ref1);bool pass=logic==0?x&&y:logic==1?x||y:logic==2?x!=y:x==y;assert(pass);
  }
 }
 for(int flags=1;flags<16;flags++)if(flags!=8){m[21][2]=flags;assert(particle_fast_variant(m,23)<0);}
 m[21][2]=0;m[19][3]=1;assert(particle_fast_variant(m,23)<0);
 puts("24000 compiled generated fast-particle shader cases match original color/alpha; conservative alpha/fog/indirect/secondary/projected gates passed");
}
'''
 (d/'fast.cpp').write_text(cpp)
 subprocess.run(['clang++','-O2','-ffp-contract=off',*inc,str(d/'fast.cpp'),'-o',str(d/'fast')],check=True);subprocess.run([str(d/'fast')],check=True)
