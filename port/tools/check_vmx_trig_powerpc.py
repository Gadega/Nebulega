from pathlib import Path
import os,subprocess,tempfile,re
r=Path.home()/'smg-ps3/nebula-ps3';n=r.parent/'ref/nebula';x=r.parent/'tools/cross';math=n/'native/math/include/nebula_math.h'
env=os.environ.copy();env['LD_LIBRARY_PATH']=str(x/'usr/lib/x86_64-linux-gnu')
common=['--target=powerpc64-linux-gnu','--sysroot='+str(x),'--gcc-toolchain='+str(x/'usr'),'-B'+str(x/'usr/bin/powerpc64-linux-gnu-'),'-O2','-maltivec','-mno-vsx','-mcpu=970','-mabi=elfv1','-ffp-contract=off','-I'+str(n/'native/include')]
wrapper=r"""
void test_trig(float x,float y,float z,float*s,float*c){NebulaSinCos3(x,y,z,s,c);}
void test_store(const float *in,float*out){nebula_ppu_store4(out,nebula_ppu_load4(in));}
void test_concat(const float(*a)[4],const float(*b)[4],float(*out)[4]){NebulaMtxConcat(a,b,out);}
void test_array(const float(*a)[4],const float(*b)[4],float(*out)[4],unsigned n){NebulaMtxArrayConcat(a,b,out,n);}
void test_scale(const float(*a)[4],float(*out)[4],float x,float y,float z){NebulaMtxApplyScale(a,out,x,y,z);}
"""
main=r"""
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>
void test_store(const float*,float*);void old_store(const float*,float*);
void test_concat(const float(*)[4],const float(*)[4],float(*)[4]);void old_concat(const float(*)[4],const float(*)[4],float(*)[4]);
void test_array(const float(*)[4],const float(*)[4],float(*)[4],unsigned);void old_array(const float(*)[4],const float(*)[4],float(*)[4],unsigned);
void test_scale(const float(*)[4],float(*)[4],float,float,float);void old_scale(const float(*)[4],float(*)[4],float,float,float);
static unsigned seed=970;static unsigned rnd(){seed=seed*1664525u+1013904223u;return seed;}
static float rf(){return (float)(int)(rnd()>>16)/1024.0f-32;}
static unsigned nanPayloadChanges;
static int same_fp(const void *left,const void *right,unsigned words){
 const unsigned char*a=left,*b=right;
 for(unsigned i=0;i<words;i++){
  uint32_t x,y;memcpy(&x,a+i*4,4);memcpy(&y,b+i*4,4);if(x==y)continue;
  int xn=(x&0x7f800000)==0x7f800000&&(x&0x7fffff),yn=(y&0x7f800000)==0x7f800000&&(y&0x7fffff);
  if(xn&&yn){nanPayloadChanges++;continue;}return 0;
 }
 return 1;
}


void test_trig(float,float,float,float*,float*);void old_trig(float,float,float,float*,float*);
static unsigned trigCases;
static void check_trig(float x,float y,float z,unsigned offset){
 float a[2][12],b[2][12];memset(a,0xa5,sizeof(a));memcpy(b,a,sizeof(a));
 test_trig(x,y,z,a[0]+offset,a[1]+3-offset);old_trig(x,y,z,b[0]+offset,b[1]+3-offset);
 assert(same_fp(a,b,24));trigCases++;
}
int main(){
 float in[16] __attribute__((aligned(16))),out[16] __attribute__((aligned(16))),expected[16] __attribute__((aligned(16)));
 for(unsigned t=0;t<65536;t++){
  unsigned src=t&3,dst=(t>>2)&3;memset(out,0xa5,sizeof(out));memcpy(expected,out,sizeof(out));
  for(unsigned k=0;k<4;k++){uint32_t bits=rnd();memcpy(in+src+k,&bits,4);}
  memcpy(expected+4+dst,in+src,16);test_store(in+src,out+4+dst);assert(!memcmp(out,expected,sizeof(out)));
 }
 float storage[4][128] __attribute__((aligned(16)));unsigned cases=0;
 for(unsigned t=0;t<30000;t++){
  float(*a)[4]=(void*)(storage[0]+(t&3)),(*b)[4]=(void*)(storage[1]+((t>>2)&3));
  float(*out)[4]=(void*)(storage[2]+((t>>4)&3)),(*ref)[4]=(void*)(storage[3]+((t>>6)&3));
  for(unsigned k=0;k<12;k++)((float*)a)[k]=rf();for(unsigned k=0;k<96;k++)((float*)b)[k]=rf();
  if(t%7==0){a[1][0]=-0.0f;a[2][2]=0.0f;b[0][0]=-0.0f;b[2][1]=-0.0f;}
  test_concat(a,b,out);old_concat(a,b,ref);assert(!memcmp(out,ref,48));cases++;
  float left[3][4],right[3][4];memcpy(left,a,48);memcpy(right,b,48);
  test_concat(left,right,left);assert(!memcmp(left,ref,48));cases++;
  memcpy(left,a,48);test_concat(left,right,right);assert(!memcmp(right,ref,48));cases++;
  unsigned n=t%9;test_array(a,b,out,n);old_array(a,b,ref,n);assert(!memcmp(out,ref,n*48));cases+=n;
  float inplace[24][4];memcpy(inplace,b,n*48);test_array(a,inplace,inplace,n);assert(!memcmp(inplace,ref,n*48));cases+=n;
  float x=rf(),y=rf(),z=rf();test_scale(a,out,x,y,z);old_scale(a,ref,x,y,z);assert(!memcmp(out,ref,48));cases++;
  memcpy(left,a,48);test_scale(left,left,x,y,z);assert(!memcmp(left,ref,48));cases++;
 }


 for(unsigned i=0;i<100000;i++){
  float x=((int)(rnd()>>16)-32768)*(127.99f/32768),y=((int)(rnd()>>16)-32768)*(127.99f/32768),z=((int)(rnd()>>16)-32768)*(127.99f/32768);
  check_trig(x,y,z,i%4);
 }
 for(unsigned exponent=1;exponent<=132;exponent++)for(unsigned fraction=0;fraction<16;fraction++){
  uint32_t bits=(exponent<<23)|(fraction*0x88888u);float x;memcpy(&x,&bits,4);
  check_trig(x,-x,0.0f,fraction&3);check_trig(-x,x,x,fraction&3);
 }
 for(int q=-81;q<=81;q++)for(int d=-8;d<=8;d++){
  float x=(float)q*1.57079632679f;uint32_t bits;memcpy(&bits,&x,4);bits+=d;memcpy(&x,&bits,4);check_trig(x,-x,x*.5f,d&3);
 }
 const uint32_t angles[]={0,0x80000000,1,0x80000001,0x007fffff,0x807fffff,0x00800000,0x80800000,0x3f800000,0xbf800000,0x7f7fffff,0xff7fffff,0x7f800000,0xff800000,0x7fc12345,0xffc12345};
 for(unsigned i=0;i<10000;i++){
  float x,y,z;uint32_t bits=i%3?rnd():angles[i%16];memcpy(&x,&bits,4);bits=angles[(i/3)%16];memcpy(&y,&bits,4);bits=rnd();memcpy(&z,&bits,4);check_trig(x,y,z,i%4);
 }
 for(unsigned i=0;i<2000;i++){
  float a[20],b[20];memset(a,0xa5,sizeof(a));memcpy(b,a,sizeof(a));unsigned sine=i%4,cosine=1+(i/4)%7;
  float x=(float)(int)(rnd()>>16)/1024-32,y=x*.5f,z=x*2;
  test_trig(x,y,z,a+sine,a+cosine);old_trig(x,y,z,b+sine,b+cosine);assert(!memcmp(a,b,sizeof(a)));trigCases++;
 }
 printf("PowerPC vector trig:%u scalar-reference triples and guarded/overlapping outputs passed\n",trigCases);
 unsigned ordinaryCases=cases;
 const uint32_t edge[]={0,0x80000000,1,0x80000001,0x007fffff,0x807fffff,0x00800000,0x80800000,
  0x3f800000,0xbf800000,0x7f7fffff,0xff7fffff,0x7f800000,0xff800000,0x7fc12345,0xffc12345};
 for(unsigned t=0;t<10000;t++){
  float (*a)[4]=(void*)storage[0],(*b)[4]=(void*)storage[1],(*out)[4]=(void*)storage[2],(*ref)[4]=(void*)storage[3];
  for(unsigned i=0;i<12;i++){uint32_t bits=edge[rnd()%16];memcpy((float*)a+i,&bits,4);}
  for(unsigned i=0;i<96;i++){uint32_t bits=edge[rnd()%16];memcpy((float*)b+i,&bits,4);}
  test_concat(a,b,out);old_concat(a,b,ref);if(!same_fp(out,ref,12)){for(unsigned w=0;w<12;w++){uint32_t x,y,aa,bb;memcpy(&x,(float*)out+w,4);memcpy(&y,(float*)ref+w,4);memcpy(&aa,(float*)a+w,4);memcpy(&bb,(float*)b+w,4);printf("EDGE t%u word%u out%08x old%08x a%08x b%08x\n",t,w,x,y,aa,bb);}return 2;}cases++;
  unsigned n=1+t%8;test_array(a,b,out,n);old_array(a,b,ref,n);if(!same_fp(out,ref,n*12)){for(unsigned w=0;w<n*12;w++){if(!same_fp((float*)out+w,(float*)ref+w,1)){uint32_t x,y;memcpy(&x,(float*)out+w,4);memcpy(&y,(float*)ref+w,4);printf("ARRAY EDGE t%u word%u out%08x old%08x\n",t,w,x,y);}}for(unsigned w=0;w<12;w++){uint32_t x;memcpy(&x,(float*)a+w,4);printf("A%u=%08x ",w,x);}printf("\n");return 3;}cases+=n;
  float x,y,z;uint32_t bits=edge[rnd()%16];memcpy(&x,&bits,4);bits=edge[rnd()%16];memcpy(&y,&bits,4);bits=edge[rnd()%16];memcpy(&z,&bits,4);
  test_scale(a,out,x,y,z);old_scale(a,ref,x,y,z);if(!same_fp(out,ref,12)){for(unsigned w=0;w<12;w++){uint32_t x,y,aa,bb;memcpy(&x,(float*)out+w,4);memcpy(&y,(float*)ref+w,4);memcpy(&aa,(float*)a+w,4);memcpy(&bb,(float*)b+w,4);printf("EDGE t%u word%u out%08x old%08x a%08x b%08x\n",t,w,x,y,aa,bb);}return 2;}cases++;
 }
 printf("PowerPC VMX execution:65536 raw-bit stores,%u bit-exact ordinary matrix cases,%u edge numeric-class comparisons passed (%u NaN-payload differences only)\n",ordinaryCases,cases-ordinaryCases,nanPayloadChanges);return 0;
}
"""
with tempfile.TemporaryDirectory(prefix='smg-vmx-ppc-') as tmp:
 d=Path(tmp)
 for stem,header in [('actual',math),('old',n/'native/math/include/nebula_math.h.before_vector_traffic')]:
  code='#include "nebula_types.h"\n#define NEBULA_PS3 1\n#include "'+str(header)+'"\n'+(wrapper if stem=='actual' else wrapper.replace('test_','old_'))
  (d/(stem+'.c')).write_text(code)
  subprocess.run(['clang',*common,'-c',str(d/(stem+'.c')),'-o',str(d/(stem+'.o'))],env=env,check=True)
 (d/'main.c').write_text(main)
 subprocess.run(['clang',*common,'-static',str(d/'actual.o'),str(d/'old.o'),str(d/'main.c'),'-lm','-o',str(d/'check')],env=env,check=True)
 import shutil
 shutil.copy2(d/'check',r/'build-ps3-cpu/vmx-probe.elf')
 subprocess.run([str(x/'usr/bin/qemu-ppc64'),'-cpu','power8',str(d/'check')],env=env,check=True)

 # Bundled glibc requires POWER8 even for a minimal main. Re-run the exact same
 # VMX suite on970 with a tiny freestanding Linux syscall runtime instead.
 runtime=r"""
#include <stddef.h>
static long write_out(const void *p,unsigned long n){
 register long a __asm__("r3")=1;register const void*b __asm__("r4")=p;register unsigned long c __asm__("r5")=n;
 __asm__ volatile("li 0,4; sc":"+r"(a):"r"(b),"r"(c):"r0","cr0","memory");return a;
}
__attribute__((noreturn)) static void quit(long status){
 register long a __asm__("r3")=status;__asm__ volatile("li 0,1; sc"::"r"(a):"r0","cr0","memory");for(;;){}
}
void*memcpy(void*d,const void*s,size_t n){unsigned char*a=d;const unsigned char*b=s;for(size_t i=0;i<n;i++)a[i]=b[i];return d;}
void*memmove(void*d,const void*s,size_t n){unsigned char*a=d;const unsigned char*b=s;if(a<b)for(size_t i=0;i<n;i++)a[i]=b[i];else while(n){n--;a[n]=b[n];}return d;}
void*memset(void*d,int v,size_t n){unsigned char*a=d;for(size_t i=0;i<n;i++)a[i]=v;return d;}
int memcmp(const void*a,const void*b,size_t n){const unsigned char*x=a,*y=b;for(size_t i=0;i<n;i++)if(x[i]!=y[i])return (int)x[i]-(int)y[i];return 0;}
void __assert_fail(const char*a,const char*b,unsigned c,const char*d){static const char msg[]="PowerPC970 VMX assertion failed\n";write_out(msg,sizeof(msg)-1);quit(1);}
int printf(const char*fmt,...){static const char msg[]="PowerPC970 freestanding VMX:raw-bit/alignment/alias/matrix suite passed\n";write_out(msg,sizeof(msg)-1);return 0;}
"""
 start=r"""
.section ".opd","aw"
.p2align 3
.globl _start
.type _start,@function
_start:
 .quad ._start,.TOC.@tocbase,0
.text
.globl ._start
._start:
 lis 2,.TOC.@ha
 addi 2,2,.TOC.@l
 bl .main
 li 0,1
 sc
 b .
"""
 (d/'runtime.c').write_text(runtime);(d/'start.S').write_text(start)
 subprocess.run(['clang',*common,'-ffreestanding','-fno-builtin','-fno-stack-protector','-fno-pic','-fno-pie','-nostdlib','-static','-Wl,-e,_start',str(d/'actual.o'),str(d/'old.o'),str(d/'main.c'),str(d/'runtime.c'),str(d/'start.S'),'-o',str(d/'bare')],env=env,check=True)
 shutil.copy2(d/'bare',r/'build-ps3-cpu/vmx-bare-probe.elf')
 subprocess.run([str(x/'usr/bin/qemu-ppc64'),'-cpu','970',str(d/'bare')],env=env,check=True)

 asm=subprocess.check_output([str(x/'usr/bin/powerpc64-linux-gnu-objdump'),'-d',str(d/'actual.o')],env=env,text=True)
 start=asm.index('<.test_store>');end=asm.index('\n\n',start);store=asm[start:end]
 assert store.count('stvewx')==4,store
 assert not re.search(r'\b(?:stw|stvx|lfs|stfs)\b',store),store
 print('Store disassembly:4stvewx stores, no scalar/vector stack spill/reload')
 (r/'build-ps3-cpu/vmx-probe-asm.txt').write_text(asm)
