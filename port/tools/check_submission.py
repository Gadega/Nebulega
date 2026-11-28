from pathlib import Path
import runpy,re,subprocess,tempfile
r=Path.home()/'smg-ps3/nebula-ps3'
ns=runpy.run_path(str(r/'tools/check_combined_render.py'))
code=ns['code'].split('int main(void) {')[0]
old=(r/'host/render_rsx.c.before_submission').read_text()
a=old.index('static void upload_vertex_constants(');b=old.index('\nstatic uint32_t gcm_wrap',a)
ref=old[a:b].replace('upload_vertex_constants','reference_constants')
for name in ['gConstProgram','gConstValid','gConstRegs','gConstSeen','gConstSent']:
 ref=re.sub(r'\b'+name+r'\b','ref_'+name,ref)
ref=ref.replace('rsxLoadVertexProgramParameterBlock','reference_block')
s=(r/'host/render_rsx.c').read_text();a=s.index('static const float* varying_field');b=s.index('\n#include "vertex_stream.h"',a)
code+=s[a:b]+'\n#include "vertex_stream.h"\n'
code+=r"""
static const rsxVertexProgram *ref_gConstProgram;
static uint8_t ref_gConstValid[468];static float ref_gConstRegs[468][4],expectedRegs[468][4];
static unsigned ref_gConstSeen,ref_gConstSent;
static void reference_block(void*c,unsigned first,unsigned count,const float*v){memcpy(expectedRegs[first],v,count*16);}
"""+ref+r"""
static uint32_t seed=918;static uint32_t rnd(){seed=seed*1664525u+1013904223u;return seed;}
int main(void) {
 struct {rsxVertexProgram vp;rsxProgramConst cs[128];} programs[8]={0};
 float rows[64][4];RGpuMesh gm={0};gm.rows=rows;
 for(unsigned j=0;j<8;j++){
  programs[j].vp.const_off=(uint8_t*)programs[j].cs-(uint8_t*)&programs[j];programs[j].vp.num_const=128;
  for(unsigned i=0;i<128;i++){
   rsxProgramConst*c=programs[j].cs+i;c->index=rnd()%500;c->is_internal=rnd()&1;
   for(unsigned k=0;k<4;k++)c->values[k].u=rnd();
   if(!c->is_internal)c->values[0].u=rnd()%100;
  }
 }
 for(unsigned it=0;it<20000;it++) {
  for(unsigned j=0;j<64;j++)for(unsigned k=0;k<4;k++){uint32_t bits=rnd();memcpy(&rows[j][k],&bits,4);}
  gm.row_count=rnd()%65;unsigned p=(it%7)?(it/50)%8:rnd()%8;
  if(it%97==0){invalidate_draw_cache();ref_gConstProgram=0;}
  upload_vertex_constants(&programs[p].vp,&gm);reference_constants(&programs[p].vp,&gm);
  assert(!memcmp(registers,expectedRegs,sizeof(registers)));
 }
 for(unsigned it=0;it<30000;it++) {
  uint8_t layout[24];memset(layout,0xff,24);unsigned n=rnd()%12;
  for(unsigned k=0;k<n;k++){layout[k*2]=rnd()%14;layout[k*2+1]=rnd()%10;}
  RVertex v;uint32_t *bits=(uint32_t*)&v;for(unsigned k=0;k<sizeof(v)/4;k++){uint32_t b=rnd();memcpy(bits+k,&b,4);}
  v.x=(float)(int)(rnd()%1920);v.y=(float)(int)(rnd()%1080);v.z=(float)(rnd()%1000)/1000;v.w=it%13?(float)(rnd()%500)/100:0;
  float legacy[44]={0},dense[46];memset(dense,0xa5,sizeof(dense));uint32_t guard;memcpy(&guard,dense+44,4);
  const float cw=v.w!=0?1/v.w:1;
  legacy[0]=(v.x/1920.0f*2-1)*cw;legacy[1]=(1-v.y/1080.0f*2)*cw;legacy[2]=(v.z*2-1)*cw;legacy[3]=cw;
  for(unsigned k=0;k<n;k++){unsigned slot=layout[k*2+1],at=slot==8?4:slot==9?8:12+4*slot;memcpy(legacy+at,varying_field(&v.v,layout[k*2]),16);}
  StreamPlan plan;make_stream_plan(layout,&plan);assert(plan.floats<=44&&plan.floats>=4);
  pack_stream_vertex(&v,1920,1080,&plan,dense);assert(!memcmp(dense,legacy,16));
  for(unsigned slot=0;slot<10;slot++)if(plan.offset[slot]){unsigned at=slot==8?4:slot==9?8:12+4*slot;assert(!memcmp(dense+plan.offset[slot],legacy+at,16));}
  uint32_t after;memcpy(&after,dense+44,4);assert(guard==after);
 }
 for(unsigned i=0;i<10000;i++) {
  unsigned index=rnd()%16;uint32_t f=rnd()%2,o=rnd(),st=rnd()%256,sz=rnd()%5,t=rnd()%8,l=rnd()%2;
  if(i%101==0)invalidate_draw_cache();
  bind_vertex_attrib(ctx,index,f,o,st,sz,t,l);unsigned before=bindCalls;
  bind_vertex_attrib(ctx,index,f,o,st,sz,t,l);assert(before==bindCalls);
  uint32_t key[6]={f,o,st,sz,t,l};assert(!memcmp(actualBindings[index],key,sizeof(key)));
 }
 puts("Submission:20000 actual constant-upload comparisons (duplicates/sparse/NaN/invalid rows),30000 dense vertex layouts,10000 binding-cache/invalidation transitions passed");
}
"""
with tempfile.TemporaryDirectory(prefix='smg-submission-') as tmp:
 p=Path(tmp);(p/'test.c').write_text(code)
 subprocess.run(['clang','-O2','-ffp-contract=off','-fno-strict-aliasing','-std=c11','-I'+str(r/'host'),'-I'+str(r.parent/'ref/nebula/native/include'),str(p/'test.c'),'-lm','-o',str(p/'test')],check=True)
 subprocess.run([str(p/'test')],check=True)
