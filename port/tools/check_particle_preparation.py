from pathlib import Path
import subprocess,tempfile
r=Path.home()/'smg-ps3/nebula-ps3';h=r/'host'
s=(h/'render_rsx.c').read_text();a=s.index('enum { PREP_PARTICLE_VERTICES=');b=s.index('static void rsx_prepare_begin',a)
cache=s[a:b]
def fn(name):
 a=s.index('static void '+name+'(');b=s.index('\n}',a)+2;return s[a:b]
code='#include "'+str(h/'render_core.c')+'"\n#include "spu_jobs.h"\n#include <assert.h>\n#include <stdio.h>\n#include <malloc.h>\n'
code+=r"""
DebugState gDbg;
enum {PREP_VERTICES=12288};static float *gPrepared,*gPreviousPrepared;static uint32_t gPreparedCount,gPreparedUsed,gPreviousCount;
typedef struct PreparedDraw {uint32_t id,key,pipeline,count,offset;} PreparedDraw;
static PreparedDraw gPreparedDraw[16],gPreviousDraw[16];
static void flush_cpu_batch(void){}
static int failAlloc,geometryFlushed;static unsigned batchCalls;
static void *test_memalign(size_t a,size_t n){return failAlloc?NULL:memalign(a,n);}
void spu_batch_flush(void){geometryFlushed=1;}
uint32_t spu_particle_batch(const ParticleRequest *req,uint32_t n){
 assert(geometryFlushed);batchCalls++;unsigned total=0;for(unsigned k=0;k<n;k++)total+=req[k].count*req[k].context->verts;
 if(total<384)return 0;
 for(unsigned k=0;k<n;k++)for(unsigned p=0;p<req[k].count;p++){
  ParticleOutput out[48];worker_particle(req[k].context,req[k].source+p*req[k].per,out);
  for(unsigned v=0;v<req[k].context->verts;v++)memcpy((char*)req[k].dest+(p*req[k].context->verts+v)*228,out+v,228);
 }
 return (1u<<n)-1;
}
"""+r'''
uint32_t spu_prepare_dispatch(const ParticleRequest*r,uint32_t n){spu_batch_flush();return spu_particle_batch(r,n);}
uint32_t spu_prepare_finish(void){return 0;}int spu_prepare_pending(void){return 0;}
'''+cache.replace('memalign(','test_memalign(')+fn('rsx_prepare_begin').replace('memalign(','test_memalign(')+fn('rsx_prepare_end')+r"""
void sh_bind(const ShRows *r){}int sh_has_vertex(uint64_t id){return 0;}
int sh_vertex(uint64_t id,const ShIn *in,const float (*m)[4],RVarying *out){return 0;}
uint64_t smg_now_ns(void){static uint64_t clock;return ++clock*100;}
void smg_log(const char *fmt,...){}void render_program_note(int why,uint64_t id){}
static RVertex captured[2][16][144];static unsigned captureCount[2],capturedVertices[2][16],captureMode;
static void capture_draw(const RDraw *d){
 unsigned i=captureCount[captureMode]++;assert(i<16&&d->vertex_count<=144);
 assert(d->site_pixel==NEBULA_SHADER_PARTICLE);capturedVertices[captureMode][i]=d->vertex_count;
 memcpy(captured[captureMode][i],d->vertices,d->vertex_count*sizeof(RVertex));
}
static unsigned seed=216;static unsigned rnd(){seed=seed*1664525u+1013904223u;return seed;}
static float rf(){return (float)(int)(rnd()>>8)/16777216.0f-.5f;}
int main(){
 static float instances[16*64*12][4],rows[6][4]={{1,0,0,0},{0,1,0,0},{0,0,1,0}},material[23][4];
 static uint32_t blockRows[1]={0},blockMatrices[1]={1};
 Pipeline pipeline={0};pipeline.desc.vertex=NEBULA_PROGRAM_SITE|(uint64_t)NEBULA_SHADER_PARTICLE_INSTANCES<<1;
 pipeline.desc.pixel=NEBULA_PROGRAM_SITE|(uint64_t)NEBULA_SHADER_PARTICLE<<1;
 gPipelines=&pipeline;gPipelinesCount=1;gRows=rows;gBlockRows=blockRows;gBlockMatrices=blockMatrices;
 NebulaFrameBlock block={0};NebulaFrameView view={0};view.orthographic=1;view.terms[0]=view.terms[2]=.01f;view.terms[4]=-.001f;
 view.viewport[2]=view.viewport[3]=NEBULA_FRAME_UNITS;
 NebulaFrameConstants constants={0};constants.slot=NONE32;constants.rows=material;constants.pixel_rows=23;
 NebulaFrameItem items[16]={0};NebulaFrameList list={0};
 list.items=items;list.item_count=16;list.blocks=&block;list.block_count=1;list.views=&view;list.view_count=1;
 list.constants=&constants;list.constants_count=1;list.instance_rows=instances;list.instance_row_count=16*64*12;
 RBackend backend={0};backend.prepare_begin=rsx_prepare_begin;backend.prepare_end=rsx_prepare_end;
 backend.prepare_particles=rsx_prepare_particles;backend.prepared_particles=rsx_prepared_particles;backend.prepare_reset=rsx_prepare_reset;
 render_init(&backend,1280,720);
 for(unsigned i=0;i<16*64*12;i++)for(unsigned k=0;k<4;k++)instances[i][k]=rf();
 for(unsigned k=0;k<16;k++){
  items[k].pipeline=1;items[k].flags=NEBULA_ITEM_INSTANCES;items[k].mesh=12;items[k].ring_at=k*64*12;items[k].ring_count=8;items[k].count=6;
  for(unsigned p=0;p<64;p++){uint32_t words[4]={rnd(),rnd(),k%4,0};memcpy(instances[items[k].ring_at+p*12+9],words,16);}
 }
 for(unsigned pass=0;pass<32;pass++){
  geometryFlushed=0;rsx_prepare_reset();rsx_prepare_begin();assert(!rsx_prepared_particles(1,0,8));
  gWidth=pass&1?640:1280;gHeight=pass&1?360:720;view.viewport[0]=(float)pass*.01f;
  for(unsigned i=0;i<16;i++)prepare_item(&list,items+i);
  assert(gPreparedParticleCount==16);rsx_prepare_end();assert(gPreparedParticleMask==65535);
  Proj projectionRows;projection(&view,&projectionRows);
  for(unsigned i=0;i<16;i++){
   PartDraw draw={0};draw.l=&list;draw.it=items+i;draw.m=rows;draw.p=&projectionRows;draw.per=12;draw.verts=6;particle_corners(&draw,0,0);
   RVertex reference[48],prepared[48],subset[12];
   gGpuOff=1;particle_chunk(&draw,0,8,reference);gGpuOff=0;const RVertex *direct=particle_chunk(&draw,0,8,prepared);assert(direct!=prepared);memcpy(prepared,direct,sizeof(prepared));
   assert(!memcmp(reference,prepared,sizeof(reference)));
   memcpy(subset,particle_chunk(&draw,3,2,subset),sizeof(subset));assert(!memcmp(subset,reference+18,sizeof(subset)));
   assert(!rsx_prepared_particles(i+1,8,1)&&!rsx_prepared_particles(i+1,UINT32_MAX,1));
  }
 }
 assert(batchCalls==32);
 /* Capacity: six64-particle quads exceed512KB; only five requests are retained. */
 ParticleContext context=gParticleContexts[0];rsx_prepare_reset();rsx_prepare_begin();
 for(unsigned i=0;i<16;i++)rsx_prepare_particles(i+1,&context,instances,64,12);
 assert(gPreparedParticleCount==5&&gPreparedParticleUsed==1920);rsx_prepare_end();assert(gPreparedParticleMask==31);
 rsx_prepare_reset();rsx_prepare_begin();assert(!rsx_prepared_particles(1,0,1));
 /* Debug, malformed list state and allocation failure decline without caching. */
 gGpuOff=1;prepare_item(&list,items);gGpuOff=0;assert(!gPreparedParticleCount);
 items[0].matrix=1;prepare_item(&list,items);items[0].matrix=0;assert(!gPreparedParticleCount);
 items[0].ring_count=65;prepare_item(&list,items);items[0].ring_count=8;assert(!gPreparedParticleCount);
 items[0].flags|=NEBULA_ITEM_WIDE;prepare_item(&list,items);items[0].flags&=~NEBULA_ITEM_WIDE;assert(!gPreparedParticleCount);
 free(gPreparedParticles);gPreparedParticles=NULL;failAlloc=1;prepare_item(&list,items);assert(!gPreparedParticleCount);
 failAlloc=0;
 /* Full real frame walker: prepare windows, draw_item, direct prepared buffer,
    original clipping and order must match a completely CPU-rendered frame. */
 static float frameRows[8][4];gRows=frameRows;gRowsCap=8;gBlockCap=1;
 block.joint_count=1;block.joints=rows;block.camera=NONE32;block.calc_mode=1;
 NebulaFramePass pass={0};pass.kind=NEBULA_PASS_DRAW;pass.item_count=16;list.passes=&pass;list.pass_count=1;
 backend.draw=capture_draw;gGpuOff=1;captureMode=0;render_submit_body(&list);
 gGpuOff=0;captureMode=1;render_submit_body(&list);
 assert(captureCount[0]==16&&captureCount[1]==16);
 for(unsigned i=0;i<16;i++)assert(capturedVertices[0][i]==capturedVertices[1][i]&&
  !memcmp(captured[0][i],captured[1][i],capturedVertices[0][i]*sizeof(RVertex)));
 free(gPrepared);free(gPreparedParticles);free(gVerts);free(gClipped);
 puts("Particle preparation:actual core hooks and backend cache,512 draws across32 view/target changes,subranges,window invalidation,512KB cap,debug/invalid/allocation fallbacks AND full frame/draw order passed");
}
"""
with tempfile.TemporaryDirectory(prefix='smg-particle-preparation-') as tmp:
 p=Path(tmp);(p/'test.c').write_text(code)
 subprocess.run(['clang','-O2','-ffp-contract=off','-fsanitize=address,undefined','-fno-omit-frame-pointer','-ffunction-sections','-fdata-sections','-Wl,--gc-sections','-I'+str(h),'-I'+str(r.parent/'ref/nebula/native/include'),str(p/'test.c'),'-lm','-o',str(p/'test')],check=True)
 subprocess.run([str(p/'test')],check=True)
