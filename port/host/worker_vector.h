#ifndef SMG_WORKER_VECTOR_H
#define SMG_WORKER_VECTOR_H
#if defined(__SPU__) || defined(SMG_TEST_WORKER_VECTOR)
typedef float WorkerV4 __attribute__((vector_size(16)));
typedef unsigned WorkerU4 __attribute__((vector_size(16)));
#if defined(__clang__)
#define WORKER_SHUF(a,b,i,j,k,l) __builtin_shufflevector(a,b,i,j,k,l)
#else
#define WORKER_SHUF(a,b,i,j,k,l) __builtin_shuffle(a,b,(WorkerU4){i,j,k,l})
#endif
typedef struct __attribute__((aligned(16))) WorkerPoseVector {WorkerV4 position[4],normal[3];} WorkerPoseVector;
static inline WorkerV4 worker_load4(const float *p){WorkerV4 v;__builtin_memcpy(&v,p,16);return v;}
static inline void worker_transpose34(const float *rows,WorkerV4 *columns) {
 const WorkerV4 a=worker_load4(rows),b=worker_load4(rows+4),c=worker_load4(rows+8),zero={0,0,0,0};
 const WorkerV4 ab01=WORKER_SHUF(a,b,0,4,1,5),cz01=WORKER_SHUF(c,zero,0,4,1,5);
 const WorkerV4 ab23=WORKER_SHUF(a,b,2,6,3,7),cz23=WORKER_SHUF(c,zero,2,6,3,7);
 columns[0]=WORKER_SHUF(ab01,cz01,0,1,4,5);columns[1]=WORKER_SHUF(ab01,cz01,2,3,6,7);
 columns[2]=WORKER_SHUF(ab23,cz23,0,1,4,5);columns[3]=WORKER_SHUF(ab23,cz23,2,3,6,7);
}
static inline void worker_prepare_vectors(const float *rows,WorkerPoseVector *out,unsigned matrices) {
 for(unsigned i=0;i<matrices;i++) {
  worker_transpose34(rows+i*24,out[i].position);
  WorkerV4 normal[4];worker_transpose34(rows+i*24+12,normal);
  out[i].normal[0]=normal[0];out[i].normal[1]=normal[1];out[i].normal[2]=normal[2];
 }
}
static inline void worker_place_vector(const float *in,float *out,const WorkerPoseVector *rows,unsigned matrices) {
 unsigned dm;__builtin_memcpy(&dm,in+3,4);if(dm>=matrices)dm=0;
 const WorkerPoseVector *m=rows+dm;const WorkerV4 p=worker_load4(in),n=worker_load4(in+4);
 const WorkerV4 px=WORKER_SHUF(p,p,0,0,0,0),py=WORKER_SHUF(p,p,1,1,1,1),pz=WORKER_SHUF(p,p,2,2,2,2);
 const WorkerV4 nx=WORKER_SHUF(n,n,0,0,0,0),ny=WORKER_SHUF(n,n,1,1,1,1),nz=WORKER_SHUF(n,n,2,2,2,2);
 const WorkerV4 position=((m->position[0]*px+m->position[1]*py)+m->position[2]*pz)+m->position[3];
 const WorkerV4 normal=(m->normal[0]*nx+m->normal[1]*ny)+m->normal[2]*nz;
 __builtin_memcpy(out,&position,12);out[3]=0;__builtin_memcpy(out+4,&normal,12);out[7]=0;
 __builtin_memcpy(out+8,in+8,56);
}
#undef WORKER_SHUF
#endif
#endif
