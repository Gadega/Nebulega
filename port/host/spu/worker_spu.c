#include <spu_intrinsics.h>
#include <spu_mfcio.h>
#include <sys/spu_thread.h>
#include "spu_jobs.h"
static AnimationInput animationInput[16] __attribute__((aligned(128)));
static AnimationPose animationOutput[16] __attribute__((aligned(128)));
static WorkerJob job,chainRoot;
static WorkerJob chain[2] __attribute__((aligned(128)));
static WorkerPoseVector vectorRows[JOB_MATRICES] __attribute__((aligned(128)));
static ParticleContext particleContext;
static WorkerParticleSlice particleSlices[16] __attribute__((aligned(128)));
static float particleRows[10][4] __attribute__((aligned(128)));
static ParticleOutput particleOutput[PARTICLE_JOB_MAX_VERTS] __attribute__((aligned(128)));
/* Opcode 8 (packed particles): all of a job's particle rows in one get, and the vertices packed to the renderer's
   228-byte RVertex in a stream put out in 16-byte-aligned runs, so the PPU reads them in place instead of copying. */
static float packInput[PARTICLE_JOB_MAX_COUNT*40] __attribute__((aligned(128)));
static unsigned char packStream[16384] __attribute__((aligned(128)));
static float rows[JOB_MATRICES*24] __attribute__((aligned(128)));
static float input[128*JOB_FLOATS] __attribute__((aligned(128)));
static float output[128*JOB_FLOATS] __attribute__((aligned(128)));
static WorkerSlice slices[64] __attribute__((aligned(128)));
static PaletteInput palettes[32] __attribute__((aligned(128)));
static float palette_out[32*24] __attribute__((aligned(128)));
static void dma(void *ls,uint64_t ea,unsigned bytes,int put) {
 while(bytes) { unsigned n=bytes>16384?16384:bytes;
  if(put)mfc_put(ls,ea,n,1,0,0); else mfc_get(ls,ea,n,1,0,0);
  mfc_write_tag_mask(2); mfc_read_tag_status_all();
  ls=(char*)ls+n; ea+=n; bytes-=n;
 }
}
/* Expands count particles whose rows are already in packInput and streams their vertices, packed to RVertex
   (228 bytes), to ea (16-byte aligned). The last put is rounded up to 16 bytes: callers leave room behind. */
static void stream_particles(unsigned count,uint32_t verts,uint64_t ea) {
 uint32_t filled=0;
 for(unsigned i=0;i<count;i++) {
  worker_particle(&particleContext,(const float(*)[4])(packInput+i*40),particleOutput);
  for(uint32_t v=0;v<verts;v++){__builtin_memcpy(packStream+filled,&particleOutput[v],228);filled+=228;}
  if(filled>=4096) { /* at most 4095+48*228 = 15039 bytes held: inside the 16 KB stream */
   const uint32_t n=filled&~15u;dma(packStream,ea,n,1);ea+=n;
   for(uint32_t k=0;k<filled-n;k++)packStream[k]=packStream[n+k];
   filled-=n;
  }
 }
 if(filled)dma(packStream,ea,(filled+15)&~15u,1);
}
static void execute_job(void) {
 job.status=1;
 if(job.opcode==7 && job.count && job.count<=256 && !((job.input|job.output)&15)) {
  job.status=0;
  for(unsigned i=0;i<job.count;i+=16) {
   unsigned n=job.count-i;if(n>16)n=16;
   dma(animationInput,job.input+(uint64_t)i*sizeof(AnimationInput),n*sizeof(AnimationInput),0);
   for(unsigned k=0;k<n;k++)worker_animation(&animationInput[k],&animationOutput[k]);
   dma(animationOutput,job.output+(uint64_t)i*sizeof(AnimationPose),n*sizeof(AnimationPose),1);
  }
 }

 if(job.opcode==0)job.status=0;
  if(job.opcode==1 && job.count && job.count<=JOB_VERTICES && !(job.count&1) &&
     job.matrices && job.matrices<=JOB_MATRICES && !((job.input|job.output|job.rows)&15)) {
   dma(rows,job.rows,job.matrices*96,0);
   worker_prepare_vectors(rows,vectorRows,job.matrices);
   for(unsigned i=0;i<job.count;i+=128) {
    unsigned n=job.count-i; if(n>128)n=128;
    dma(input,job.input+(uint64_t)i*88,n*88,0);
    for(unsigned k=0;k<n;k++)worker_place_vector(input+k*22,output+k*22,vectorRows,job.matrices);
    dma(output,job.output+(uint64_t)i*88,n*88,1);
   }
   job.status=0;
  }
  if(job.opcode==3 && job.count<=JOB_VERTICES && job.matrices && job.matrices<=JOB_MATRICES &&
     job.reserved[1] && job.reserved[1]<=64 && !((job.input|job.output|job.rows|job.reserved[0])&15)) {
   dma(rows,job.rows,job.matrices*96,0);
   worker_prepare_vectors(rows,vectorRows,job.matrices);
   dma(slices,job.reserved[0],job.reserved[1]*16,0);
   job.status=0;
   for(unsigned s=0;s<job.reserved[1];s++) {
    WorkerSlice *v=&slices[s];
    if(!v->count || v->count>JOB_VERTICES || v->offset>JOB_VERTICES || (v->offset&1) || v->offset+((v->count+1)&~1u)>job.count ||
       !v->matrices || v->matrix_base+v->matrices>job.matrices) {job.status=1;break;}
    for(unsigned i=0;i<v->count;i+=128) {
     unsigned n=v->count-i;if(n>128)n=128;unsigned bytes=((n+1)&~1u)*88;
     dma(input,job.input+(uint64_t)(v->offset+i)*88,bytes,0);
     for(unsigned k=0;k<n;k++)worker_place_vector(input+k*22,output+k*22,vectorRows+v->matrix_base,v->matrices);
     dma(output,job.output+(uint64_t)(v->offset+i)*88,bytes,1);
    }
   }
  }
  if(job.opcode==2 && job.count && job.count<=64 && !((job.input|job.output)&15)) {
   job.status=0;
   for(unsigned i=0;i<job.count;i+=32) {
    unsigned n=job.count-i;if(n>32)n=32;
    dma(palettes,job.input+(uint64_t)i*sizeof(PaletteInput),n*sizeof(PaletteInput),0);
    for(unsigned k=0;k<n;k++) {
     if(palettes[k].mixes>4) {job.status=1;break;}
     worker_palette(&palettes[k],palette_out+k*24);
    }
    if(job.status)break;
    dma(palette_out,job.output+(uint64_t)i*96,n*96,1);
   }
  }
  if(job.opcode==4 && job.count && job.count<=PARTICLE_JOB_MAX_COUNT && !((job.input|job.output|job.rows)&15)) {
   dma(&particleContext,job.rows,sizeof(particleContext),0);
   uint32_t verts=particleContext.verts;
   if(verts>=3 && verts<=PARTICLE_JOB_MAX_VERTS && verts%3==0 &&
      (uint64_t)job.count*verts*sizeof(ParticleOutput)<=JOB_VERTICES*88u) {
    job.status=0;
    for(unsigned i=0;i<job.count;i++) {
     dma(particleRows,job.input+(uint64_t)i*160,160,0);
     worker_particle(&particleContext,particleRows,particleOutput);
     dma(particleOutput,job.output+(uint64_t)i*verts*sizeof(ParticleOutput),verts*sizeof(ParticleOutput),1);
    }
   }
  }
  if(job.opcode==8 && job.count && job.count<=PARTICLE_JOB_MAX_COUNT && !((job.input|job.output|job.rows)&15)) {
   dma(&particleContext,job.rows,sizeof(particleContext),0);
   const uint32_t verts=particleContext.verts;
   if(verts>=3 && verts<=PARTICLE_JOB_MAX_VERTS && verts%3==0) {
    job.status=0;
    dma(packInput,job.input,job.count*160,0);
    stream_particles(job.count,verts,job.output);
   }
  }
  /* Opcode 9: as 5 (look-ahead particle slices), each slice's vertices packed straight to its own destination:
     slice.output is the destination's address (16-byte aligned, room behind it), not an offset in the output bank. */
  if(job.opcode==9 && job.count && job.count<=14 && job.matrices && job.matrices<=14 &&
     !((job.input|job.rows|job.reserved[0])&15)) {
   dma(particleSlices,job.reserved[0],job.count*sizeof(WorkerParticleSlice),0);job.status=0;
   for(unsigned s=0;s<job.count;s++) {
    WorkerParticleSlice *v=particleSlices+s;
    if(!v->count || v->count>PARTICLE_JOB_MAX_COUNT || v->context>=job.matrices || (v->output&15) ||
       v->input>JOB_VERTICES*88u/160 || v->count>JOB_VERTICES*88u/160-v->input) {job.status=1;break;}
    dma(&particleContext,job.rows+(uint64_t)v->context*sizeof(ParticleContext),sizeof(ParticleContext),0);
    uint32_t verts=particleContext.verts;
    if(verts<3 || verts>PARTICLE_JOB_MAX_VERTS || verts%3) {job.status=1;break;}
    dma(packInput,job.input+(uint64_t)v->input*160,v->count*160,0);
    stream_particles(v->count,verts,v->output);
   }
  }
  if(job.opcode==5 && job.count && job.count<=14 && job.matrices && job.matrices<=14 &&
     !((job.input|job.output|job.rows|job.reserved[0])&15)) {
   dma(particleSlices,job.reserved[0],job.count*sizeof(WorkerParticleSlice),0);job.status=0;
   for(unsigned s=0;s<job.count;s++) {
    WorkerParticleSlice *v=particleSlices+s;
    if(!v->count || v->count>PARTICLE_JOB_MAX_COUNT || v->context>=job.matrices ||
       v->input>JOB_VERTICES*88u/160 || v->count>JOB_VERTICES*88u/160-v->input) {job.status=1;break;}
    dma(&particleContext,job.rows+(uint64_t)v->context*sizeof(ParticleContext),sizeof(ParticleContext),0);
    uint32_t verts=particleContext.verts;
    if(verts<3 || verts>PARTICLE_JOB_MAX_VERTS || verts%3 || v->output>JOB_VERTICES*88u/sizeof(ParticleOutput) ||
       v->count*verts>JOB_VERTICES*88u/sizeof(ParticleOutput)-v->output) {job.status=1;break;}
    for(unsigned i=0;i<v->count;i++) {
     dma(particleRows,job.input+(uint64_t)(v->input+i)*160,160,0);
     worker_particle(&particleContext,particleRows,particleOutput);
     dma(particleOutput,job.output+(uint64_t)(v->output+i*verts)*sizeof(ParticleOutput),verts*sizeof(ParticleOutput),1);
    }
   }
  }
}
int main(void) {
 for(;;) {
  uint32_t ea=spu_read_signal1();if(!ea)break;
  dma(&job,ea,sizeof(job),0);
  if(job.opcode==6) {
   chainRoot=job;uint32_t bad=1;
   if(job.count<=2 && !(job.input&15)) {
    if(job.count)dma(chain,job.input,job.count*sizeof(WorkerJob),0);
    bad=0;
    for(unsigned k=0;k<chainRoot.count;k++) {
     job=chain[k];
     if(job.opcode!=3 && job.opcode!=5 && job.opcode!=9){bad=1;break;}
     execute_job();if(job.status){bad=1;break;}
    }
   }
   job=chainRoot;job.status=bad;
  } else execute_job();
  job.done=job.ticket;dma(&job,ea,sizeof(job),1);
 }
 spu_thread_exit(0);return 0;
}
