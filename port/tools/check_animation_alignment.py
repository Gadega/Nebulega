from pathlib import Path
import tempfile,subprocess,re,shutil
r=Path('~/smg-ps3/nebula-ps3')
with tempfile.TemporaryDirectory(prefix='smg-animation-align-') as folder:
 d=Path(folder);wrapper='#include "animation_job.h"\nvoid copy_animation(void*d,const void*s,unsigned n){animation_copy_words(d,s,n);}\n'
 (d/'ppu.c').write_text(wrapper)
 subprocess.run(['/usr/local/ps3dev/ppu/bin/ppu-gcc','-O2','-I'+str(r/'host'),'-S',str(d/'ppu.c'),'-o',str(d/'ppu.s')],check=True)
 asm=(d/'ppu.s').read_text();assert re.search(r'\bstw[xu]?\b',asm);assert not re.search(r'\bbl\s+\.?memcpy\b',asm)
 for line in asm.splitlines():
  if re.search(r'\b(?:std|stdu|stdx|stdux|stvx|stvxl)\b',line):assert re.search(r'\(1\)\s*$',line),line
 shutil.copy2(d/'ppu.s',r/'build-ps3/animation-output-word-stores.s')
 source=wrapper+r'''
#include <stdio.h>
#include <string.h>
#include <assert.h>
int main(void){
 uint32_t input[80],actual[80],expected[80];unsigned count=0;
 for(unsigned n=0;n<=64;n++)for(unsigned a=0;a<4;a++)for(unsigned b=0;b<4;b++){
  for(unsigned k=0;k<80;k++)input[k]=k*2654435761u;
  memset(actual,0xa5,sizeof(actual));memcpy(expected,actual,sizeof(actual));memcpy(expected+b,input+a,n*4);
  copy_animation(actual+b,input+a,n);assert(!memcmp(actual,expected,sizeof(actual)));count++;
 }
 printf("Animation output:PPU word stores/no memcpy/no non-stack wide stores;%u alignment/length/canary cases passed\n",count);
}
'''
 (d/'test.c').write_text(source)
 subprocess.run(['clang','-O2','-fsanitize=address,undefined','-I'+str(r/'host'),str(d/'test.c'),'-o',str(d/'test')],check=True)
 subprocess.run([str(d/'test')],check=True)
if Path(__file__).resolve()!=r/'tools/check_animation_alignment.py':shutil.copy2(__file__,r/'tools/check_animation_alignment.py')
