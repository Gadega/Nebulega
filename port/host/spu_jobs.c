#include "mix_voice.h" /* MIX_SPUS */
#include <stdlib.h>
#include <malloc.h>
#include <string.h>
#include <sys/spu.h>
#include <sys/thread.h>
#include "spu_jobs.h"
#include <nebula_ps3_animation_host.h>
#include "spu/worker_spu_bin.h"
extern uint64_t smg_now_ns(void);
extern void smg_log(const char*,...);
#ifndef SMG_SPU_WORKERS
#define SMG_SPU_WORKERS 5
#endif
static sysSpuImage image;
static sys_spu_group_t group;
static sys_spu_thread_t threads[5];
static WorkerJob jobs[5];
static float *input,*output,*pose;
static int attempted,ready,active,disabledFlag;
#define disabled __atomic_load_n(&disabledFlag,__ATOMIC_RELAXED)
static uint32_t ticket,batches,vertices,failures,uses[5];
static uint64_t stagingNs,waitNs;
static uint32_t batchDraws,batchVerts,batchGroups,paletteCount,paletteGroups,batchCpuVerts,batchSpuVerts,paletteCpu;
static uint64_t batchNs,paletteNs;
static uint32_t particleGroups,particleCount,particleVertices,particleBatchedDraws;
static WorkerParticleSlice particleSlices[5][16] __attribute__((aligned(128)));
static uint64_t particleNs;
static WorkerSlice slices[5][64] __attribute__((aligned(128)));
static uint32_t sliceCount[5],vertexCount[5],matrixCount[5];
static float *sliceDest[5][64];
static const float *poseKey[5][64];
static PaletteInput *paletteInput;
static float *paletteOutput,*paletteDest[320];
static uint32_t prepare_finish_impl(void);
static void prepare_stats(void);
static void animation_stats(void);
static uint32_t pendingPalette;
static uint32_t renderDepth;
static uint32_t poolOwner; /* 0 idle,1 parked render work,2 game producer,3 active render API */
static int preparePending;
static int render_enter(void) {
 if(renderDepth){renderDepth++;return 1;}
 uint32_t owner=__atomic_load_n(&poolOwner,__ATOMIC_ACQUIRE);
 if((!owner&&__sync_bool_compare_and_swap(&poolOwner,0,3)) ||
    (owner==1&&__sync_bool_compare_and_swap(&poolOwner,1,3))){renderDepth=1;return 1;}
 return 0;
}
static void render_leave(void) {
 if(renderDepth)--renderDepth;if(renderDepth)return;
 int parked=active||pendingPalette||preparePending;
 for(unsigned i=0;i<5;i++)parked=parked||sliceCount[i];
 __atomic_store_n(&poolOwner,parked?1:0,__ATOMIC_RELEASE);
}

void spu_jobs_disable(int off) { __atomic_store_n(&disabledFlag,off,__ATOMIC_RELAXED); }
static int start(void) {
 if(attempted||disabled)return ready;
 attempted=1;
 int limit=SMG_SPU_WORKERS; if(limit>5)limit=5;
 /* Six SPUs in all: the mixer has one, and the skinning SPU (skin_async.c) another when it runs. A group is only run with
    all its threads at once, so a five-thread pool beside both was starved, timed out at boot and left the PPU doing it all. */
 { extern int skin_async_ready(void); extern int smg_rays_spus(void); extern int gMixSpuLimit; extern int render_rsx_enc_spus(void); extern int smg_pose_spus(void); const int left=6-gMixSpuLimit-(skin_async_ready()?1:0)-smg_rays_spus()-render_rsx_enc_spus()-smg_pose_spus(); if(limit>left)limit=left; } /* the mixer's SPUs (audio.c) */
 /* PS Move mode (ps3_move.c): libgem's SPURS holds one more SPU. */
 { extern int move_mode_active(void); if(move_mode_active() && limit>1)limit--; }
 if(limit<=0)return 0;
 /* for the workers there are (five until the mixer, skinning, rays, encoder and poses took SPUs of their own) */
 input=memalign(128,limit*JOB_VERTICES*88); output=memalign(128,limit*JOB_VERTICES*88);
 pose=memalign(128,limit*JOB_MATRICES*96);
 paletteInput=memalign(128,320*sizeof(PaletteInput));paletteOutput=memalign(128,320*96);
 if(!input||!output||!pose||!paletteInput||!paletteOutput)return 0;
 (void)sysSpuInitialize(6,0);
 if(sysSpuImageImport(&image,smg_worker_spu,0))return 0;
 for(int n=limit;n>0;n--) {
  sysSpuThreadGroupAttribute ga; memset(&ga,0,sizeof(ga)); ga.name="smg-workers";ga.nsize=12;
  if(sysSpuThreadGroupCreate(&group,n,200,&ga))continue;
  int ok=1;
  for(int i=0;i<n;i++) {
   sysSpuThreadAttribute ta; sysSpuThreadArgument args;
   memset(&ta,0,sizeof(ta));memset(&args,0,sizeof(args));ta.name="smg-place";ta.nsize=10;
   if(sysSpuThreadInitialize(&threads[i],group,i,&image,&ta,&args) ||
      sysSpuThreadSetConfiguration(threads[i],SPU_SIGNAL1_OVERWRITE|SPU_SIGNAL2_OVERWRITE)) {ok=0;break;}
  }
  if(ok && !sysSpuThreadGroupStart(group)) {ready=n;break;}
  sysSpuThreadGroupDestroy(group);
 }
 smg_log("[spu-workers] %d geometry workers, priority 200; audio remains separate\n",ready);
 return ready;
}
uint32_t spu_jobs_submit_impl(const float *src,uint32_t count,const float (*rows)[4],uint32_t matrices) {
 if(count<512 || !src || !rows || !matrices || matrices>JOB_MATRICES || disabled || !start())return 0;
 uint64_t t=smg_now_ns();
 active=count/256; if(active>ready)active=ready;
 uint32_t prefix=count&~1u; if(prefix>(uint32_t)active*JOB_VERTICES)prefix=active*JOB_VERTICES;
 memcpy(input,src,prefix*88);memcpy(pose,rows,matrices*96);
 if(!++ticket)++ticket;
 uint32_t offset=0;
 for(int i=0;i<active;i++) {
  uint32_t n=((prefix-offset)/(active-i))&~1u;
  WorkerJob *j=&jobs[i];memset(j,0,sizeof(*j));
  j->input=(uintptr_t)(input+offset*22);j->output=(uintptr_t)(output+offset*22);j->rows=(uintptr_t)pose;
  j->count=n;j->matrices=matrices;j->ticket=ticket;j->opcode=1;offset+=n;
 }
 __sync_synchronize();
 for(int i=0;i<active;i++)if(sysSpuThreadWriteSignal(threads[i],0,(uint32_t)(uintptr_t)&jobs[i])) {
  failures++;spu_jobs_shutdown();__atomic_store_n(&disabledFlag,1,__ATOMIC_RELAXED);return 0;
 }
 for(int i=0;i<active;i++)uses[i]++;
 batches++;vertices+=prefix;stagingNs+=smg_now_ns()-t;return prefix;
}
int spu_jobs_wait_impl(void) {
 uint64_t t=smg_now_ns();
 for(;;) {
  int done=1,bad=0;
  __sync_synchronize();
  for(int i=0;i<active;i++) {
   volatile WorkerJob *j=&jobs[i];if(j->done!=ticket)done=0;else if(j->status)bad=1;
  }
  if(done && !bad) {waitNs+=smg_now_ns()-t;active=0;return 1;}
  if(bad || smg_now_ns()-t>50000000) {
   failures++;waitNs+=smg_now_ns()-t;spu_jobs_shutdown();__atomic_store_n(&disabledFlag,1,__ATOMIC_RELAXED);
   smg_log("[spu-workers] failed/timed out; private DMA buffers quarantined, CPU fallback\n");return 0;
  }
  sysThreadYield();
 }
}
const float *spu_jobs_result(void) {return output;}
void spu_jobs_shutdown(void) {if(ready)sysSpuThreadGroupTerminate(group,0);ready=active=0;}
void spu_jobs_stats(void) {
 if(!__sync_bool_compare_and_swap(&poolOwner,0,3)&&!__sync_bool_compare_and_swap(&poolOwner,1,3))return;
 prepare_stats();animation_stats();
 smg_log("[spu-batch] %u small/medium draws %u vertices in %u dispatch groups; palettes %u matrices in %u groups\n",
 batchDraws,batchVerts,batchGroups,paletteCount,paletteGroups);
 smg_log("[spu-batch-cost] geometry SPU %u vertices CPU %u; flush %.2f ms; palette CPU %u matrices, flush %.2f ms\n",
 batchSpuVerts,batchCpuVerts,(double)batchNs/1e6,paletteCpu,(double)paletteNs/1e6);
 batchDraws=batchVerts=batchGroups=paletteCount=paletteGroups=batchCpuVerts=batchSpuVerts=paletteCpu=0;
 batchNs=paletteNs=0;
 smg_log("[spu-particles] %u particles %u vertices in %u groups; stage/dispatch/wait/copy %.2f ms\n",
 particleCount,particleVertices,particleGroups,(double)particleNs/1e6);
 smg_log("[spu-particle-batch] %u small emitter draws prepared across shared dispatches\n",particleBatchedDraws);
 particleBatchedDraws=0;particleGroups=particleCount=particleVertices=0;particleNs=0;
 smg_log("[spu-workers] %u batches %u vertices; stage/dispatch %.2f ms wait %.2f ms; jobs %u/%u/%u/%u/%u failures %u\n",
 batches,vertices,(double)stagingNs/1e6,(double)waitNs/1e6,uses[0],uses[1],uses[2],uses[3],uses[4],failures);
 batches=vertices=0;stagingNs=waitNs=0;memset(uses,0,sizeof(uses));
 render_leave();
}

/* All entry points are render-thread-only. Staging stays private on timeout. */
static int dispatch_jobs(int n) {
 active=n;if(!++ticket)++ticket;
 for(int i=0;i<n;i++){jobs[i].ticket=ticket;jobs[i].done=0;jobs[i].status=1;}
 __sync_synchronize();
 for(int i=0;i<n;i++)if(sysSpuThreadWriteSignal(threads[i],0,(uint32_t)(uintptr_t)&jobs[i])) {
  failures++;spu_jobs_shutdown();__atomic_store_n(&disabledFlag,1,__ATOMIC_RELAXED);return 0;
 }
 for(int i=0;i<n;i++)uses[i]++;
 return 1;
}
static int launch_jobs(int n) {return dispatch_jobs(n) && spu_jobs_wait_impl();}

void spu_batch_flush_impl(void) {
 int n=0;uint32_t total=0;
 for(int i=0;i<5;i++)if(sliceCount[i]){n=i+1;total+=vertexCount[i];}
 if(!n)return;
 uint64_t flushStart=smg_now_ns();
 int ok=0;
 if(ready && !disabled && total>=512) {
  for(int i=0;i<n;i++) {
   WorkerJob *j=&jobs[i];memset(j,0,sizeof(*j));j->opcode=3;
   j->input=(uintptr_t)(input+i*JOB_VERTICES*22);j->output=(uintptr_t)(output+i*JOB_VERTICES*22);
   j->rows=(uintptr_t)(pose+i*JOB_MATRICES*24);j->count=vertexCount[i];j->matrices=matrixCount[i];
   j->reserved[0]=(uint32_t)(uintptr_t)slices[i];j->reserved[1]=sliceCount[i];
  }
  ok=launch_jobs(n);batchGroups++;
 }
 for(int i=0;i<n;i++)for(uint32_t k=0;k<sliceCount[i];k++) {
  WorkerSlice *s=&slices[i][k];
  if(ok)batchSpuVerts+=s->count;else batchCpuVerts+=s->count;
  if(ok)memcpy(sliceDest[i][k],output+(i*JOB_VERTICES+s->offset)*22,s->count*88);
  else for(uint32_t v=0;v<s->count;v++)worker_place(input+(i*JOB_VERTICES+s->offset+v)*22,
   sliceDest[i][k]+v*22,pose+(i*JOB_MATRICES+s->matrix_base)*24,s->matrices);
 }
 batchNs+=smg_now_ns()-flushStart;
 memset(sliceCount,0,sizeof(sliceCount));memset(vertexCount,0,sizeof(vertexCount));memset(matrixCount,0,sizeof(matrixCount));
}
int spu_batch_add_impl(const float *src,uint32_t count,const float (*rows)[4],uint32_t matrices,float *dest) {
 if(!src||!dest||!count||count>JOB_VERTICES||!matrices||matrices>JOB_MATRICES||disabled||!start())return 0;
 uint64_t t=smg_now_ns();
 for(int retry=0;retry<2;retry++) {
  int best=-1;uint32_t base=0;int reuse=0;
  for(int i=0;i<ready;i++) {
   uint32_t at=matrixCount[i];int found=0;
   for(uint32_t k=0;k<sliceCount[i];k++)if(poseKey[i][k]==(const float*)rows && slices[i][k].matrices==matrices) {
    at=slices[i][k].matrix_base;found=1;break;
   }
   if(sliceCount[i]<64 && vertexCount[i]+((count+1)&~1u)<=JOB_VERTICES &&
      (found||at+matrices<=JOB_MATRICES) && (best<0||vertexCount[i]<vertexCount[best])) {best=i;base=at;reuse=found;}
  }
  if(best>=0) {
   int i=best;uint32_t k=sliceCount[i]++,at=vertexCount[i];
   slices[i][k]=(WorkerSlice){at,count,base,matrices};sliceDest[i][k]=dest;poseKey[i][k]=(const float*)rows;
   memcpy(input+(i*JOB_VERTICES+at)*22,src,count*88);
   if(count&1)memset(input+(i*JOB_VERTICES+at+count)*22,0,88);
   if(!reuse){memcpy(pose+(i*JOB_MATRICES+base)*24,rows,matrices*96);matrixCount[i]+=matrices;}
   vertexCount[i]+=(count+1)&~1u;batchDraws++;batchVerts+=count;stagingNs+=smg_now_ns()-t;return 1;
  }
  stagingNs+=smg_now_ns()-t;spu_batch_flush();t=smg_now_ns();if(disabled)return 0;
 }
 return 0;
}
void spu_palette_flush_impl(void) {
 if(!pendingPalette)return;
 uint64_t flushStart=smg_now_ns();
 int ok=0;uint32_t n=pendingPalette;
 if(ready && !disabled && n>=32) {
  int groups=(n+63)/64;
  for(int i=0;i<groups;i++) {
   WorkerJob *j=&jobs[i];memset(j,0,sizeof(*j));j->opcode=2;
   j->input=(uintptr_t)(paletteInput+i*64);j->output=(uintptr_t)(paletteOutput+i*64*24);
   j->count=n-i*64;if(j->count>64)j->count=64;
  }
  ok=launch_jobs(groups);paletteGroups++;if(ok)paletteCount+=n;
 }
 for(uint32_t i=0;i<n;i++) {
  if(ok)memcpy(paletteDest[i],paletteOutput+i*24,96);
  else worker_palette(&paletteInput[i],paletteDest[i]);
 }
 if(!ok)paletteCpu+=n;
 paletteNs+=smg_now_ns()-flushStart;pendingPalette=0;
}
int spu_palette_add_impl(const PaletteInput *a,float *dest) {
 if(disabled||!start())return 0;
 if(pendingPalette==(uint32_t)ready*64)spu_palette_flush();
 if(disabled)return 0;
 paletteInput[pendingPalette]=*a;paletteDest[pendingPalette++]=dest;return 1;
}

/* Synchronous render-thread entry: buffers are shared only between completed job
   groups. A failed/timed-out group remains quarantined; caller runs old CPU code. */
/* Packed particle expansion (opcode 8): each SPU writes its share of the vertices straight in RVertex form (228 bytes)
   into one contiguous buffer of its own, and the renderer reads them there: no PPU copy out (the title screen's stars
   were ~13000 vertices, ~3 MB a frame copied 228 bytes at a time). Each job but the last covers a multiple of 4
   particles, so every job starts 16-byte aligned. The buffer is used again only by the next call, after the renderer
   has drawn (and the backend copied) this chunk, as it did with its own vertex array before. */
static unsigned char *packedParticles;
enum { PACKED_PARTICLE_BYTES=PARTICLE_JOB_MAX_COUNT*PARTICLE_JOB_MAX_VERTS*228+128 };
const void *spu_particle_expand_impl(const ParticleContext *c,const float (*src)[4],uint32_t count,
 uint32_t per,void *dest,uint32_t destStride) {
 (void)dest;
 /* Up to 64 particles a worker (its local store's most), as many workers as are ready: fewer round trips a draw. The
    packed bank holds 64 * 48 vertices, so a call's vertices stay within that. */
 if(!c||!src||destStride!=228 || per<10 || !count || count>5u*PARTICLE_JOB_MAX_COUNT ||
    c->verts<3 || c->verts>PARTICLE_JOB_MAX_VERTS || c->verts%3 || per>UINT32_MAX/count ||
    count*c->verts>PARTICLE_JOB_MAX_COUNT*PARTICLE_JOB_MAX_VERTS ||
    count*c->verts<384 || disabled || active || !start())return NULL;
 if(count>(uint32_t)ready*PARTICLE_JOB_MAX_COUNT)return NULL;
 spu_batch_flush();spu_palette_flush();if(disabled||!ready)return NULL;
 if(!packedParticles && !(packedParticles=memalign(128,PACKED_PARTICLE_BYTES)))return NULL;
 const uint64_t t=smg_now_ns();uint32_t at=0;int n=0;
 for(int i=0;i<ready && at<count;i++) {
  uint32_t take=(count-at+(ready-i)-1)/(ready-i);
  if(at+take<count)take=(take+3)&~3u; /* not the last: a multiple of 4, so the next job starts 16-aligned */
  if(take>PARTICLE_JOB_MAX_COUNT)take=PARTICLE_JOB_MAX_COUNT;
  if(take>count-at)take=count-at;
  if(!take)break;
  float *in=input+i*JOB_VERTICES*22;
  for(uint32_t k=0;k<take;k++)memcpy((char*)in+k*160,src+(at+k)*per,160);
  memcpy(pose+i*JOB_MATRICES*24,c,sizeof(*c));
  WorkerJob *j=&jobs[i];memset(j,0,sizeof(*j));j->opcode=8;j->count=take;
  j->input=(uintptr_t)in;j->output=(uintptr_t)(packedParticles+(size_t)at*c->verts*228);j->rows=(uintptr_t)(pose+i*JOB_MATRICES*24);
  at+=take;n++;
 }
 if(at!=count)return NULL;
 int ok=launch_jobs(n);particleGroups++;
 if(ok)particleCount+=count,particleVertices+=count*c->verts;
 particleNs+=smg_now_ns()-t;return ok?packedParticles:NULL;
}

uint32_t spu_particle_batch_impl(const ParticleRequest *requests,uint32_t requestCount) {
 if(!requests||!requestCount||requestCount>16||disabled||active)return 0;
 uint32_t eligible=0,valid=0;
 for(uint32_t k=0;k<requestCount;k++) {
  const ParticleRequest *r=requests+k;const ParticleContext *c=r->context;
  if(c&&r->source&&r->dest&&r->dest_stride==228&&r->per>=10&&r->count&&r->count<=64&&
     r->per<=UINT32_MAX/r->count&&c->verts>=3&&c->verts<=48&&c->verts%3==0&&
     r->count*c->verts<=JOB_VERTICES*88u/sizeof(ParticleOutput)) {
   eligible+=r->count*c->verts;valid|=1u<<k;
  }
 }
 if(eligible<384||!start())return 0;
 spu_batch_flush();spu_palette_flush();if(disabled||!ready)return 0;
 uint64_t t=smg_now_ns();uint32_t inputs[5]={0},outputs[5]={0},slices[5]={0},ids[5][16],mask=0;int groups=0;
 for(uint32_t k=0;k<requestCount;k++)if(valid&(1u<<k)) {
  const ParticleRequest *r=requests+k;uint32_t verts=r->context->verts*r->count;int best=-1;
  for(int i=0;i<ready;i++)if(slices[i]<14 && inputs[i]+r->count<=JOB_VERTICES*88u/160 &&
     outputs[i]+verts<=JOB_VERTICES*88u/sizeof(ParticleOutput) && (best<0||outputs[i]<outputs[best]))best=i;
  if(best<0)continue;
  int i=best;uint32_t s=slices[i]++;ids[i][s]=k;
  particleSlices[i][s]=(WorkerParticleSlice){inputs[i],outputs[i],s,r->count};
  char *in=(char*)(input+i*JOB_VERTICES*22);
  for(uint32_t p=0;p<r->count;p++)memcpy(in+(inputs[i]+p)*160,r->source+p*r->per,160);
  memcpy((char*)(pose+i*JOB_MATRICES*24)+s*sizeof(ParticleContext),r->context,sizeof(ParticleContext));
  inputs[i]+=r->count;outputs[i]+=verts;mask|=1u<<k;if(i+1>groups)groups=i+1;
 }
 uint32_t total=0;for(int i=0;i<groups;i++)total+=outputs[i];
 if(total<384)return 0;
 for(int i=0;i<groups;i++) {
  WorkerJob *j=&jobs[i];memset(j,0,sizeof(*j));j->opcode=5;j->count=j->matrices=slices[i];
  j->input=(uintptr_t)(input+i*JOB_VERTICES*22);j->output=(uintptr_t)(output+i*JOB_VERTICES*22);
  j->rows=(uintptr_t)(pose+i*JOB_MATRICES*24);j->reserved[0]=(uint32_t)(uintptr_t)particleSlices[i];
 }
 int ok=launch_jobs(groups);particleGroups++;
 if(ok)for(int i=0;i<groups;i++)for(uint32_t s=0;s<slices[i];s++) {
  const ParticleRequest *r=requests+ids[i][s];const WorkerParticleSlice *v=&particleSlices[i][s];
  const ParticleOutput *out=(const ParticleOutput*)(output+i*JOB_VERTICES*22)+v->output;
  for(uint32_t k=0;k<r->count*r->context->verts;k++)memcpy((char*)r->dest+k*228,out+k,228);
  particleBatchedDraws++;particleCount+=r->count;particleVertices+=r->count*r->context->verts;
 }
 particleNs+=smg_now_ns()-t;return ok?mask:0;
}


/* Two independent DMA banks: geometry may already be staged while particles
   are gathered. One signal carries both jobs; no intermediate PPU wait/copy. */
static float *particleInputBank,*particleOutputBank,*particlePoseBank;
static WorkerJob prepareChain[5][2] __attribute__((aligned(128)));
static ParticleRequest prepareRequests[16];
static uint32_t prepareIds[5][16],prepareSlices[5],prepareMask,prepareGeometry,prepareCompletedMask,prepareReady;
static uint64_t prepareStarted,prepareDispatchNs,prepareOverlapNs,prepareWaitNs,prepareSpinNs,prepareCopyBytes;
static uint32_t prepareGroups;
static uint32_t prepare_dispatch_impl(const ParticleRequest *requests,uint32_t requestCount) {
 if(preparePending || active)return 0;
 if(disabled || !start()){spu_batch_flush_impl();spu_palette_flush_impl();return 0;}
 spu_palette_flush();
 if(disabled)return 0;
 prepareCompletedMask=0;__atomic_store_n(&prepareReady,0,__ATOMIC_RELEASE);
 uint64_t startNs=smg_now_ns();uint32_t geomTotal=0;
 for(int i=0;i<ready;i++)geomTotal+=vertexCount[i];
 if(geomTotal && geomTotal<512){spu_batch_flush();geomTotal=0;}
 uint32_t valid=0,eligible=0;
 if(requests && requestCount<=16)for(uint32_t k=0;k<requestCount;k++) {
  const ParticleRequest *v=requests+k;const ParticleContext *c=v->context;
  if(c&&v->source&&v->dest&&v->dest_stride==228&&v->per>=10&&v->count&&v->count<=64&&
   v->per<=UINT32_MAX/v->count&&c->verts>=3&&c->verts<=48&&c->verts%3==0&&!((uintptr_t)v->dest&15)&&
   v->count*c->verts<=JOB_VERTICES*88u/sizeof(ParticleOutput)) {
    valid|=1u<<k;eligible+=v->count*c->verts;
  }
 }
 if(eligible>=384 && !particleInputBank) {
  particleInputBank=memalign(128,5*JOB_VERTICES*88);
  particleOutputBank=memalign(128,5*JOB_VERTICES*88);
  particlePoseBank=memalign(128,5*JOB_MATRICES*96);
  if(!particleInputBank||!particleOutputBank||!particlePoseBank) {
   free(particleInputBank);free(particleOutputBank);free(particlePoseBank);
   particleInputBank=particleOutputBank=particlePoseBank=NULL;
  }
 }
 uint32_t inputs[5]={0},outputs[5]={0};prepareMask=0;
 memset(prepareSlices,0,sizeof(prepareSlices));
 if(eligible>=384 && particleInputBank)for(uint32_t k=0;k<requestCount;k++)if(valid&(1u<<k)) {
  const ParticleRequest *v=requests+k;uint32_t verts=v->count*v->context->verts;int best=-1;
  for(int i=0;i<ready;i++)if(prepareSlices[i]<14 && inputs[i]+v->count<=JOB_VERTICES*88u/160 &&
   outputs[i]+verts<=JOB_VERTICES*88u/sizeof(ParticleOutput) && (best<0||outputs[i]<outputs[best]))best=i;
  if(best<0)continue;
  int i=best;uint32_t at=prepareSlices[i]++;
  prepareIds[i][at]=k;prepareRequests[k]=*v;
  /* Opcode 9: the slice's output is its destination's address; the SPU packs the vertices straight there. */
  particleSlices[i][at]=(WorkerParticleSlice){inputs[i],(uint32_t)(uintptr_t)v->dest,at,v->count};
  for(uint32_t j=0;j<v->count;j++)memcpy((char*)(particleInputBank+i*JOB_VERTICES*22)+(inputs[i]+j)*160,v->source+j*v->per,160);
  memcpy((char*)(particlePoseBank+i*JOB_MATRICES*24)+at*sizeof(ParticleContext),v->context,sizeof(ParticleContext));
  inputs[i]+=v->count;outputs[i]+=verts;prepareMask|=1u<<k;
 }
 int groups=0;
 for(int i=0;i<ready;i++) {
  uint32_t count=0;WorkerJob *c=prepareChain[i];memset(c,0,2*sizeof(*c));
  if(sliceCount[i]) {
   c[count].opcode=3;c[count].input=(uintptr_t)(input+i*JOB_VERTICES*22);c[count].output=(uintptr_t)(output+i*JOB_VERTICES*22);
   c[count].rows=(uintptr_t)(pose+i*JOB_MATRICES*24);c[count].count=vertexCount[i];c[count].matrices=matrixCount[i];
   c[count].reserved[0]=(uint32_t)(uintptr_t)slices[i];c[count].reserved[1]=sliceCount[i];count++;
  }
  if(prepareSlices[i]) {
   c[count].opcode=9;c[count].input=(uintptr_t)(particleInputBank+i*JOB_VERTICES*22);c[count].output=(uintptr_t)(particleOutputBank+i*JOB_VERTICES*22);
   c[count].rows=(uintptr_t)(particlePoseBank+i*JOB_MATRICES*24);c[count].count=c[count].matrices=prepareSlices[i];
   c[count].reserved[0]=(uint32_t)(uintptr_t)particleSlices[i];count++;
  }
  memset(&jobs[i],0,sizeof(jobs[i]));jobs[i].opcode=6;jobs[i].input=(uintptr_t)c;jobs[i].count=count;
  if(count)groups=i+1;
 }
 if(!groups)return 0;
 prepareGeometry=geomTotal;preparePending=1;prepareStarted=smg_now_ns();prepareGroups++;
 prepareDispatchNs+=prepareStarted-startNs;
 if(!dispatch_jobs(groups))return 0; /* finish() still restores geometry on failure */
 return prepareMask;
}
static uint32_t prepare_finish_impl(void) {
 if(!preparePending)return prepareCompletedMask;
 uint64_t now=smg_now_ns();prepareOverlapNs+=now-prepareStarted;
 int ok=__atomic_load_n(&prepareReady,__ATOMIC_ACQUIRE)?1:(active&&ready&&spu_jobs_wait_impl()); /* completed render outputs survive animation descriptor reuse */
 prepareSpinNs+=smg_now_ns()-now; /* the wait alone: the rest of prepareWaitNs is the PPU's copy out of the banks */
 for(int i=0;i<5;i++)for(uint32_t k=0;k<sliceCount[i];k++) {
  WorkerSlice *s=&slices[i][k];
  if(ok){memcpy(sliceDest[i][k],output+(i*JOB_VERTICES+s->offset)*22,s->count*88);batchSpuVerts+=s->count;prepareCopyBytes+=s->count*88;}
  else {batchCpuVerts+=s->count;for(uint32_t v=0;v<s->count;v++)worker_place(input+(i*JOB_VERTICES+s->offset+v)*22,
   sliceDest[i][k]+v*22,pose+(i*JOB_MATRICES+s->matrix_base)*24,s->matrices);}
 }
 if(ok)for(int i=0;i<5;i++)for(uint32_t k=0;k<prepareSlices[i];k++) {
  /* Already in place: the SPUs packed these vertices straight into the request's destination (opcode 9). */
  const ParticleRequest *r=&prepareRequests[prepareIds[i][k]];
  particleBatchedDraws++;particleCount+=r->count;particleVertices+=r->count*r->context->verts;
 }
 if(prepareGeometry)batchGroups++;if(prepareMask)particleGroups++;
 uint32_t result=ok?prepareMask:0;prepareCompletedMask=result;
 memset(sliceCount,0,sizeof(sliceCount));memset(vertexCount,0,sizeof(vertexCount));memset(matrixCount,0,sizeof(matrixCount));
 prepareWaitNs+=smg_now_ns()-now;
 preparePending=0;prepareMask=prepareGeometry=0;__atomic_store_n(&prepareReady,0,__ATOMIC_RELEASE);return result;
}

uint32_t spu_prepare_dispatch(const ParticleRequest *r,uint32_t n) {
 if(!render_enter())return 0;uint32_t result=prepare_dispatch_impl(r,n);render_leave();return result;
}
uint32_t spu_prepare_finish(void) {
 if(__atomic_load_n(&poolOwner,__ATOMIC_ACQUIRE)==2 && __atomic_load_n(&prepareReady,__ATOMIC_ACQUIRE))return prepare_finish_impl();
 if(!render_enter())return 0;uint32_t result=prepare_finish_impl();render_leave();return result;
}
int spu_prepare_pending(void){return preparePending;}

uint32_t spu_jobs_submit(const float*a,uint32_t b,const float(*c)[4],uint32_t d){if(!render_enter())return 0;prepare_finish_impl();uint32_t v=spu_jobs_submit_impl(a,b,c,d);render_leave();return v;}
int spu_jobs_wait(void){if(!render_enter())return 0;int v=spu_jobs_wait_impl();render_leave();return v;}
int spu_batch_add(const float*a,uint32_t b,const float(*c)[4],uint32_t d,float*e){if(!render_enter())return 0;prepare_finish_impl();int v=spu_batch_add_impl(a,b,c,d,e);render_leave();return v;}
void spu_batch_flush(void){if(!render_enter())return;prepare_finish_impl();spu_batch_flush_impl();render_leave();}
int spu_palette_add(const PaletteInput*a,float*b){if(!render_enter())return 0;prepare_finish_impl();int v=spu_palette_add_impl(a,b);render_leave();return v;}
void spu_palette_flush(void){if(!render_enter())return;prepare_finish_impl();spu_palette_flush_impl();render_leave();}
const void *spu_particle_expand(const ParticleContext*a,const float(*b)[4],uint32_t c,uint32_t d,void*e,uint32_t f){if(!render_enter())return NULL;prepare_finish_impl();const void *v=spu_particle_expand_impl(a,b,c,d,e,f);render_leave();return v;}
uint32_t spu_particle_batch(const ParticleRequest*a,uint32_t b){if(!render_enter())return 0;prepare_finish_impl();uint32_t v=spu_particle_batch_impl(a,b);render_leave();return v;}

static void prepare_stats(void) {
 smg_log("[spu-schedule] %u chained windows; stage %.2f ms, dispatch-to-consume %.2f ms, blocking wait/copy %.2f ms (wait %.2f, copy %.2f ms for %.1f MB); separate particle DMA bank\n",
  prepareGroups,(double)prepareDispatchNs/1e6,(double)prepareOverlapNs/1e6,(double)prepareWaitNs/1e6,
  (double)prepareSpinNs/1e6,(double)(prepareWaitNs-prepareSpinNs)/1e6,(double)prepareCopyBytes/1048576.0);
 prepareGroups=0;prepareDispatchNs=prepareOverlapNs=prepareWaitNs=prepareSpinNs=prepareCopyBytes=0;
}


/* Main/game-thread-only pose cache. Render and animation producers arbitrate
   the shared worker pool without blocking each other on a mutex. */
enum { ANIMATION_JOINTS=256,ANIMATION_CACHE=4 };
static AnimationInput animationBuild[ANIMATION_JOINTS] __attribute__((aligned(128))); /* never DMA-read; safe while acquiring the pool */
static AnimationInput animationPackets[ANIMATION_JOINTS] __attribute__((aligned(128)));
static AnimationPose animationDma[ANIMATION_JOINTS] __attribute__((aligned(128)));
static struct AnimationCache {
 const NebulaClipHeader *clip;uint32_t frame,epoch,nearest,serial,count,valid,ready;
 AnimationPose poses[ANIMATION_JOINTS] __attribute__((aligned(16)));
} animationCache[ANIMATION_CACHE];
static const AnimationPose *animationRotations[512];
static uint32_t animationSerial,animationHits,animationGroups,animationJoints,animationBusy,animationUnsupported,animationReclaimed;
static uint64_t animationStageNs,animationWaitNs;
static uint32_t animation_bits(float x){uint32_t u;memcpy(&u,&x,4);return u;}
static int animation_regular(float x){uint32_t u=animation_bits(x)&0x7fffffff;return u<0x7f800000u && (!u||u>=0x00800000u);}
static uint32_t animation_rotation_hash(float x,float y,float z) {
 uint32_t h=animation_bits(x)*2654435761u^animation_bits(y)*2246822519u^animation_bits(z)*3266489917u;
 return (h^(h>>16))&511;
}
/* The update step begins (host.c): the pose SPU's answers of the frame before are given up, and with them the notes
   of rotations that point at them. */
void smg_pose_begin(void);
void smg_animation_frame_begin(void) {
 memset(animationRotations,0,sizeof(animationRotations));
 smg_pose_begin();
}
void smg_pose_forget(void);
void smg_animation_forget(const NebulaClipHeader *clip) {
 smg_pose_forget();
 for(unsigned k=0;k<ANIMATION_CACHE;k++)if(animationCache[k].clip==clip)animationCache[k].valid=0;
 /* Rotation pointers address static cache storage, but must not survive a clip
    lifetime boundary with the same address and old contents. */
 memset(animationRotations,0,sizeof(animationRotations));
}
int smg_animation_matrix(float x,float y,float z,float *out) {
 const AnimationPose *p=animationRotations[animation_rotation_hash(x,y,z)];
 if(!p || (p->flags&4)==0 || animation_bits(x)!=animation_bits(p->transform[3]) ||
  animation_bits(y)!=animation_bits(p->transform[4]) || animation_bits(z)!=animation_bits(p->transform[5]))return 0;
 animation_copy_words(out,p->matrix,12);return 1;
}
static int animation_packet(const NebulaClipHeader *clip,const NebulaClipTrack *track,float frame,float nearest,float rest,AnimationTrackPacket *p) {
 memset(p,0,sizeof(*p));p->a=rest;
 if(!track->count)return 1;
 if(track->at>=clip->value_count)return 0;
 const float *values=(const float*)((const char*)clip+clip->values_at)+track->at;
 if(track->count==1){p->a=values[0];return animation_regular(p->a);}
 uint32_t stride=track->stride,count=track->count;
 if(stride<1||stride>4 || count>(clip->value_count-track->at)/(stride<=2?1:stride))return 0;
 if(stride<=2) {
  float at=frame;if(stride==2 && frame>=0)at+=nearest;
  if(!animation_regular(at)||(stride==2&&frame>=0&&at<0))return 0;
  if(at<0)p->a=values[0];else if(at>=(float)count)p->a=values[count-1];else p->a=values[(uint32_t)at];
  return animation_regular(p->a);
 }
 uint32_t last=(count-1)*stride;
 if(frame<values[0]){p->a=values[1];return animation_regular(p->a);}
 if(values[last]<=frame){p->a=values[last+1];return animation_regular(p->a);}
 uint32_t span=count,index=0;
 while(span>1){uint32_t half=span>>1;if(frame>=values[(index+half)*stride]){index+=half;span-=half;}else span=half;}
 if(index+1>=count)return 0;
 const float *v=values+index*stride;
 p->delta=frame-v[0];p->duration=v[stride]-v[0];p->t=p->delta/p->duration;
 p->a=v[1];p->b=v[stride+1];p->tan_a=v[stride==3?2:3];p->tan_b=v[stride+2];p->mode=track->integer_keys?2:1;
 for(unsigned i=0;i<7;i++)if(!animation_regular(((float*)p)[i]))return 0;
 return 1;
}
static int animation_claim(void) {
 if(__sync_bool_compare_and_swap(&poolOwner,0,2))return 1;
 if(!__sync_bool_compare_and_swap(&poolOwner,1,2))return 0;
 /* Finished preparation outputs are in render-private banks. Animation has
    separate packet/output storage, so it can reuse the SPUs immediately. */
 if(preparePending) {
  if(__atomic_load_n(&prepareReady,__ATOMIC_ACQUIRE))return 1;
  int complete=active>0;
  __sync_synchronize();
  for(int i=0;i<active;i++){volatile WorkerJob *j=&jobs[i];if(j->done!=ticket||j->status)complete=0;}
  if(complete){active=0;__atomic_store_n(&prepareReady,1,__ATOMIC_RELEASE);
   __atomic_fetch_add(&animationReclaimed,1,__ATOMIC_RELAXED);return 1;}
 }
 __atomic_store_n(&poolOwner,1,__ATOMIC_RELEASE);return 0;
}
const AnimationPose* smg_pose_take(const NebulaClipHeader* clip, float frame, float nearest, uint32_t joint); /* pose_async.c */
int smg_animation_pose(const NebulaClipHeader *clip,float frame,uint32_t epoch,float nearest,uint32_t joint,float *transform,float *quat) {
 if(clip && transform && quat) {
  /* sampled ahead of time by the pose SPU (pose_job.h): no key search here, no wait */
  const AnimationPose *p=smg_pose_take(clip,frame,nearest,joint);
  if(p && (p->flags&2)) {
   animation_copy_words(transform,p->transform,9);animation_copy_words(quat,p->quat,4);
   if(p->flags&4)animationRotations[animation_rotation_hash(p->transform[3],p->transform[4],p->transform[5])]=p;
   __atomic_fetch_add(&animationHits,1,__ATOMIC_RELAXED);return 1;
  }
 }
 if(!clip || !transform || !quat || clip->kind!=NEBULA_CLIP_JOINTS || clip->tracks_at<sizeof(NebulaClipHeader)||clip->targets_at>clip->size||clip->targets_at<clip->tracks_at || !animation_regular(frame)||!animation_regular(nearest))return 0;
 uint32_t count=(clip->targets_at-clip->tracks_at)/(9*sizeof(NebulaClipTrack));
 if(count<24||count>ANIMATION_JOINTS||joint>=count||clip->values_at>clip->size||clip->value_count>(clip->size-clip->values_at)/4)return 0;
 uint32_t bits=animation_bits(frame),nearBits=animation_bits(nearest);struct AnimationCache *entry=NULL,*victim=&animationCache[0];
 for(unsigned i=0;i<ANIMATION_CACHE;i++) {
  struct AnimationCache *p=&animationCache[i];
  if(p->valid&&p->clip==clip&&p->epoch==epoch&&p->frame==bits&&p->nearest==nearBits){entry=p;break;}
  if(!p->valid||p->serial<victim->serial)victim=p;
 }
 if(!entry) {
  entry=victim;entry->valid=1;entry->ready=0;entry->clip=clip;entry->epoch=epoch;entry->frame=bits;entry->nearest=nearBits;entry->count=count;
  entry->serial=++animationSerial;
  if(disabled||__atomic_load_n(&poolOwner,__ATOMIC_ACQUIRE)>1){__atomic_fetch_add(&animationBusy,1,__ATOMIC_RELAXED);return 0;}
  uint64_t startNs=smg_now_ns();const NebulaClipTrack *tracks=(const NebulaClipTrack*)((const char*)clip+clip->tracks_at);
  for(uint32_t i=0;i<count;i++)for(unsigned k=0;k<9;k++)if(!animation_packet(clip,tracks+i*9+k,frame,nearest,k%3==0?1:0,&animationBuild[i].track[k])) {
   __atomic_fetch_add(&animationUnsupported,1,__ATOMIC_RELAXED);return 0;
  }
  __atomic_fetch_add(&animationStageNs,smg_now_ns()-startNs,__ATOMIC_RELAXED);
  if(!animation_claim()){__atomic_fetch_add(&animationBusy,1,__ATOMIC_RELAXED);return 0;}
  int ok=start();
  if(ok && !disabled) {
   memcpy(animationPackets,animationBuild,count*sizeof(AnimationInput));
   uint32_t offset=0;
   for(int i=0;i<ready;i++) {
    uint32_t n=(count-offset+ready-i-1)/(ready-i);WorkerJob *j=&jobs[i];memset(j,0,sizeof(*j));
    j->opcode=7;j->count=n;j->input=(uintptr_t)(animationPackets+offset);j->output=(uintptr_t)(animationDma+offset);offset+=n;
   }
   startNs=smg_now_ns();ok=launch_jobs(ready);
   __atomic_fetch_add(&animationWaitNs,smg_now_ns()-startNs,__ATOMIC_RELAXED);
  } else ok=0;
  if(ok){memcpy(entry->poses,animationDma,count*sizeof(AnimationPose));entry->ready=1;
   __atomic_fetch_add(&animationGroups,1,__ATOMIC_RELAXED);__atomic_fetch_add(&animationJoints,count,__ATOMIC_RELAXED);
   for(uint32_t i=0;i<count;i++){AnimationPose *p=&entry->poses[i];if(p->flags&4)animationRotations[animation_rotation_hash(p->transform[3],p->transform[4],p->transform[5])]=p;}
  }
  __atomic_store_n(&poolOwner,0,__ATOMIC_RELEASE);
 }
 entry->serial=++animationSerial;
 if(!entry->ready || !(entry->poses[joint].flags&2))return 0;
 animation_copy_words(transform,entry->poses[joint].transform,9);animation_copy_words(quat,entry->poses[joint].quat,4);
 __atomic_fetch_add(&animationHits,1,__ATOMIC_RELAXED);return 1;
}
static void animation_stats(void) {
 smg_log("[spu-animation] %u pose batches %u joints %u joint poses served; %u pool-busy %u unsupported clips %u completed-window reclaims; stage %.2f ms wait %.2f ms\n",
 __atomic_exchange_n(&animationGroups,0,__ATOMIC_RELAXED),__atomic_exchange_n(&animationJoints,0,__ATOMIC_RELAXED),
 __atomic_exchange_n(&animationHits,0,__ATOMIC_RELAXED),__atomic_exchange_n(&animationBusy,0,__ATOMIC_RELAXED),
 __atomic_exchange_n(&animationUnsupported,0,__ATOMIC_RELAXED),__atomic_exchange_n(&animationReclaimed,0,__ATOMIC_RELAXED),(double)__atomic_exchange_n(&animationStageNs,0,__ATOMIC_RELAXED)/1e6,
 (double)__atomic_exchange_n(&animationWaitNs,0,__ATOMIC_RELAXED)/1e6);
}

/* DXT encoding at texture registration (render_core.c encode_record), on the game thread: the level's block rows shared
   by the SPU workers, the game thread waiting for them (2026-12-29: Ghostly's arrival, 85 ms of encoding inside one
   173 ms step). 1, or 0 (pool busy or off, a level too small: the caller encodes it). Each launch at most ~2048 blocks
   a worker (well inside the pool's 50 ms watchdog). */
int gDxtSpu = 1; /* opt dxtspu 0: the PPU encodes as before */
int gDxtVec = 1; /* opt dxtvec 0: the SPU encodes one block at a time (scalar) */
uint32_t gDxtSpuBlocks, gDxtSpuLaunches, gDxtSpuBusy;
uint64_t gDxtSpuCompute, gDxtSpuDma; /* SPU decrementer ticks (79.8 MHz), summed over the workers */
uint64_t gDxtSpuNs;
int spu_dxt_encode(const uint8_t *rgba,uint32_t w,uint32_t h,int alpha,uint8_t *out) {
 if(!gDxtSpu||disabled||w<16||(w&15)||h<4||(h&3)||((uintptr_t)out&15))return 0;
 if(!animation_claim()){gDxtSpuBusy++;return 0;}
 int ok=start();
 const uint64_t t0=smg_now_ns();
 const uint32_t bw=w/4,bh=h/4;
 uint32_t rowsPer=ready>0?(2048u*(uint32_t)ready)/bw:0;if(rowsPer<1)rowsPer=1;
 for(uint32_t r0=0;ok && !disabled && r0<bh;r0+=rowsPer) {
  const uint32_t r1=r0+rowsPer<bh?r0+rowsPer:bh,n=r1-r0;
  int used=0;uint32_t at=r0;
  for(int i=0;i<ready && at<r1;i++) {
   const uint32_t share=(r1-at+(uint32_t)(ready-i)-1)/(uint32_t)(ready-i);
   WorkerJob *j=&jobs[i];memset(j,0,sizeof(*j));
   j->opcode=10;j->input=(uintptr_t)rgba;j->output=(uintptr_t)out;j->count=w;j->matrices=h;j->rows=(uint64_t)(alpha?1:0);
   j->reserved[0]=at;j->reserved[1]=at+share;j->reserved[4]=(uint32_t)gDxtVec;at+=share;used++;
  }
  (void)n;
  ok=launch_jobs(used);gDxtSpuLaunches++;
  if(ok)for(int i=0;i<used;i++)gDxtSpuCompute+=jobs[i].reserved[2],gDxtSpuDma+=jobs[i].reserved[3];
 }
 if(ok)gDxtSpuBlocks+=bw*bh,gDxtSpuNs+=smg_now_ns()-t0;
 __atomic_store_n(&poolOwner,0,__ATOMIC_RELEASE);
 return ok && !disabled;
}

