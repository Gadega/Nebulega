/* Shared PPU/SPU particle job: all DMA records are multiples of 16 bytes.
 * Output's first 228 bytes have RVertex layout; trailing padding is DMA-only. */
#ifndef SMG_PARTICLE_JOB_H
#define SMG_PARTICLE_JOB_H
#include <stdint.h>
enum { PARTICLE_JOB_MAX_VERTS=48,PARTICLE_JOB_MAX_COUNT=64 };
typedef struct __attribute__((aligned(16))) ParticleContext {
 float matrix[3][4],projection[4][4],viewport[4];
 float pp[PARTICLE_JOB_MAX_VERTS][4],st[PARTICLE_JOB_MAX_VERTS][4];
 uint32_t verts,reserved[3];
} ParticleContext;
typedef struct __attribute__((aligned(16))) ParticleOutput {
 float pixel[4],pos[4],color[4],color1[4],uv[8][4],lit_eye[4],lit_nrm[4],lit_light,padding[3];
} ParticleOutput;
typedef struct WorkerParticleSlice {uint32_t input,output,context,count;} WorkerParticleSlice;
typedef struct ParticleRequest {
 const ParticleContext *context;const float (*source)[4];uint32_t count,per;
 void *dest;uint32_t dest_stride;
} ParticleRequest;
static inline void worker_particle(const ParticleContext *c,const float (*r)[4],ParticleOutput *out) {
 float a[3][4],clip_m[4][4];
 for(int i=0;i<3;i++)for(int j=0;j<4;j++)
  a[i][j]=c->matrix[i][0]*r[0][j]+c->matrix[i][1]*r[1][j]+c->matrix[i][2]*r[2][j]+(j==3?c->matrix[i][3]:0.0f);
 for(int i=0;i<4;i++)for(int j=0;j<4;j++)
  clip_m[i][j]=c->projection[i][0]*a[0][j]+c->projection[i][1]*a[1][j]+c->projection[i][2]*a[2][j]+(j==3?c->projection[i][3]:0.0f);
 uint32_t words[4];__builtin_memcpy(words,r[9],16);
 static float unit[256];if(unit[255]==0)for(int k=0;k<256;k++)unit[k]=(float)k*(1.0f/255.0f);
 float color[4],color1[4];for(int k=0;k<4;k++){color[k]=unit[(words[0]>>(24-k*8))&255];color1[k]=unit[(words[1]>>(24-k*8))&255];}
 for(uint32_t v=0;v<c->verts;v++) {
  uint32_t corner=v%6;
  if(corner==3 || corner==4){__builtin_memcpy(out+v,out+v-(corner==3?3:2),sizeof(*out));continue;}
  ParticleOutput *o=out+v;__builtin_memset(o,0,sizeof(*o));
  const float *pp=c->pp[v],*st=c->st[v];float u=st[0],vv=st[1],q=1;
  if(words[2]==1){u=r[6][0]*st[0]+r[6][1]*st[1]+r[6][2]+r[6][3];vv=r[7][0]*st[0]+r[7][1]*st[1]+r[7][2]+r[7][3];}
  else if(words[2]==2){u=r[6][0]*pp[0]+r[6][1]*pp[1]+r[6][2]*pp[2]+r[6][3];vv=r[7][0]*pp[0]+r[7][1]*pp[1]+r[7][2]*pp[2]+r[7][3];q=r[8][0]*pp[0]+r[8][1]*pp[1]+r[8][2]*pp[2]+r[8][3];}
  for(int i=0;i<4;i++)o->pos[i]=clip_m[i][0]*pp[0]+clip_m[i][1]*pp[1]+clip_m[i][2]*pp[2]+clip_m[i][3];
  float iw=o->pos[3]!=0?1.0f/o->pos[3]:1.0f;
  o->pixel[0]=c->viewport[0]+(o->pos[0]*iw*0.5f+0.5f)*c->viewport[2];
  o->pixel[1]=c->viewport[1]+(0.5f-o->pos[1]*iw*0.5f)*c->viewport[3];
  float z=1.0f-o->pos[2]*iw;o->pixel[2]=z<0?0:z>1?1:z;o->pixel[3]=iw;
  __builtin_memcpy(o->color,color,16);__builtin_memcpy(o->color1,color1,16);
  o->uv[0][0]=u;o->uv[0][1]=vv;o->uv[0][2]=q;o->uv[0][3]=1;
  o->uv[1][0]=st[0];o->uv[1][1]=st[1];o->uv[1][2]=1;
 }
}
#endif
