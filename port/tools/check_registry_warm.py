from pathlib import Path
import subprocess,tempfile,re
r=Path.home()/'smg-ps3/nebula-ps3';h=r/'host'
old=(h/'render_core.c.before_registry_warm').read_text();actual=(h/'render_core.c').read_text()
names=set(re.findall(r'\b(?:render_[a-z_]+|g[A-Z]\w*)\b',old))
reference='\n'.join('#define '+name+' reference_'+name for name in sorted(names))+'\n'+old
main=r"""
#include <assert.h>
#include <stdio.h>
#include <time.h>
uint32_t reference_render_texture_table(void*,const NebulaFrameTexture*,uint32_t);
uint32_t reference_render_texture_table_find(const NebulaFrameTexture*,uint32_t);
uint32_t reference_render_material_register(void*,const float (*)[4],uint32_t,uint32_t);
uint32_t reference_render_material_find(const float (*)[4],uint32_t,uint32_t);
uint32_t reference_render_pipeline_register(void*,const NebulaPipelineDesc*,const NebulaLayoutInput*);
uint32_t reference_render_pipeline_find(const NebulaPipelineDesc*,const NebulaLayoutInput*);
static unsigned seed=147;static unsigned rnd(){seed=seed*1664525u+1013904223u;return seed;}
int main(){
 static float material[128][32][4];static NebulaFrameTexture tables[128][8];
 static NebulaLayoutInput layouts[128][8];static NebulaPipelineDesc pipelines[128];
 for(unsigned k=0;k<128;k++){
  for(unsigned i=0;i<32;i++)for(unsigned j=0;j<4;j++){uint32_t bits=rnd();memcpy(&material[k][i][j],&bits,4);}
  for(unsigned b=0;b<sizeof(tables[k]);b++)((unsigned char*)tables[k])[b]=rnd()>>24;
  for(unsigned b=0;b<sizeof(layouts[k]);b++)((unsigned char*)layouts[k])[b]=rnd()>>24;
  memset(&pipelines[k],0,sizeof(pipelines[k]));pipelines[k].vertex=((uint64_t)rnd()<<32)|rnd();pipelines[k].pixel=((uint64_t)rnd()<<32)|rnd();
  pipelines[k].state=rnd();pipelines[k].position_stride=rnd()%128;pipelines[k].input_count=k%9;
 }
 unsigned operations=0;
 for(unsigned op=0;op<TEST_OPERATIONS;op++){
  unsigned k=rnd()%128,vr=k%13,pr=32-vr,n=k%9;
  // Reuse scratch addresses with changing contents and arbitrary floating bits.
  float rows[32][4];NebulaFrameTexture table[8];NebulaLayoutInput inputs[8];NebulaPipelineDesc desc=pipelines[k];
  memcpy(rows,material[k],sizeof(rows));memcpy(table,tables[k],sizeof(table));memcpy(inputs,layouts[k],sizeof(inputs));
  if(op%7==0){unsigned at=rnd()%128;uint32_t bits=rnd();memcpy((char*)rows+at*4,&bits,4);}
  if(op%11==0)table[0].texture^=op;
  if(op%13==0)inputs[0].offset^=op;
  if(op%17==0){gWarmTable[op%256]=UINT32_MAX;gWarmMaterial[op%256]=UINT32_MAX;gWarmPipeline[op%256]=UINT32_MAX;}
  uint32_t a=render_material_find(rows,vr,pr),b=reference_render_material_find(rows,vr,pr);assert(a==b);
  a=render_material_register(NULL,rows,vr,pr);b=reference_render_material_register(NULL,rows,vr,pr);assert(a==b);
  assert(render_material_find(rows,vr,pr)==a);operations++;
  a=render_texture_table_find(table,n);b=reference_render_texture_table_find(table,n);assert(a==b);
  a=render_texture_table(NULL,table,n);b=reference_render_texture_table(NULL,table,n);assert(a==b);
  assert(render_texture_table_find(table,n)==a);operations++;
  a=render_pipeline_find(&desc,inputs);b=reference_render_pipeline_find(&desc,inputs);assert(a==b);
  a=render_pipeline_register(NULL,&desc,inputs);b=reference_render_pipeline_register(NULL,&desc,inputs);assert(a==b);
  assert(render_pipeline_find(&desc,inputs)==a);operations++;
 }
 assert(gRegistryWarmHits>0);
 // Same hot material: compare whole lookup cost, not just hash throughput.
 float (*rows)[4]=material[0];uint32_t id=render_material_register(NULL,rows,8,24);
 assert(id==reference_render_material_register(NULL,rows,8,24));
 clock_t t=clock();volatile uint32_t sink=0;for(unsigned i=0;i<20000;i++)sink+=render_material_find(rows,8,24);double warm=(double)(clock()-t)/CLOCKS_PER_SEC;
 t=clock();for(unsigned i=0;i<20000;i++)sink+=reference_render_material_find(rows,8,24);double original=(double)(clock()-t)/CLOCKS_PER_SEC;
 printf("Registry:%u exact old/new ID/find/register traces passed; %u validated warm hits; native repeated-material lookup %.3fms vs original %.3fms (not PS3 timing)\n",operations,gRegistryWarmHits,warm*1000,original*1000);
}
"""
with tempfile.TemporaryDirectory(prefix='smg-registry-warm-') as tmp:
 p=Path(tmp);(p/'reference.c').write_text(reference)
 for collision in [False,True]:
  source=actual
  if collision:
   a=source.index('static uint64_t hash_mix(');b=source.index('\n#define HASH_SEED',a)
   source=source[:a]+'static uint64_t hash_mix(uint64_t h,const void*b,size_t n){return 1;}\n'+source[b:]
   a=source.index('static uint32_t registry_hint(');b=source.index('\nstatic uint64_t table_hash',a)
   source=source[:a]+'static uint32_t registry_hint(const void*p,size_t n,uint32_t t){return 0;}\nstatic uint32_t pipeline_hint(const NebulaPipelineDesc*d){return 0;}\n'+source[b:]
  (p/'actual.c').write_text(source+'\n'+main)
  command=['clang','-O2','-std=gnu11','-DTEST_OPERATIONS='+str(6000 if collision else 60000),'-fsanitize=address,undefined','-fno-omit-frame-pointer','-ffunction-sections','-fdata-sections','-Wl,--gc-sections','-I'+str(h),'-I'+str(r.parent/'ref/nebula/native/include'),str(p/'actual.c'),str(p/'reference.c'),'-lm','-o',str(p/'check')]
  subprocess.run(command,check=True);subprocess.run([str(p/'check')],check=True)
