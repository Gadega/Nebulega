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
/* Opcode 10: RGBA8 rows to DXT blocks (dxt_encode.h, the PPU's own code: the same bytes), block rows reserved[0] to
   reserved[1] of a level count x matrices texels wide x high (count a multiple of 16, matrices of 4), rows = 1 DXT5 / 0
   DXT1. Input at any address (each row fetched from the 16 bytes below it), output 16-byte aligned. 64 texels at a time. */
#include "../dxt_encode.h"
static uint8_t dxtRows[4][64*4+32] __attribute__((aligned(128)));
static uint8_t dxtOut[16*16] __attribute__((aligned(128)));
/* Four blocks at once, one in each 32-bit lane: dxt_encode_block's own integer steps (dxt_encode.h), the same bytes
   (opt dxtcheck compares them with the PPU's). rows[y] holds row y of the four blocks (16 texels, RGBA bytes), 16-byte
   aligned; out gets the four blocks (32 bytes DXT1, 64 DXT5). */
typedef vector signed int vsi;
typedef vector unsigned int vui;
static inline vsi vmul(vsi a,vsi b){return spu_mulo((vector signed short)a,(vector signed short)b);} /* |a|,|b| < 32768 */
static inline vsi vmin(vsi a,vsi b){return spu_sel(a,b,spu_cmpgt(a,b));}
static inline vsi vmax(vsi a,vsi b){return spu_sel(b,a,spu_cmpgt(a,b));}
static inline vsi vq565(vsi v,int m){return spu_rlmaska(spu_add(vmul(spu_add(vmul(v,spu_splats(m)),127),spu_splats(257)),257),-16);}
static void dxt4(const vui *rows[4],int alpha,vui *out) {
 /* the 4x4 word transpose of each row: t[y*4+x] lane k = block k's texel (x,y) */
 static const vector unsigned char lo={0,1,2,3,16,17,18,19,4,5,6,7,20,21,22,23},hi={8,9,10,11,24,25,26,27,12,13,14,15,28,29,30,31};
 vsi ch[3][16];vui a8[16];
 for(int y=0;y<4;y++) {
  const vui q0=rows[y][0],q1=rows[y][1],q2=rows[y][2],q3=rows[y][3];
  const vui u0=spu_shuffle(q0,q1,lo),u1=spu_shuffle(q0,q1,hi),u2=spu_shuffle(q2,q3,lo),u3=spu_shuffle(q2,q3,hi);
  static const vector unsigned char l2={0,1,2,3,4,5,6,7,16,17,18,19,20,21,22,23},h2={8,9,10,11,12,13,14,15,24,25,26,27,28,29,30,31};
  const vui t[4]={spu_shuffle(u0,u2,l2),spu_shuffle(u0,u2,h2),spu_shuffle(u1,u3,l2),spu_shuffle(u1,u3,h2)};
  for(int x=0;x<4;x++) {
   const int i=y*4+x;
   ch[0][i]=(vsi)spu_rlmask(t[x],-24);ch[1][i]=(vsi)spu_and(spu_rlmask(t[x],-16),255u);
   ch[2][i]=(vsi)spu_and(spu_rlmask(t[x],-8),255u);a8[i]=spu_and(t[x],255u);
  }
 }
 vsi mn[3],mx[3],sum[3];
 for(int c=0;c<3;c++){mn[c]=mx[c]=sum[c]=ch[c][0];for(int i=1;i<16;i++){mn[c]=vmin(mn[c],ch[c][i]);mx[c]=vmax(mx[c],ch[c][i]);sum[c]=spu_add(sum[c],ch[c][i]);}}
 /* the lead channel: the widest range, the earlier channel on a tie */
 const vsi r0=spu_sub(mx[0],mn[0]),r1=spu_sub(mx[1],mn[1]),r2=spu_sub(mx[2],mn[2]);
 const vui pick1=spu_cmpgt(r1,r0);const vsi rl=spu_sel(r0,r1,pick1);const vui pick2=spu_cmpgt(r2,rl);
 vsi cov[3];
 for(int c=0;c<3;c++)cov[c]=spu_splats(0);
 for(int i=0;i<16;i++) {
  const vsi lead=spu_sel(spu_sel(ch[0][i],ch[1][i],pick1),ch[2][i],pick2),slead=spu_sel(spu_sel(sum[0],sum[1],pick1),sum[2],pick2);
  const vsi d=spu_sub(spu_sl(lead,4),slead);
  for(int c=0;c<3;c++) {
   const vsi t=vmul(d,spu_sub(spu_sl(ch[c][i],4),sum[c]));
   cov[c]=spu_add(cov[c],spu_rlmaska(spu_add(t,spu_and(spu_rlmaska(t,-31),15)),-4)); /* t / 16, toward zero */
  }
 }
 vsi hi3[3],lo3[3];
 for(int c=0;c<3;c++) {
  const vsi inset=spu_rlmaska(spu_sub(mx[c],mn[c]),-4),av=spu_sub(mx[c],inset),bv=spu_add(mn[c],inset);
  const vui neg=spu_cmpgt(spu_splats(0),cov[c]);
  hi3[c]=spu_sel(av,bv,neg);lo3[c]=spu_sel(bv,av,neg);
 }
 vsi c0=spu_or(spu_or(spu_sl(vq565(hi3[0],31),11),spu_sl(vq565(hi3[1],63),5)),vq565(hi3[2],31));
 vsi c1=spu_or(spu_or(spu_sl(vq565(lo3[0],31),11),spu_sl(vq565(lo3[1],63),5)),vq565(lo3[2],31));
 {const vui sw=spu_cmpgt(c1,c0);const vsi t=c0;c0=spu_sel(c0,c1,sw);c1=spu_sel(c1,t,sw);}
 /* the endpoints back to 8 bits */
 vsi e0[3],e1[3];
 {const vsi r=spu_rlmask(c0,-11),g=spu_and(spu_rlmask(c0,-5),63),b=spu_and(c0,31);
  e0[0]=spu_or(spu_sl(r,3),spu_rlmask(r,-2));e0[1]=spu_or(spu_sl(g,2),spu_rlmask(g,-4));e0[2]=spu_or(spu_sl(b,3),spu_rlmask(b,-2));}
 {const vsi r=spu_rlmask(c1,-11),g=spu_and(spu_rlmask(c1,-5),63),b=spu_and(c1,31);
  e1[0]=spu_or(spu_sl(r,3),spu_rlmask(r,-2));e1[1]=spu_or(spu_sl(g,2),spu_rlmask(g,-4));e1[2]=spu_or(spu_sl(b,3),spu_rlmask(b,-2));}
 const vsi ax=spu_sub(e0[0],e1[0]),ay=spu_sub(e0[1],e1[1]),az=spu_sub(e0[2],e1[2]);
 const vsi len=spu_add(spu_add(vmul(ax,ax),vmul(ay,ay)),vmul(az,az));
 const vsi len2=spu_sl(len,1),len4=spu_sl(len,2),len6=spu_add(len4,len2),odd=spu_and(len,1);
 vsi idx=spu_splats(0);
 for(int i=0;i<16;i++) {
  const vsi d=spu_add(spu_add(vmul(spu_sub(ch[0][i],e1[0]),ax),vmul(spu_sub(ch[1][i],e1[1]),ay)),vmul(spu_sub(ch[2][i],e1[2]),az));
  const vsi s6=spu_sub(spu_add(spu_add(spu_sl(d,2),spu_sl(d,1)),len),odd);
  /* step = (s6 >= 2len) + (s6 >= 4len) + (s6 >= 6len); index {1,3,2,0}[step] */
  const vui m1=spu_nor(spu_cmpgt(len2,s6),spu_cmpgt(len2,s6)),m2=spu_nor(spu_cmpgt(len4,s6),spu_cmpgt(len4,s6)),m3=spu_nor(spu_cmpgt(len6,s6),spu_cmpgt(len6,s6));
  vsi v=spu_sel(spu_sel(spu_sel(spu_splats(1),spu_splats(3),m1),spu_splats(2),m2),spu_splats(0),m3);
  idx=spu_or(idx,spu_sl(v,2*i));
 }
 idx=spu_andc(idx,(vsi)spu_cmpeq(c0,c1)); /* one colour: every index 0 */
 /* the colour half as two big-endian words a block: c0 and c1 little-endian, then the indices little-endian */
 const vsi w0=spu_or(spu_or(spu_sl(spu_and(c0,255),24),spu_sl(spu_rlmask(c0,-8),16)),spu_or(spu_sl(spu_and(c1,255),8),spu_rlmask(c1,-8)));
 static const vector unsigned char bswap={3,2,1,0,7,6,5,4,11,10,9,8,15,14,13,12};
 const vsi w1=spu_shuffle(idx,idx,bswap);
 if(!alpha) {
  static const vector unsigned char p01={0,1,2,3,16,17,18,19,4,5,6,7,20,21,22,23},p23={8,9,10,11,24,25,26,27,12,13,14,15,28,29,30,31};
  out[0]=(vui)spu_shuffle(w0,w1,p01);out[1]=(vui)spu_shuffle(w0,w1,p23);return;
 }
 /* DXT5's alpha half: 255, 0, then a 3-bit index a texel (1 where alpha is not 255) little-endian over 6 bytes */
 vsi lowb=spu_splats(0),highb=spu_splats(0);
 for(int i=0;i<16;i++) {
  const vsi f=(vsi)spu_and(spu_nor(spu_cmpeq(a8[i],255u),spu_cmpeq(a8[i],255u)),1u);
  if(i<=10)lowb=spu_or(lowb,spu_sl(f,3*i));else highb=spu_or(highb,spu_sl(f,3*i-32));
 }
 const vsi A=spu_or(spu_splats((int)0xff000000),spu_or(spu_sl(spu_and(lowb,255),8),spu_and(spu_rlmask(lowb,-8),255)));
 const vsi B=spu_or(spu_or(spu_sl(spu_and(spu_rlmask(lowb,-16),255),24),spu_sl(spu_rlmask(lowb,-24),16)),
                    spu_or(spu_sl(spu_and(highb,255),8),spu_and(spu_rlmask(highb,-8),255)));
 for(int k=0;k<4;k++) {
  const vector unsigned char pk={(unsigned char)(k*4),(unsigned char)(k*4+1),(unsigned char)(k*4+2),(unsigned char)(k*4+3),
   (unsigned char)(16+k*4),(unsigned char)(16+k*4+1),(unsigned char)(16+k*4+2),(unsigned char)(16+k*4+3),0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80};
  const vui ab=(vui)spu_shuffle(A,B,pk),cw=(vui)spu_shuffle(w0,w1,pk);
  out[k]=spu_or(ab,spu_rlqwbyte(cw,8));
 }
}
static void dxt_rows(void) {
 uint32_t computeTicks=0,dmaTicks=0;
 spu_write_decrementer(0x7fffffff);
 const uint32_t w=job.count,alpha=job.rows?1u:0u,bytes=alpha?16u:8u,bw=w/4;
 for(uint32_t by=job.reserved[0];by<job.reserved[1];by++)
  for(uint32_t x0=0;x0<w;x0+=64) {
   const uint32_t n=w-x0<64?w-x0:64;
   uint32_t skew[4];
   for(uint32_t y=0;y<4;y++) {
    const uint64_t ea=job.input+((uint64_t)(by*4+y)*w+x0)*4,a=ea&~15ull;
    skew[y]=(uint32_t)(ea-a);
    mfc_get(dxtRows[y],a,(skew[y]+n*4+15)&~15u,1,0,0);
   }
   {const uint32_t d0=spu_read_decrementer();mfc_write_tag_mask(2);mfc_read_tag_status_all();dmaTicks+=d0-spu_read_decrementer();}
   const uint32_t c0=spu_read_decrementer();
   uint32_t bx=0;
   if(job.reserved[4] && !(skew[0]|skew[1]|skew[2]|skew[3]))
    for(;bx+4<=n/4;bx+=4) {
     const vui *rw[4]={(const vui*)(dxtRows[0]+bx*16),(const vui*)(dxtRows[1]+bx*16),(const vui*)(dxtRows[2]+bx*16),(const vui*)(dxtRows[3]+bx*16)};
     dxt4(rw,(int)alpha,(vui*)(dxtOut+bx*bytes));
    }
   for(;bx<n/4;bx++) {
    uint8_t block[16][4] __attribute__((aligned(16)));
    if(!((skew[0]|skew[1]|skew[2]|skew[3])&3)) /* word-aligned rows (the usual case): whole texels at a time */
     for(uint32_t y=0;y<4;y++)for(uint32_t x=0;x<4;x++)((uint32_t*)block)[y*4+x]=*(const uint32_t*)(dxtRows[y]+skew[y]+(bx*4+x)*4);
    else for(uint32_t y=0;y<4;y++)for(uint32_t x=0;x<4;x++)__builtin_memcpy(block[y*4+x],dxtRows[y]+skew[y]+(bx*4+x)*4,4);
    dxt_encode_block((const uint8_t(*)[4])block,(int)alpha,dxtOut+bx*bytes);
   }
   computeTicks+=c0-spu_read_decrementer();
   mfc_put(dxtOut,job.output+((uint64_t)by*bw+x0/4)*bytes,n/4*bytes,1,0,0);
   {const uint32_t d0=spu_read_decrementer();mfc_write_tag_mask(2);mfc_read_tag_status_all();dmaTicks+=d0-spu_read_decrementer();}
  }
 job.reserved[2]=computeTicks;job.reserved[3]=dmaTicks;
 job.status=0;
}
static void execute_job(void) {
 job.status=1;
 if(job.opcode==10 && job.count>=16 && !(job.count&15) && job.matrices>=4 && !(job.matrices&3) && !(job.output&15) &&
    job.reserved[0]<job.reserved[1] && job.reserved[1]<=job.matrices/4) {dxt_rows();return;}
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
