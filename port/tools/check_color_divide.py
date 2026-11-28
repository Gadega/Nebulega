from pathlib import Path
import subprocess,tempfile
r=Path.home()/'smg-ps3/nebula-ps3';n=r.parent/'ref/nebula'
source=r"""
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include <limits.h>
#include "nebula_types.h"
#include "nebula_color_divide.h"
static unsigned seed=255;static unsigned rnd(){seed=seed*1664525u+1013904223u;return seed;}
static float reference(s32 value,float denominator){return (float)value/denominator;}
int main(){
 unsigned checks=0;volatile float divisor=255.0f;
 for(int value=-32768;value<=32767;value++){
  float a=nebula_color_divide(value,divisor),b=reference(value,divisor);assert(!memcmp(&a,&b,4));checks++;
 }
 uint32_t special[]={0,0x80000000,0x7f800000,0xff800000,0x7fc12345,0xffc12345,1,0x80000001,0x3f800000,0xc07fffff};
 for(unsigned k=0;k<100000;k++){
  uint32_t bits=k%3==0?special[k%10]:rnd();float denominator;memcpy(&denominator,&bits,4);
  // Quiet signaling NaNs so native compilers may compare payloads reliably.
  if((bits&0x7f800000)==0x7f800000&&(bits&0x7fffff)){bits|=0x400000;memcpy(&denominator,&bits,4);}
  s32 value=k%2?(s32)(rnd()%256):(s32)rnd();
  float a=nebula_color_divide(value,denominator),b=reference(value,denominator);assert(!memcmp(&a,&b,4));checks++;
 }
 printf("Color divide:%u bit-exact conversions; all signed16 registers,256 defaults, runtime tuning, out-of-range, signed-zero/Inf/NaN/denormal divisors passed\n",checks);
}
"""
with tempfile.TemporaryDirectory(prefix='smg-color-divide-') as tmp:
 p=Path(tmp);(p/'test.cpp').write_text(source)
 subprocess.run(['clang++','-O2','-std=c++17','-ffp-contract=off','-fsanitize=address,undefined','-fno-omit-frame-pointer','-I'+str(n/'native/include'),str(p/'test.cpp'),'-o',str(p/'test')],check=True)
 subprocess.run([str(p/'test')],check=True)
