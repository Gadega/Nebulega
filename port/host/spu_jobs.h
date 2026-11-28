#ifndef SMG_SPU_JOBS_H
#define SMG_SPU_JOBS_H
#include <stdint.h>
#include "particle_job.h"
#include "worker_vector.h"
#include "animation_job.h"
typedef struct WorkerSlice { uint32_t offset,count,matrix_base,matrices; } WorkerSlice;
typedef struct PaletteInput {
 float view[12], joint[4][12], bind[4][12], weight[4];
 uint32_t mixes,weighted,apply_view,scale_free;
 float normal_scale[4];
} PaletteInput;
static inline void worker_mul34(const float *a,const float *b,float *d) {
 for(int r=0;r<3;r++)for(int c=0;c<4;c++)
  d[r*4+c]=a[r*4]*b[c]+a[r*4+1]*b[4+c]+a[r*4+2]*b[8+c]+(c==3?a[r*4+3]:0.0f);
}
static inline void worker_palette(const PaletteInput *a,float *out) {
 float src[12]={0};
 if(!a->weighted)__builtin_memcpy(src,a->joint[0],48);
 else for(uint32_t j=0;j<a->mixes;j++) {
  float m[12];worker_mul34(a->joint[j],a->bind[j],m);
  for(int k=0;k<12;k++)src[k]+=m[k]*a->weight[j];
 }
 if(a->apply_view)worker_mul34(a->view,src,out);else __builtin_memcpy(out,src,48);
 float *d=out+12;__builtin_memset(d,0,48);
 if(a->scale_free)for(int r=0;r<3;r++)__builtin_memcpy(d+r*4,out+r*4,12);
 else {
  const float *s=out;
  float c00=s[5]*s[10]-s[9]*s[6], c01=s[6]*s[8]-s[10]*s[4], c02=s[4]*s[9]-s[8]*s[5];
  float c10=s[9]*s[2]-s[1]*s[10], c11=s[10]*s[0]-s[2]*s[8], c12=s[8]*s[1]-s[0]*s[9];
  float c20=s[1]*s[6]-s[5]*s[2], c21=s[2]*s[4]-s[6]*s[0], c22=s[0]*s[5]-s[4]*s[1];
  float det=s[0]*c00+s[4]*c10+s[8]*c20;
  if(det!=0) {float k=1.0f/det;d[0]=c00*k;d[1]=c01*k;d[2]=c02*k;
   d[4]=c10*k;d[5]=c11*k;d[6]=c12*k;d[8]=c20*k;d[9]=c21*k;d[10]=c22*k;}
 }
 if(a->normal_scale[0]!=0||a->normal_scale[1]!=0||a->normal_scale[2]!=0)
  for(int r=0;r<3;r++)for(int c=0;c<3;c++)d[r*4+c]*=a->normal_scale[c];
}
enum { JOB_VERTICES=2048, JOB_MATRICES=256, JOB_FLOATS=22 };
typedef struct __attribute__((aligned(128))) WorkerJob {
 uint64_t input, output, rows;
 uint32_t count, matrices, ticket, done, status, opcode;
 uint32_t reserved[20];
} WorkerJob;
static inline void worker_place(const float *in, float *out, const float *rows, uint32_t matrices) {
 uint32_t dm; __builtin_memcpy(&dm,in+3,4); if(dm>=matrices)dm=0;
 const float *m=rows+dm*24;
 for(int r=0;r<3;r++) {
  out[r]=m[r*4]*in[0]+m[r*4+1]*in[1]+m[r*4+2]*in[2]+m[r*4+3];
  out[r+4]=m[(r+3)*4]*in[4]+m[(r+3)*4+1]*in[5]+m[(r+3)*4+2]*in[6];
 }
 out[3]=out[7]=0; __builtin_memcpy(out+8,in+8,56);
}
#ifndef __SPU__
uint32_t spu_prepare_dispatch(const ParticleRequest*,uint32_t);
uint32_t spu_prepare_finish(void);
int spu_prepare_pending(void);
uint32_t spu_particle_batch(const ParticleRequest*,uint32_t);
/* Expands particles on the SPUs; the vertices (RVertex, 228 bytes) at the returned pointer, valid until the next call; NULL: do it on the PPU. */
const void *spu_particle_expand(const ParticleContext*,const float (*)[4],uint32_t,uint32_t,void*,uint32_t);
int spu_batch_add(const float*,uint32_t,const float (*)[4],uint32_t,float*);
void spu_batch_flush(void);
int spu_palette_add(const PaletteInput*,float*);
void spu_palette_flush(void);
uint32_t spu_jobs_submit(const float*,uint32_t,const float (*)[4],uint32_t);
int spu_jobs_wait(void);
const float *spu_jobs_result(void);
void spu_jobs_stats(void);
void spu_jobs_shutdown(void);
void spu_jobs_disable(int);
#endif
#endif
