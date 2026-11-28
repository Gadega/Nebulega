from pathlib import Path
import subprocess,tempfile
r=Path('~/smg-ps3/nebula-ps3')
# Execute the actual SPU handler natively with checked DMA stand-ins. This checks
# protocol/layout/bounds, not hardware scheduling or SPU floating-point behavior.
with tempfile.TemporaryDirectory(prefix='smg-batch-check-') as tmp:
 d=Path(tmp);(d/'sys').mkdir()
 (d/'spu_intrinsics.h').write_text('unsigned spu_read_signal1(void);\n')
 (d/'spu_mfcio.h').write_text('''#include <stdint.h>
void mfc_put(void*,uint64_t,unsigned,unsigned,unsigned,unsigned);
void mfc_get(void*,uint64_t,unsigned,unsigned,unsigned,unsigned);
void mfc_write_tag_mask(unsigned);unsigned mfc_read_tag_status_all(void);
''')
 (d/'sys/spu_thread.h').write_text('void spu_thread_exit(unsigned);\n')
 (d/'sys/thread.h').write_text('void sysThreadYield(void);\n')
 (d/'sys/spu.h').write_text('''#include <stdint.h>
typedef unsigned sys_spu_group_t;typedef unsigned sys_spu_thread_t;
typedef struct {unsigned unused;} sysSpuImage;
typedef struct {const char *name;unsigned nsize;} sysSpuThreadGroupAttribute;
typedef struct {const char *name;unsigned nsize,option;} sysSpuThreadAttribute;
typedef struct {uint64_t a,b,c,d;} sysSpuThreadArgument;
#define SPU_SIGNAL1_OVERWRITE 1
#define SPU_SIGNAL2_OVERWRITE 2
int sysSpuInitialize(int,int);int sysSpuImageImport(sysSpuImage*,const void*,int);
int sysSpuThreadGroupCreate(unsigned*,unsigned,unsigned,sysSpuThreadGroupAttribute*);
int sysSpuThreadInitialize(unsigned*,unsigned,unsigned,sysSpuImage*,sysSpuThreadAttribute*,sysSpuThreadArgument*);
int sysSpuThreadSetConfiguration(unsigned,unsigned);int sysSpuThreadGroupStart(unsigned);
int sysSpuThreadGroupDestroy(unsigned);int sysSpuThreadGroupTerminate(unsigned,unsigned);
int sysSpuThreadWriteSignal(unsigned,unsigned,unsigned);
''')
 wrapper=r'''#include <assert.h>
#include <stdint.h>
#include <string.h>
static unsigned signal_ea;
unsigned spu_read_signal1(void){unsigned a=signal_ea;signal_ea=0;return a;}
void mfc_put(void *ls,uint64_t ea,unsigned n,unsigned t,unsigned a,unsigned b){
 assert(n && n<=16384 && !(n&15) && !((uintptr_t)ls&15) && !(ea&15));memcpy((void*)(uintptr_t)ea,ls,n);
}
void mfc_get(void *ls,uint64_t ea,unsigned n,unsigned t,unsigned a,unsigned b){
 assert(n && n<=16384 && !(n&15) && !((uintptr_t)ls&15) && !(ea&15));memcpy(ls,(void*)(uintptr_t)ea,n);
}
void mfc_write_tag_mask(unsigned m){assert(m==2);}unsigned mfc_read_tag_status_all(void){return 2;}
void spu_thread_exit(unsigned s){}
#define __SPU__ 1
#define main worker_main
#include "'''+str(r/'host/spu/worker_spu.c')+'''"
#undef main
void mock_worker_run(unsigned ea){signal_ea=ea;worker_main();}
'''
 (d/'worker.c').write_text(wrapper)
 test=r'''#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <stdarg.h>
#include "spu_jobs.h"
#include "sys/spu.h"
void mock_worker_run(unsigned);
static int inject,limit=5;static unsigned calls,pending[5],pendingCount;
int sysSpuInitialize(int a,int b){return 0;}int sysSpuImageImport(sysSpuImage*a,const void*b,int c){return 0;}
int sysSpuThreadGroupCreate(unsigned*g,unsigned n,unsigned p,sysSpuThreadGroupAttribute*a){*g=1;return n>(unsigned)limit?-1:0;}
int sysSpuThreadInitialize(unsigned*t,unsigned g,unsigned i,sysSpuImage*a,sysSpuThreadAttribute*b,sysSpuThreadArgument*c){*t=i;return 0;}
int sysSpuThreadSetConfiguration(unsigned a,unsigned b){return 0;}int sysSpuThreadGroupStart(unsigned a){return 0;}
int sysSpuThreadGroupDestroy(unsigned a){return 0;}int sysSpuThreadGroupTerminate(unsigned a,unsigned b){return 0;}
int sysSpuThreadWriteSignal(unsigned t,unsigned s,unsigned ea){calls++;if(inject==1)return -1;if(inject==2)return 0;if(inject==4){pending[pendingCount++]=ea;return 0;}mock_worker_run(ea);if(inject==3)((WorkerJob*)(uintptr_t)ea)->status=1;return 0;}
void sysThreadYield(void){for(unsigned i=0;i<pendingCount;i++)mock_worker_run(pending[i]);pendingCount=0;}
uint64_t smg_now_ns(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec*1000000000ull+t.tv_nsec;}
void smg_log(const char *fmt,...){(void)fmt;}
static unsigned rng=1;
static float rnd(void){rng=rng*1664525+1013904223;return (float)(int)(rng>>16)/32768-1;}
int main(int argc,char **argv) {
 if(argc>1)limit=atoi(argv[1]);if(argc>2)inject=atoi(argv[2]);
 _Static_assert(sizeof(WorkerJob)==128,"job");_Static_assert(sizeof(PaletteInput)==480,"palette");


 /* Multi-emitter batches reuse the geometry buffers only after flushing them. */
 static ParticleContext batchContexts[16];static ParticleRequest requests[16];
 static float batchSources[16][64*12][4];
 static unsigned char batchDest[16][64*48*228] __attribute__((aligned(128)));
 static ParticleOutput batchRef[48];
 for(unsigned trial=0;trial<24;trial++) {
  for(unsigned k=0;k<16;k++) {
   ParticleContext *c=&batchContexts[k];memset(c,0,sizeof(*c));c->verts=trial?3*(1+(k+trial)%6):6;
   for(unsigned i=0;i<3;i++)for(unsigned j=0;j<4;j++)c->matrix[i][j]=rnd();
   for(unsigned i=0;i<4;i++)for(unsigned j=0;j<4;j++)c->projection[i][j]=rnd();
   c->viewport[2]=1280;c->viewport[3]=720;
   for(unsigned i=0;i<48;i++)for(unsigned j=0;j<4;j++){c->pp[i][j]=rnd();c->st[i][j]=rnd();}
   for(unsigned i=0;i<64*12;i++)for(unsigned j=0;j<4;j++)batchSources[k][i][j]=rnd();
   for(unsigned i=0;i<64;i++){uint32_t words[4]={rng,~rng,k%4,0};memcpy(batchSources[k][i*12+9],words,16);}
   unsigned count=trial?1+(k*7+trial*3)%64:8;
   requests[k]=(ParticleRequest){c,batchSources[k],count,12,batchDest[k],228};
   memset(batchDest[k],0xcd,sizeof(batchDest[k]));
  }
  /* Stage a small geometry draw and a palette before particle staging. */
  static float geomInput[6*22],geomRows[24],geomDest[6*22],geomRef[6*22];
  for(unsigned i=0;i<24;i++)geomRows[i]=rnd();
  for(unsigned v=0;v<6;v++){for(unsigned i=0;i<22;i++)geomInput[v*22+i]=rnd();uint32_t dm=0;memcpy(geomInput+v*22+3,&dm,4);worker_place(geomInput+v*22,geomRef+v*22,geomRows,1);}
  int geometryQueued=spu_batch_add(geomInput,6,(const float(*)[4])geomRows,1,geomDest);
  PaletteInput palette={0};palette.scale_free=1;palette.joint[0][0]=palette.joint[0][5]=palette.joint[0][10]=1;
  float paletteOut[24],paletteRef[24];worker_palette(&palette,paletteRef);int paletteQueued=spu_palette_add(&palette,paletteOut);
  uint32_t mask=spu_particle_batch(requests,16);
  spu_batch_flush();spu_palette_flush();
  if(geometryQueued)assert(!memcmp(geomDest,geomRef,sizeof(geomDest)));
  if(paletteQueued)assert(!memcmp(paletteOut,paletteRef,96));
  if(trial==0 && limit && (!inject||inject==4))assert(mask);
  for(unsigned k=0;k<16;k++) {
   if(mask&(1u<<k))for(unsigned i=0;i<requests[k].count;i++) {
    worker_particle(&batchContexts[k],batchSources[k]+i*12,batchRef);
    for(unsigned v=0;v<batchContexts[k].verts;v++)assert(!memcmp(batchDest[k]+(i*batchContexts[k].verts+v)*228,batchRef+v,228));
   }
   else for(unsigned i=0;i<sizeof(batchDest[k]);i++)assert(batchDest[k][i]==0xcd);
  }
 }
 assert(!spu_particle_batch(requests,17));assert(!spu_particle_batch(NULL,16));
 /* Invalid worker descriptors must fail before out-of-bounds DMA. */
 static WorkerJob bad __attribute__((aligned(128)));static WorkerParticleSlice invalidSlice __attribute__((aligned(128)));
 for(unsigned failure=0;failure<7;failure++) {
  memset(&bad,0,sizeof(bad));bad.opcode=5;bad.ticket=123;bad.count=bad.matrices=1;
  bad.input=(uintptr_t)batchSources;bad.output=(uintptr_t)batchDest;bad.rows=(uintptr_t)batchContexts;
  bad.reserved[0]=(uintptr_t)&invalidSlice;invalidSlice=(WorkerParticleSlice){0,0,0,1};batchContexts[0].verts=6;
  if(failure==0)invalidSlice.input=0xffffffff;
  if(failure==1)invalidSlice.output=0xffffffff;
  if(failure==2)invalidSlice.context=1;
  if(failure==3)invalidSlice.count=65;
  if(failure==4)batchContexts[0].verts=49;
  if(failure==5)bad.count=15;
  if(failure==6)bad.input+=4;
  mock_worker_run((uintptr_t)&bad);assert(bad.status==1&&bad.done==123);
 }
 _Static_assert(sizeof(ParticleContext)==1680,"particle context");_Static_assert(sizeof(ParticleOutput)==240,"particle output");
 static float particleSrc[64*12][4];static unsigned char particleDest[64*48*228];
 ParticleContext context={0};ParticleOutput result[48];
 for(unsigned trial=0;trial<32;trial++) {
  context.verts=3*(1+trial%16);
  for(unsigned a=0;a<3;a++)for(unsigned b=0;b<4;b++)context.matrix[a][b]=rnd();
  for(unsigned a=0;a<4;a++)for(unsigned b=0;b<4;b++)context.projection[a][b]=rnd();
  context.viewport[0]=3;context.viewport[1]=7;context.viewport[2]=1280;context.viewport[3]=720;
  for(unsigned a=0;a<48;a++)for(unsigned b=0;b<4;b++){context.pp[a][b]=rnd();context.st[a][b]=rnd();}
  /* Actual canonical triangle corners have repeated inputs. */
  for(unsigned a=0;a<48;a++)if(a%6==3||a%6==4){unsigned from=a-(a%6==3?3:2);memcpy(context.pp[a],context.pp[from],16);memcpy(context.st[a],context.st[from],16);}
  for(unsigned a=0;a<64*12;a++)for(unsigned b=0;b<4;b++)particleSrc[a][b]=rnd();
  for(unsigned a=0;a<64;a++){uint32_t words[4]={rng,~rng,trial%4,0};memcpy(particleSrc[a*12+9],words,16);}
  memset(particleDest,0xcd,sizeof(particleDest));
  int done=spu_particle_expand(&context,particleSrc,64,12,particleDest,228);
  if(done) {
   for(unsigned a=0;a<64;a++){
    worker_particle(&context,particleSrc+a*12,result);
    for(unsigned v=0;v<context.verts;v++)assert(!memcmp(particleDest+(a*context.verts+v)*228,result+v,228));
   }
  } else for(unsigned a=0;a<sizeof(particleDest);a++)assert(particleDest[a]==0xcd);
  assert(!spu_particle_expand(&context,particleSrc,65,12,particleDest,228));
  assert(!spu_particle_expand(&context,particleSrc,64,9,particleDest,228));
  assert(!spu_particle_expand(&context,particleSrc,64,12,particleDest,240));
 }
 static float rows[8][256*24],src[2048*22],dst[100][2048*22],expected[2048*22];
 for(int k=0;k<8;k++)for(int i=0;i<256*24;i++)rows[k][i]=rnd();
 for(int k=0;k<100;k++) {
  unsigned n=1+(k*137)%2048,matrices=1+(k*37)%256;
  for(unsigned i=0;i<n;i++) {
   for(int j=0;j<22;j++)src[i*22+j]=rnd();
   uint32_t dm=i%17==0?0xffffffffu:i%300;memcpy(src+i*22+3,&dm,4);
   worker_place(src+i*22,expected+i*22,rows[k%8],matrices);
  }
  memset(dst[k],0xcc,sizeof(dst[k]));
  if(!spu_batch_add(src,n,(const float(*)[4])rows[k%8],matrices,dst[k]))
   memcpy(dst[k],expected,n*88);
  /* src may change immediately: submission must snapshot it. */
  if(k%7==6 || k==99)spu_batch_flush();
  /* Persist expected separately to verify pending work after final flush. */
  FILE *f=tmpfile();assert(f);fwrite(expected,88,n,f);rewind(f);
  spu_batch_flush();float *ref=malloc(n*88);assert(fread(ref,88,n,f)==n);fclose(f);
  assert(memcmp(dst[k],ref,n*88)==0);free(ref);
 }
 /* Hundreds of tiny odd meshes must remain independent through shared dispatches. */
 for(int round=0;round<30;round++) {
  static float small[80][127*22],ref[80][127*22];
  for(int k=0;k<80;k++) {
   unsigned n=1+(k*13)%127,matrices=1+k%31;
   for(unsigned i=0;i<n;i++){for(int j=0;j<22;j++)src[i*22+j]=rnd();uint32_t dm=i%matrices;memcpy(src+i*22+3,&dm,4);worker_place(src+i*22,ref[k]+i*22,rows[k%8],matrices);}
   memset(small[k],0xcd,sizeof(small[k]));
   if(!spu_batch_add(src,n,(const float(*)[4])rows[k%8],matrices,small[k]))memcpy(small[k],ref[k],n*88);
  }
  spu_batch_flush();
  for(int k=0;k<80;k++){unsigned n=1+(k*13)%127;assert(!memcmp(small[k],ref[k],n*88));}
 }
 static PaletteInput a[640];static float pal[640][24],refpal[640][24];
 for(int k=0;k<640;k++) {
  memset(&a[k],0,sizeof(a[k]));a[k].mixes=k%5;a[k].weighted=k&1;a[k].apply_view=(k>>1)&1;a[k].scale_free=(k>>2)&1;
  for(int j=0;j<12;j++) {a[k].view[j]=rnd();for(int b=0;b<4;b++){a[k].joint[b][j]=rnd();a[k].bind[b][j]=rnd();}}
  for(int j=0;j<4;j++)a[k].weight[j]=(j+1)/10.0f;
  if(k%3)for(int j=0;j<3;j++)a[k].normal_scale[j]=rnd();
  worker_palette(&a[k],refpal[k]);
  if(!spu_palette_add(&a[k],pal[k]))memcpy(pal[k],refpal[k],96);
 }
 spu_palette_flush();assert(!memcmp(pal,refpal,sizeof(pal)));
 assert(calls || limit==0);spu_jobs_shutdown();
 printf("Actual worker protocol + checked DMA + geometry/palette/particle/batch/fallback passed (workers=%d fault=%d)\n",limit,inject);
}
'''

 # Additional executable: real core->dispatcher->worker->CPU clipping integration.
 coretest=test
 coretest=coretest.replace('limit,inject);\n}','limit,inject);return 0;\n}')
 coretest=coretest.replace('#include "spu_jobs.h"','#define __PPU__ 1\n#include "'+str(r/'host/render_core.c')+'"')
 coretest=coretest.replace('int main(int argc,char **argv) {','int protocol_main(int argc,char **argv) {',1)
 coretest+=r"""
int main(int argc,char **argv) {
 if(argc>1)limit=atoi(argv[1]);if(argc>2)inject=atoi(argv[2]);
 static float instances[66*12][4],matrix[3][4];
 static RVertex got[64*48],expected[64*48],clippedCopy[64*48*3];
 NebulaFrameList list={0};list.instance_rows=instances;NebulaFrameItem item={0};item.ring_at=12;
 Proj projection={0};PartDraw draw={0};draw.l=&list;draw.it=&item;draw.p=&projection;draw.m=matrix;draw.per=12;
 for(unsigned trial=0;trial<32;trial++) {
  unsigned verts=3*(1+trial%16);draw.verts=verts;
  for(unsigned i=0;i<66*12;i++)for(unsigned k=0;k<4;k++)instances[i][k]=rnd();
  for(unsigned i=0;i<3;i++)for(unsigned k=0;k<4;k++)matrix[i][k]=rnd();
  for(unsigned i=0;i<4;i++)for(unsigned k=0;k<4;k++)projection.m[i][k]=rnd();
  projection.vx=7;projection.vy=11;projection.vw=1280;projection.vh=720;
  if(trial%7==0)memset(projection.m[3],0,16); // explicit zero clip-w fallback
  for(unsigned i=0;i<66;i++){uint32_t words[4]={rng,~rng,trial%4,0};memcpy(instances[i*12+9],words,16);}
  particle_corners(&draw,trial%150,trial%32);
  gGpuOff=1;particle_chunk(&draw,1,64,expected); // original scalar CPU path
  memset(got,0xcd,sizeof(got));gGpuOff=0;particle_chunk(&draw,1,64,got);
  assert(!memcmp(got,expected,64*verts*sizeof(RVertex)));
  const RVertex *clipped;unsigned actualCount=clip_triangles(&projection,got,64*verts,1,&clipped);
  assert(actualCount<=64*48*3);memcpy(clippedCopy,clipped,actualCount*sizeof(RVertex));
  unsigned expectedCount=clip_triangles(&projection,expected,64*verts,1,&clipped);
  assert(actualCount==expectedCount&&!memcmp(clippedCopy,clipped,actualCount*sizeof(RVertex)));
 }
 assert(calls||limit==0);spu_jobs_shutdown();
 printf("Particle integration:core dispatch + checked DMA + original near/eye clipping passed (workers=%d fault=%d)\n",limit,inject);
}
"""
 (d/'core_check.c').write_text(coretest)
 subprocess.run(['clang','-O2','-ffp-contract=off','-fno-pie','-no-pie','-ffunction-sections','-fdata-sections','-Wl,--gc-sections','-I'+str(d),'-I'+str(r/'host'),'-I'+str(r.parent/'ref/nebula/native/include'),str(d/'core_check.c'),str(d/'worker.c'),str(r/'host/spu_jobs.c'),'-lm','-o',str(d/'core_check')],check=True)
 for workers,fault in [(5,0),(3,0),(1,0),(0,0),(5,1),(5,2),(5,3),(5,4)]:
  subprocess.run([str(d/'core_check'),str(workers),str(fault)],check=True)

 (d/'check.c').write_text(test)
 subprocess.run(['cc','-O2','-ffp-contract=off','-fno-pie','-no-pie','-I'+str(d),'-I'+str(r/'host'),'-I'+str(r.parent/'ref/nebula/native/include'),str(d/'check.c'),str(d/'worker.c'),str(r/'host/spu_jobs.c'),'-o',str(d/'check')],check=True)
 for workers,fault in [(5,0),(3,0),(1,0),(0,0),(5,1),(5,2),(5,3),(5,4)]:
  subprocess.run([str(d/'check'),str(workers),str(fault)],check=True)
