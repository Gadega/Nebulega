from pathlib import Path
import subprocess,tempfile,re
r=Path.home()/'smg-ps3/nebula-ps3';h=r/'host'
test=r"""
#define SMG_TEST_WORKER_VECTOR 1
#include "spu_jobs.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
static unsigned seed=128;static unsigned rnd(){seed=seed*1664525u+1013904223u;return seed;}
static float rf(){return (float)(int)(rnd()>>16)/1024-32;}
int main(){
 _Static_assert(sizeof(WorkerPoseVector)==112,"vector pose");
 static float rows[256*24];static WorkerPoseVector prepared[256];unsigned vertices=0;
 for(unsigned fixture=0;fixture<512;fixture++){
  unsigned matrices=1+fixture%256;for(unsigned i=0;i<matrices*24;i++)rows[i]=rf();
  worker_prepare_vectors(rows,prepared,matrices);
  for(unsigned v=0;v<256;v++){
   float input[28],out[32],ref[32];unsigned si=v%4,di=(v/4)%4;
   for(unsigned i=0;i<28;i++)input[i]=rf();
   for(unsigned i=8;i<22;i++){uint32_t bits=rnd();memcpy(input+si+i,&bits,4);}
   unsigned dm=v%13?rnd()%300:0xffffffffu;memcpy(input+si+3,&dm,4);
   memset(out,0xa5,sizeof(out));memcpy(ref,out,sizeof(out));
   worker_place_vector(input+si,out+di,prepared,matrices);worker_place(input+si,ref+di,rows,matrices);
   assert(!memcmp(out,ref,sizeof(out)));vertices++;
  }
 }
 printf("SPU vector geometry:%u bit-exact position/normal/metadata comparisons across1..256poses,invalid indices,4-byte alignments and canaries passed\n",vertices);
}
"""
probe=r"""
#include "spu_jobs.h"
void original(const float *in,float*out,const float*rows,unsigned n){worker_place(in,out,rows,n);}
void vector(const float *in,float*out,const WorkerPoseVector*rows,unsigned n){worker_place_vector(in,out,rows,n);}
void prepare(const float *in,WorkerPoseVector*out,unsigned n){worker_prepare_vectors(in,out,n);}
"""
with tempfile.TemporaryDirectory(prefix='smg-spu-vector-') as tmp:
 p=Path(tmp);(p/'test.c').write_text(test)
 subprocess.run(['clang','-O2','-ffp-contract=off','-fsanitize=address,undefined','-fno-omit-frame-pointer','-I'+str(h),str(p/'test.c'),'-o',str(p/'test')],check=True)
 subprocess.run([str(p/'test')],check=True)
 (p/'probe.c').write_text(probe)
 spu=Path('/usr/local/ps3dev/spu/bin')
 subprocess.run([str(spu/'spu-gcc'),'-O3','-std=gnu11','-ffp-contract=off','-I'+str(h),'-c',str(p/'probe.c'),'-o',str(p/'probe.o')],check=True)
 asm=subprocess.check_output([str(spu/'spu-objdump'),'-d',str(p/'probe.o')],text=True)
 def body(name):
  a=asm.index('<'+name+'>:');b=asm.find('\n\n',a);return asm[a:b if b>=0 else len(asm)]
 count=lambda text:len(re.findall(r'\b(?:fm|fa|fma|fms|fnms)\b',text))
 old,new=count(body('original')),count(body('vector'));assert new<old,(old,new)
 assert not re.search(r'\b(?:fma|fms|fnms)\b',body('vector')),body('vector')
 (r/'build-ps3/spu/vector-geometry-probe.asm').write_text(asm)
 print(f'Actual SPU arithmetic instructions per placement:{old}old vs{new}vector; no fused arithmetic; pose preparation amortized per job')
