from pathlib import Path
import subprocess,tempfile
r=Path.home()/'smg-ps3/nebula-ps3';n=r.parent/'ref/nebula';candidate=r/'build-ps3-cpu/nebula_math_trig_candidate.h';old=n/'native/math/include/nebula_math.h.before_vector_traffic'
driver=r"""
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>
void actual(float,float,float,float*,float*);void original(float,float,float,float*,float*);
static unsigned seed=3;static unsigned rnd(){seed=seed*1664525u+1013904223u;return seed;}
static unsigned cases;
static int same(float a,float b){uint32_t x,y;memcpy(&x,&a,4);memcpy(&y,&b,4);return x==y||((x&0x7f800000)==0x7f800000&&(x&0x7fffff)&&(y&0x7f800000)==0x7f800000&&(y&0x7fffff));}
static void check(float x,float y,float z,unsigned offset){
 float a[2][12],b[2][12];memset(a,0xa5,sizeof(a));memcpy(b,a,sizeof(a));
 actual(x,y,z,a[0]+offset,a[1]+3-offset);original(x,y,z,b[0]+offset,b[1]+3-offset);
 for(unsigned row=0;row<2;row++)for(unsigned k=0;k<12;k++)assert(same(a[row][k],b[row][k]));cases++;
}
int main(){
 for(unsigned i=0;i<300000;i++){
  float x=((int)(rnd()>>16)-32768)*(127.99f/32768),y=((int)(rnd()>>16)-32768)*(127.99f/32768),z=((int)(rnd()>>16)-32768)*(127.99f/32768);
  check(x,y,z,i%4);
 }
 for(unsigned exponent=1;exponent<=132;exponent++)for(unsigned fraction=0;fraction<16;fraction++){
  uint32_t bits=(exponent<<23)|(fraction*0x88888u);float x;memcpy(&x,&bits,4);
  check(x,-x,0.0f,fraction&3);check(-x,x,x,fraction&3);
 }
 for(int q=-81;q<=81;q++)for(int d=-8;d<=8;d++){
  float x=(float)q*1.57079632679f;uint32_t bits;memcpy(&bits,&x,4);bits+=d;memcpy(&x,&bits,4);check(x,-x,x*.5f,d&3);
 }
 const uint32_t edge[]={0,0x80000000,1,0x80000001,0x007fffff,0x807fffff,0x00800000,0x80800000,0x3f800000,0xbf800000,0x7f7fffff,0xff7fffff,0x7f800000,0xff800000,0x7fc12345,0xffc12345};
 for(unsigned i=0;i<10000;i++){
  float x,y,z;uint32_t bits=i%3?rnd():edge[i%16];memcpy(&x,&bits,4);bits=edge[(i/3)%16];memcpy(&y,&bits,4);bits=rnd();memcpy(&z,&bits,4);check(x,y,z,i%4);
 }
 for(unsigned i=0;i<20000;i++){
  float a[20],b[20];memset(a,0xa5,sizeof(a));memcpy(b,a,sizeof(a));unsigned sine=i%4,cosine=1+(i/4)%7;
  float x=(float)(int)(rnd()>>16)/1024-32,y=x*.5f,z=x*2;
  actual(x,y,z,a+sine,a+cosine);original(x,y,z,b+sine,b+cosine);
  assert(!memcmp(a,b,sizeof(a)));cases++;
 }
 printf("VMX trig candidate:%u scalar-reference triples,alignment/canaries,quadrant neighbors,large/nonfinite/subnormal fallback and overlapping outputs passed\n",cases);
}
"""
with tempfile.TemporaryDirectory(prefix='smg-vmx-trig-') as tmp:
 d=Path(tmp)
 (d/'actual.c').write_text('#include "nebula_types.h"\n#define NEBULA_TEST_PPU_VMX 1\n#include "'+str(candidate)+'"\nvoid actual(float x,float y,float z,float*s,float*c){NebulaSinCos3(x,y,z,s,c);}\n')
 (d/'old.c').write_text('#include "nebula_types.h"\n#undef __SSE2__\n#include "'+str(old)+'"\nvoid original(float x,float y,float z,float*s,float*c){NebulaSinCos3(x,y,z,s,c);}\n')
 (d/'main.c').write_text(driver)
 subprocess.run(['clang','-O2','-ffp-contract=off','-fsanitize=address,undefined','-fno-omit-frame-pointer','-I'+str(n/'native/include'),str(d/'actual.c'),str(d/'old.c'),str(d/'main.c'),'-lm','-o',str(d/'test')],check=True)
 subprocess.run([str(d/'test')],check=True)
